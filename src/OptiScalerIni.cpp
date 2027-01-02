#include "OptiScalerIni.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cwctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <unordered_map>

namespace OptiScalerIni
{
	namespace
	{
		struct RawLine
		{
			std::string text;  // without line ending
			std::string eol;   // "\r\n", "\n", or "" (final line without newline)
			// For parsed key=value lines, preserves exact prefix so spacing around '=' stays intact:
			bool isKv = false;
			std::string prefix;  // everything up to and including '=' + leading spaces before value
		};

		bool g_loaded = false;
		bool g_savedThisSession = false;
		bool g_hasDualIni = false;
		bool g_hasBom = false;
		std::wstring g_iniPathW;
		std::string g_iniPathUtf8;
		std::string g_lastError;
		std::uint64_t g_loadedSize = 0;
		std::filesystem::file_time_type g_loadedMtime{};

		std::vector<RawLine> g_lines;
		std::vector<Entry> g_entries;
		std::vector<Section> g_sections;
		bool g_sessionInitialCaptured = false;
		std::unordered_map<std::string, std::string> g_sessionInitialValues;

		std::wstring ExeDirectory()
		{
			wchar_t buf[MAX_PATH]{};
			const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
			if (!n || n >= MAX_PATH)
				return {};
			std::wstring dir(buf, n);
			const auto slash = dir.find_last_of(L"\\/");
			return slash == std::wstring::npos ? std::wstring() : dir.substr(0, slash + 1);
		}

		std::string Lower(std::string_view a_s)
		{
			std::string out(a_s);
			std::ranges::transform(out, out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return out;
		}

		std::wstring LowerW(std::wstring a_s)
		{
			std::ranges::transform(a_s, a_s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
			return a_s;
		}

		std::string Trim(std::string_view a_s)
		{
			const auto isWs = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
			std::size_t b = 0;
			while (b < a_s.size() && isWs(static_cast<unsigned char>(a_s[b])))
				++b;
			std::size_t e = a_s.size();
			while (e > b && isWs(static_cast<unsigned char>(a_s[e - 1])))
				--e;
			return std::string(a_s.substr(b, e - b));
		}

		std::filesystem::path CanonicalOrLexical(const std::filesystem::path& a_p)
		{
			std::error_code ec;
			auto c = std::filesystem::weakly_canonical(a_p, ec);
			return ec ? a_p.lexically_normal() : c;
		}

		bool IsHotkeyKey(const std::string& a_secLower, const std::string& a_keyLower)
		{
			return a_secLower == "menu" &&
			       (a_keyLower == "shortcutkey" || a_keyLower == "fpsshortcutkey" ||
			        a_keyLower == "fpscycleshortcutkey" || a_keyLower == "fgshortcutkey");
		}

		bool HasCuratedEnum(const std::string& a_secLower, const std::string& a_keyLower)
		{
			if (a_secLower == "upscalers" && a_keyLower == "dx12upscaler")
				return true;
			if (a_secLower == "framegen" && (a_keyLower == "fginput" || a_keyLower == "fgoutput" || a_keyLower == "ftinput"))
				return true;
			if (a_secLower == "fsr" && (a_keyLower == "fsr4forceenableint8" || a_keyLower == "upscalerindex" || a_keyLower == "fgindex" || a_keyLower == "fsr4preset"))
				return true;
			if (a_secLower == "xefg" && a_keyLower == "interpolationcount")
				return true;
			if (a_secLower == "log" && a_keyLower == "loglevel")
				return true;
			if (a_secLower == "outputscaling" && a_keyLower == "downscaler")
				return true;
			if (a_secLower == "menu" && (a_keyLower == "fpsoverlaypos" || a_keyLower == "fpsoverlaytype"))
				return true;
			if (a_secLower == "anisotropy" && a_keyLower == "anisotropyoverride")
				return true;
			return false;
		}

		WidgetKind InferWidgetKind(const std::string& a_secLower, const std::string& a_keyLower,
			const std::string& a_valLower, const std::string& a_commentLower)
		{
			if (IsHotkeyKey(a_secLower, a_keyLower))
				return WidgetKind::kHotkey;
			if (HasCuratedEnum(a_secLower, a_keyLower))
				return WidgetKind::kEnum;
			if (a_commentLower.find("true or false") != std::string::npos || a_valLower == "true" || a_valLower == "false")
				return WidgetKind::kBoolAuto;
			return WidgetKind::kText;
		}

		void RebuildSections()
		{
			g_sections.clear();
			std::unordered_map<std::string, std::size_t> secIdx;
			// Track last occurrence of each (sectionLower + '\0' + keyLower).
			std::unordered_map<std::string, std::size_t> lastOcc;
			for (std::size_t i = 0; i < g_entries.size(); ++i) {
				auto& e = g_entries[i];
				e.isDuplicate = false;
				e.isLastOccurrence = true;
				const std::string fullKey = e.sectionLower + '\0' + e.keyLower;
				if (auto it = lastOcc.find(fullKey); it != lastOcc.end()) {
					g_entries[it->second].isDuplicate = true;
					g_entries[it->second].isLastOccurrence = false;
					e.isDuplicate = true;
				}
				lastOcc[fullKey] = i;
			}

			for (std::size_t i = 0; i < g_entries.size(); ++i) {
				const auto& e = g_entries[i];
				if (!e.isLastOccurrence)
					continue;
				auto it = secIdx.find(e.sectionLower);
				if (it == secIdx.end()) {
					secIdx[e.sectionLower] = g_sections.size();
					g_sections.push_back({ e.section, e.sectionLower, { i } });
				} else {
					g_sections[it->second].entryIndices.push_back(i);
				}
			}
		}
	}

	bool Load()
	{
		g_loaded = false;
		g_lastError.clear();
		g_lines.clear();
		g_entries.clear();
		g_sections.clear();
		g_hasBom = false;

		const std::wstring exeDir = ExeDirectory();
		g_iniPathW = exeDir + L"Data\\OptiScaler\\OptiScaler.ini";
		g_iniPathUtf8 = stl::utf16_to_utf8(g_iniPathW).value_or("Data\\OptiScaler\\OptiScaler.ini");

		std::error_code ec;
		const std::wstring rootIni = exeDir + L"OptiScaler.ini";
		const bool dataExists = std::filesystem::exists(g_iniPathW, ec);
		const bool rootExists = std::filesystem::exists(rootIni, ec);
		g_hasDualIni = dataExists && rootExists &&
		               LowerW(CanonicalOrLexical(g_iniPathW).wstring()) != LowerW(CanonicalOrLexical(rootIni).wstring());

		if (!dataExists) {
			g_lastError = "Data\\OptiScaler\\OptiScaler.ini not found (editor supports Data\\OptiScaler only)";
			return false;
		}

		std::ifstream in{ std::filesystem::path(g_iniPathW), std::ios::binary };
		if (!in.is_open()) {
			g_lastError = "Could not open Data\\OptiScaler\\OptiScaler.ini";
			return false;
		}

		std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		in.close();

		g_loadedSize = static_cast<std::uint64_t>(raw.size());
		g_loadedMtime = std::filesystem::last_write_time(g_iniPathW, ec);

		std::size_t pos = 0;
		if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
		    static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF) {
			g_hasBom = true;
			pos = 3;
		}

		while (pos < raw.size()) {
			const std::size_t nl = raw.find('\n', pos);
			RawLine rl;
			if (nl == std::string::npos) {
				rl.text = raw.substr(pos);
				rl.eol = "";
				pos = raw.size();
			} else if (nl > pos && raw[nl - 1] == '\r') {
				rl.text = raw.substr(pos, nl - pos - 1);
				rl.eol = "\r\n";
				pos = nl + 1;
			} else {
				rl.text = raw.substr(pos, nl - pos);
				rl.eol = "\n";
				pos = nl + 1;
			}
			g_lines.push_back(std::move(rl));
		}

		std::string curSection;
		std::string curSectionLower;
		std::string pendingComment;

		for (std::size_t i = 0; i < g_lines.size(); ++i) {
			auto& rl = g_lines[i];
			const std::string trimmed = Trim(rl.text);
			if (trimmed.empty()) {
				pendingComment.clear();
				continue;
			}
			if (trimmed[0] == ';' || trimmed[0] == '#') {
				// Skip decorative dashed separator bars.
				std::string c = Trim(trimmed.substr(1));
				if (!c.empty() && c.find_first_not_of("-=") != std::string::npos) {
					if (!pendingComment.empty())
						pendingComment += '\n';
					pendingComment += c;
				}
				continue;
			}
			if (const auto sec = ParseSectionHeader(trimmed)) {
				curSection = *sec;
				curSectionLower = Lower(curSection);
				pendingComment.clear();
				continue;
			}
			const std::size_t eq = rl.text.find('=');
			if (eq == std::string::npos || curSection.empty()) {
				pendingComment.clear();
				continue;
			}

			const std::string keyRaw = Trim(rl.text.substr(0, eq));
			if (keyRaw.empty()) {
				pendingComment.clear();
				continue;
			}

			// Keep the whole value after '=', including any inline ';' comment, trimmed of outer spaces
			// (matching how OptiScaler v0.9.5 reads values).
			const std::string rhs = rl.text.substr(eq + 1);
			std::size_t valStart = 0;
			while (valStart < rhs.size() && (rhs[valStart] == ' ' || rhs[valStart] == '\t'))
				++valStart;

			const std::string value = Trim(rhs);
			rl.isKv = true;
			rl.prefix = rl.text.substr(0, eq + 1) + rhs.substr(0, valStart);

			Entry e;
			e.section = curSection;
			e.key = keyRaw;
			e.value = value;
			e.originalValue = value;
			e.comment = pendingComment;
			e.sectionLower = curSectionLower;
			e.keyLower = Lower(keyRaw);
			e.commentLower = Lower(pendingComment);
			e.lineIndex = i;
			// Choose widget kind and 'auto' support from the part before any ';'.
			const auto [valBeforeComment, ignoredComment] = detail::SplitInlineComment(value);
			const std::string valLower = Lower(valBeforeComment);
			e.kind = InferWidgetKind(e.sectionLower, e.keyLower, valLower, e.commentLower);
			e.acceptsAuto = (valLower == "auto") || (e.commentLower.find("(auto)") != std::string::npos);

			g_entries.push_back(std::move(e));
			pendingComment.clear();
		}

		RebuildSections();
		if (!g_sessionInitialCaptured) {
			g_sessionInitialValues.clear();
			for (const auto& e : g_entries) {
				if (e.isLastOccurrence)
					g_sessionInitialValues[e.sectionLower + '\0' + e.keyLower] = e.value;
			}
			g_sessionInitialCaptured = true;
		}
		g_loaded = true;
		return true;
	}

	bool IsLoaded() { return g_loaded; }
	bool SavedThisSession() { return g_savedThisSession; }
	bool HasDualIni() { return g_hasDualIni; }
	std::string ResolvedPath() { return g_iniPathUtf8; }
	std::string LastError() { return g_lastError; }
	std::vector<Entry>& Entries() { return g_entries; }
	const std::vector<Section>& Sections() { return g_sections; }

	bool IsDirty()
	{
		for (const auto& e : g_entries) {
			if (e.isLastOccurrence && e.value != e.originalValue)
				return true;
		}
		return false;
	}

	Entry* Find(std::string_view a_section, std::string_view a_key)
	{
		const std::string secL = Lower(a_section);
		const std::string keyL = Lower(a_key);
		for (auto& e : g_entries) {
			if (e.isLastOccurrence && e.sectionLower == secL && e.keyLower == keyL)
				return &e;
		}
		return nullptr;
	}

	void SetValue(std::string_view a_section, std::string_view a_key, const std::string& a_value)
	{
		if (auto* e = Find(a_section, a_key)) {
			e->value = a_value;
			return;
		}
		// Append missing key into the existing section (or create section at EOF).
		const std::string secL = Lower(a_section);
		std::size_t insertPos = g_lines.size();
		bool foundSec = false;
		for (std::size_t i = 0; i < g_lines.size(); ++i) {
			const std::string t = Trim(g_lines[i].text);
			if (const auto sec = ParseSectionHeader(t)) {
				if (foundSec) {
					insertPos = i;
					break;
				}
				if (Lower(*sec) == secL)
					foundSec = true;
			}
		}

		const std::string eol = detail::DetectFileEol(g_lines);
		if (!foundSec) {
			if (!g_lines.empty() && g_lines.back().eol.empty())
				g_lines.back().eol = eol;
			g_lines.push_back({ std::format("[{}]", a_section), eol, false, {} });
			insertPos = g_lines.size();
		} else {
			// Insert before any trailing blank lines and comment block belonging to the next section header.
			while (insertPos > 0) {
				const std::string prev = Trim(g_lines[insertPos - 1].text);
				if (prev.empty() || prev[0] == ';' || prev[0] == '#')
					--insertPos;
				else
					break;
			}
			if (insertPos > 0 && g_lines[insertPos - 1].eol.empty())
				g_lines[insertPos - 1].eol = eol;
		}

		RawLine rl;
		rl.text = std::format("{}={}", a_key, a_value);
		rl.eol = eol;
		rl.isKv = true;
		rl.prefix = std::format("{}=", a_key);
		g_lines.insert(g_lines.begin() + static_cast<std::ptrdiff_t>(insertPos), std::move(rl));

		// Shift lineIndex of entries after insertPos.
		for (auto& existing : g_entries) {
			if (existing.lineIndex >= insertPos)
				++existing.lineIndex;
		}

		Entry e;
		e.section = std::string(a_section);
		e.key = std::string(a_key);
		e.value = a_value;
		e.originalValue = "";  // marks dirty
		e.sectionLower = secL;
		e.keyLower = Lower(a_key);
		e.lineIndex = insertPos;
		e.kind = InferWidgetKind(e.sectionLower, e.keyLower, Lower(a_value), "");
		e.acceptsAuto = true;
		g_entries.push_back(std::move(e));
		RebuildSections();
	}

	void ApplySkyrimDefaults(std::uint32_t a_vendorId)
	{
		if (!g_loaded)
			return;
		// Vendor-aware upscaler choice: avoid forcing FSR on NVIDIA (0x10DE) or unknown (0) GPUs.
		if (a_vendorId != 0 && a_vendorId != 0x10DE)
			SetValue("Upscalers", "Dx12Upscaler", "fsr31");
		SetValue("FrameGen", "Enabled", "true");
		SetValue("FrameGen", "FGInput", "fsrfg");
		SetValue("FrameGen", "FGOutput", "fsrfg");
		SetValue("FSRFG", "FramePacingTuning", "false");
		SetValue("FSR", "FsrAgilitySDKUpgrade", "false");
		SetValue("Menu", "OverlayMenu", "true");
		SetValue("Hotfix", "ManualInputPolling", "true");
		SetValue("Log", "LogToFile", "true");
		SetValue("Log", "LogLevel", "2");
	}

	SaveResult Save(bool a_forceOverwrite)
	{
		if (!g_loaded)
			return SaveResult::kNotLoaded;

		std::error_code ec;
		if (!a_forceOverwrite && std::filesystem::exists(g_iniPathW, ec)) {
			const auto curSize = std::filesystem::file_size(g_iniPathW, ec);
			const auto curMtime = std::filesystem::last_write_time(g_iniPathW, ec);
			if (!ec && (curSize != g_loadedSize || curMtime != g_loadedMtime)) {
				g_lastError = "OptiScaler.ini changed on disk since it was loaded";
				return SaveResult::kChangedOnDisk;
			}
		}

		// Preserve the pristine original in OptiScaler.ini.bak (never overwrite an existing .bak).
		if (std::filesystem::exists(g_iniPathW, ec)) {
			const std::wstring bakPath = g_iniPathW + L".bak";
			if (!std::filesystem::exists(bakPath, ec)) {
				std::filesystem::copy_file(g_iniPathW, bakPath, std::filesystem::copy_options::none, ec);
				if (ec)
					logger::warn("[OptiScalerIni] Could not create OptiScaler.ini.bak: {}", ec.message());
				else
					logger::info("[OptiScalerIni] Backed up original INI to OptiScaler.ini.bak");
			}
		}

		// Build updated lines in a working copy so g_lines/g_entries are only committed after disk write succeeds.
		std::unordered_map<std::size_t, std::size_t> lineToEntry;
		lineToEntry.reserve(g_entries.size());
		for (std::size_t i = 0; i < g_entries.size(); ++i) {
			const auto& e = g_entries[i];
			if (e.isLastOccurrence && e.lineIndex < g_lines.size())
				lineToEntry[e.lineIndex] = i;
		}

		const std::string fileEol = detail::DetectFileEol(g_lines);
		std::vector<RawLine> newLines;
		newLines.reserve(g_lines.size() + 8);
		std::vector<std::size_t> oldToNewLine(g_lines.size(), 0);
		std::vector<std::string> committedValues(g_entries.size());
		for (std::size_t i = 0; i < g_entries.size(); ++i)
			committedValues[i] = g_entries[i].value;

		for (std::size_t lineIdx = 0; lineIdx < g_lines.size(); ++lineIdx) {
			const auto it = lineToEntry.find(lineIdx);
			if (it != lineToEntry.end()) {
				const std::size_t entryIdx = it->second;
				const auto& e = g_entries[entryIdx];
				const auto& origRl = g_lines[lineIdx];
				if (origRl.isKv && e.value != e.originalValue) {
					if (IsFreeTextSetting(e.section, e.key)) {
						oldToNewLine[lineIdx] = newLines.size();
						RawLine updated = origRl;
						updated.text = updated.prefix + e.value;
						newLines.push_back(std::move(updated));
					} else {
						const auto [cleanNew, newComment] = detail::SplitInlineComment(e.value);
						const auto [cleanOld, oldComment] = detail::SplitInlineComment(e.originalValue);
						const std::string& commentToMove = !newComment.empty() ? newComment : oldComment;
						if (!commentToMove.empty()) {
							RawLine commentLine;
							commentLine.text = commentToMove;
							commentLine.eol = !origRl.eol.empty() ? origRl.eol : fileEol;
							newLines.push_back(std::move(commentLine));
						}
						oldToNewLine[lineIdx] = newLines.size();
						RawLine updated = origRl;
						updated.text = updated.prefix + cleanNew;
						newLines.push_back(std::move(updated));
						committedValues[entryIdx] = cleanNew;
					}
					continue;
				}
			}
			oldToNewLine[lineIdx] = newLines.size();
			newLines.push_back(g_lines[lineIdx]);
		}

		std::string buf;
		if (g_hasBom)
			buf.append("\xEF\xBB\xBF", 3);
		for (const auto& rl : newLines) {
			buf += rl.text;
			buf += rl.eol;
		}

		// In-place truncate+write (MO2 USVFS safe: updates the real mod file instead of shadowing in Overwrite).
		std::ofstream out{ std::filesystem::path(g_iniPathW), std::ios::binary | std::ios::trunc };
		if (!out.is_open()) {
			g_lastError = "Could not open OptiScaler.ini for writing";
			return SaveResult::kWriteError;
		}
		out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
		out.flush();
		const bool ok = out.good();
		out.close();
		if (!ok) {
			g_lastError = "Write error while saving OptiScaler.ini";
			return SaveResult::kWriteError;
		}

		g_lines = std::move(newLines);
		for (std::size_t i = 0; i < g_entries.size(); ++i) {
			auto& e = g_entries[i];
			if (e.lineIndex < oldToNewLine.size())
				e.lineIndex = oldToNewLine[e.lineIndex];
			if (e.isLastOccurrence) {
				e.value = committedValues[i];
				e.originalValue = committedValues[i];
			}
		}
		g_loadedSize = static_cast<std::uint64_t>(buf.size());
		g_loadedMtime = std::filesystem::last_write_time(g_iniPathW, ec);
		g_savedThisSession = true;
		g_lastError.clear();
		logger::info("[OptiScalerIni] Saved {}", g_iniPathUtf8);
		return SaveResult::kOk;
	}

	bool DiffersFromStartup(const Entry& a_entry)
	{
		if (!g_sessionInitialCaptured)
			return false;
		const std::string fullKey = a_entry.sectionLower + '\0' + a_entry.keyLower;
		const auto it = g_sessionInitialValues.find(fullKey);
		if (it == g_sessionInitialValues.end())
			return true;
		return a_entry.value != it->second;
	}

	bool DiffersFromStartup(std::string_view a_section, std::string_view a_key)
	{
		if (!g_sessionInitialCaptured)
			return false;
		const auto* e = Find(a_section, a_key);
		if (!e)
			return false;
		return DiffersFromStartup(*e);
	}

	int ParseVkValue(const std::string& a_iniValue, int a_defaultVk)
	{
		return ParseStrictIntOr(a_iniValue, a_defaultVk);
	}

	bool WriteSingleKeyOnDisk(std::string_view a_section, std::string_view a_key, const std::string& a_value,
		std::string* a_outError, bool a_markSaved, bool a_dropTrailingComment)
	{
		const std::wstring iniPathW = !g_iniPathW.empty() ? g_iniPathW : (ExeDirectory() + L"Data\\OptiScaler\\OptiScaler.ini");
		std::error_code ec;
		if (!std::filesystem::exists(iniPathW, ec)) {
			if (a_outError)
				*a_outError = "Data\\OptiScaler\\OptiScaler.ini not found";
			return false;
		}

		// Remember whether the file on disk matched our last loaded state before we modify it.
		bool matchedLoadedState = false;
		if (g_loaded) {
			const auto curSize = std::filesystem::file_size(iniPathW, ec);
			const auto curMtime = std::filesystem::last_write_time(iniPathW, ec);
			matchedLoadedState = !ec && curSize == g_loadedSize && curMtime == g_loadedMtime;
		}

		std::ifstream in{ std::filesystem::path(iniPathW), std::ios::binary };
		if (!in.is_open()) {
			if (a_outError)
				*a_outError = "Could not open OptiScaler.ini";
			return false;
		}
		std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		in.close();

		const std::string buf = RewriteSingleKeyInText(raw, a_section, a_key, a_value, a_dropTrailingComment);

		// Preserve the pristine original in OptiScaler.ini.bak (never overwrite an existing .bak).
		const std::wstring bakPath = iniPathW + L".bak";
		if (!std::filesystem::exists(bakPath, ec)) {
			std::filesystem::copy_file(iniPathW, bakPath, std::filesystem::copy_options::none, ec);
		}

		std::ofstream out{ std::filesystem::path(iniPathW), std::ios::binary | std::ios::trunc };
		if (!out.is_open()) {
			if (a_outError)
				*a_outError = "Could not open OptiScaler.ini for writing";
			return false;
		}
		out.write(buf.data(), static_cast<std::streamsize>(buf.size()));
		out.flush();
		const bool ok = out.good();
		out.close();
		if (!ok) {
			if (a_outError)
				*a_outError = "Write error while saving OptiScaler.ini";
			return false;
		}

		std::string writtenVal = a_value;
		if (g_loaded) {
			const bool freeText = IsFreeTextSetting(a_section, a_key);
			const std::string fileEol = detail::DetectFileEol(g_lines);
			if (auto* e = Find(a_section, a_key)) {
				if (e->lineIndex < g_lines.size() && g_lines[e->lineIndex].isKv) {
					if (a_dropTrailingComment || freeText) {
						writtenVal = a_value;
						g_lines[e->lineIndex].text = g_lines[e->lineIndex].prefix + writtenVal;
					} else {
						const auto [cleanNew, newComment] = detail::SplitInlineComment(a_value);
						const auto [cleanOld, oldComment] = detail::SplitInlineComment(e->originalValue);
						const std::string& commentToMove = !newComment.empty() ? newComment : oldComment;
						if (!commentToMove.empty()) {
							const std::size_t insertIdx = e->lineIndex;
							RawLine commentLine;
							commentLine.text = commentToMove;
							commentLine.eol = !g_lines[insertIdx].eol.empty() ? g_lines[insertIdx].eol : fileEol;
							g_lines.insert(g_lines.begin() + static_cast<std::ptrdiff_t>(insertIdx), std::move(commentLine));
							for (auto& existing : g_entries) {
								if (existing.lineIndex >= insertIdx)
									++existing.lineIndex;
							}
						}
						writtenVal = cleanNew;
						g_lines[e->lineIndex].text = g_lines[e->lineIndex].prefix + writtenVal;
					}
				} else if (!a_dropTrailingComment && !freeText) {
					writtenVal = detail::SplitInlineComment(a_value).first;
				}
				e->value = writtenVal;
				e->originalValue = writtenVal;
			} else {
				std::string commentToMove;
				if (!a_dropTrailingComment && !freeText) {
					const auto [cleanNew, newComment] = detail::SplitInlineComment(a_value);
					writtenVal = cleanNew;
					commentToMove = newComment;
				}
				SetValue(a_section, a_key, writtenVal);
				if (auto* inserted = Find(a_section, a_key)) {
					if (!commentToMove.empty() && inserted->lineIndex < g_lines.size()) {
						const std::size_t insertIdx = inserted->lineIndex;
						RawLine commentLine;
						commentLine.text = commentToMove;
						commentLine.eol = !g_lines[insertIdx].eol.empty() ? g_lines[insertIdx].eol : fileEol;
						g_lines.insert(g_lines.begin() + static_cast<std::ptrdiff_t>(insertIdx), std::move(commentLine));
						for (auto& existing : g_entries) {
							if (existing.lineIndex >= insertIdx)
								++existing.lineIndex;
						}
					}
					inserted->originalValue = writtenVal;
				}
			}
			if (matchedLoadedState) {
				g_loadedSize = static_cast<std::uint64_t>(buf.size());
				g_loadedMtime = std::filesystem::last_write_time(iniPathW, ec);
			}
		}
		if (a_markSaved) {
			g_savedThisSession = true;
			logger::info("[OptiScalerIni] Updated [{}] {}={} on disk", a_section, a_key, writtenVal);
		}
		return true;
	}

	std::vector<EnumChoice> EnumChoicesFor(const Entry& a_entry)
	{
		const auto& s = a_entry.sectionLower;
		const auto& k = a_entry.keyLower;
		if (s == "upscalers" && k == "dx12upscaler")
			return { { "auto", "auto (xess)" }, { "fsr31", "fsr31 (FSR 3.1 / FSR 4)" }, { "xess", "xess (Intel XeSS)" }, { "dlss", "dlss (NVIDIA DLSS)" }, { "fsr22", "fsr22" }, { "fsr21", "fsr21" } };
		if (s == "framegen" && k == "fginput")
			return { { "auto", "auto (nofg)" }, { "fsrfg", "fsrfg (HUD-less, recommended)" }, { "upscaler", "upscaler (OptiFG)" }, { "nofg", "nofg (off)" }, { "dlssg", "dlssg" }, { "nukems", "nukems" }, { "fsrfg30", "fsrfg30" } };
		if (s == "framegen" && k == "fgoutput")
			return { { "auto", "auto (nofg)" }, { "fsrfg", "fsrfg (AMD FSR FG)" }, { "xefg", "xefg (Intel XeFG)" }, { "nukems", "nukems" }, { "nofg", "nofg (off)" } };
		if (s == "framegen" && k == "ftinput")
			return { { "auto", "auto (0)" }, { "0", "0 - Input" }, { "1", "1 - Present delta" }, { "2", "2 - Zero (XeFG)" } };
		if (s == "fsr" && k == "fsr4forceenableint8")
			return { { "auto", "auto (0)" }, { "0", "0 - Disabled" }, { "1", "1 - Force INT8" }, { "2", "2 - Force INT8 RDNA2" }, { "3", "3 - Force INT8 Lite" } };
		if (s == "fsr" && k == "upscalerindex")
			return { { "auto", "auto" }, { "0", "0 - FSR 4.0.2" }, { "1", "1 - FSR 3.1.5" }, { "2", "2 - FSR 2.3.4" } };
		if (s == "fsr" && k == "fgindex")
			return { { "auto", "auto" }, { "0", "0 - FSR 4.0.0" }, { "1", "1 - FSR 3.1.6" } };
		if (s == "fsr" && k == "fsr4preset")
			return { { "auto", "auto" }, { "0", "0 - Native AA" }, { "1", "1 - Quality" }, { "2", "2 - Balanced" }, { "3", "3 - Performance" }, { "4", "4 - DRS" }, { "5", "5 - Ultra Performance" } };
		if (s == "xefg" && k == "interpolationcount")
			return { { "auto", "auto (2x)" }, { "1", "1 (2x)" }, { "2", "2 (3x)" }, { "3", "3 (4x)" } };
		if (s == "log" && k == "loglevel")
			return { { "auto", "auto (Trace)" }, { "0", "0 - Trace" }, { "1", "1 - Debug" }, { "2", "2 - Info" }, { "3", "3 - Warning" }, { "4", "4 - Error" } };
		if (s == "outputscaling" && k == "downscaler")
			return { { "auto", "auto (FSR1)" }, { "0", "0 - FSR1" }, { "1", "1 - Bicubic" }, { "2", "2 - Catmull-Rom" }, { "3", "3 - Lanczos2" }, { "4", "4 - Lanczos3" }, { "5", "5 - Kaiser2" }, { "6", "6 - Kaiser3" }, { "7", "7 - MAGIC" } };
		if (s == "menu" && k == "fpsoverlaypos")
			return { { "auto", "auto (Top Left)" }, { "0", "0 - Top Left" }, { "1", "1 - Top Right" }, { "2", "2 - Bottom Left" }, { "3", "3 - Bottom Right" } };
		if (s == "menu" && k == "fpsoverlaytype")
			return { { "auto", "auto (Just FPS)" }, { "0", "0 - Just FPS" }, { "1", "1 - Simple" }, { "2", "2 - Detailed" }, { "3", "3 - Detailed + Graph" }, { "4", "4 - Full" }, { "5", "5 - Full + Graph" }, { "6", "6 - Reflex timings" } };
		if (s == "anisotropy" && k == "anisotropyoverride")
			return { { "auto", "auto (off)" }, { "2", "2x" }, { "4", "4x" }, { "8", "8x" }, { "16", "16x" } };
		return {};
	}

	std::string VkDisplayName(const std::string& a_iniValue)
	{
		const std::string v = Lower(Trim(a_iniValue));
		if (v.empty() || v == "auto")
			return "auto";
		char* end = nullptr;
		const long code = std::strtol(v.c_str(), &end, 0);
		if (end == v.c_str() || *end != '\0')
			return a_iniValue;
		if (code < 0)
			return "Disabled";
		switch (code) {
		case VK_INSERT: return "Insert";
		case VK_HOME: return "Home";
		case VK_END: return "End";
		case VK_DELETE: return "Delete";
		case VK_PRIOR: return "Page Up";
		case VK_NEXT: return "Page Down";
		case VK_BACK: return "Backspace";
		case VK_TAB: return "Tab";
		case VK_PAUSE: return "Pause";
		case VK_SCROLL: return "Scroll Lock";
		case VK_SNAPSHOT: return "Print Screen";
		case VK_OEM_3: return "~ / `";
		default: break;
		}
		if (code >= VK_F1 && code <= VK_F12)
			return std::format("F{}", code - VK_F1 + 1);
		if (code >= 'A' && code <= 'Z')
			return std::string(1, static_cast<char>(code));
		if (code >= '0' && code <= '9')
			return std::string(1, static_cast<char>(code));
		if (code >= VK_NUMPAD0 && code <= VK_NUMPAD9)
			return std::format("Numpad {}", code - VK_NUMPAD0);

		const UINT scan = MapVirtualKeyA(static_cast<UINT>(code), MAPVK_VK_TO_VSC);
		if (scan) {
			char name[64]{};
			if (GetKeyNameTextA(static_cast<LONG>(scan << 16), name, static_cast<int>(sizeof(name))) > 0)
				return name;
		}
		return std::format("Key 0x{:02X}", static_cast<unsigned int>(code));
	}

	std::string FormatVkValue(int a_vk)
	{
		if (a_vk < 0)
			return "-1";
		return std::format("0x{:02X}", static_cast<unsigned int>(a_vk));
	}
}
