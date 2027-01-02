#pragma once
// Shared strict OptiScaler INI boolean parsing, Agility SDK startup-patch assessment,
// lossless single-key INI text rewriting, and D3D12 failure message formatting.
// Kept self-contained (standard library only) so both the plugin and unit tests use
// the exact same logic.

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace OptiScalerIni
{
	namespace detail
	{
		inline std::string TrimWs(std::string_view a_s)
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

		inline std::string LowerAscii(std::string_view a_s)
		{
			std::string out(a_s);
			std::ranges::transform(out, out.begin(), [](unsigned char c) {
				return static_cast<char>(std::tolower(c));
			});
			return out;
		}
	}

	// Parses an OptiScaler INI on/off value the way OptiScaler v0.9.5 does:
	// only "true" and "false" (case-insensitive, after trimming whitespace) count as explicit.
	// Everything else ("0", "1", "auto", "", "true ; note", etc.) returns std::nullopt (auto).
	inline std::optional<bool> ParseBool(std::string_view a_val)
	{
		const std::string v = detail::LowerAscii(detail::TrimWs(a_val));
		if (v == "true")
			return true;
		if (v == "false")
			return false;
		return std::nullopt;
	}

	inline bool ParseBoolOr(std::string_view a_val, bool a_default)
	{
		return ParseBool(a_val).value_or(a_default);
	}

	// Parses an INI section header line such as "[FSR]" or "[FrameGen] ; note"
	// the way SimpleIni / OptiScaler does: leading '[' and first closing ']',
	// ignoring any trailing text after ']'. Returns the trimmed section name
	// (preserving case) or std::nullopt if the line is not a section header.
	inline std::optional<std::string> ParseSectionHeader(std::string_view a_trimmedLine)
	{
		if (a_trimmedLine.size() < 2 || a_trimmedLine.front() != '[')
			return std::nullopt;
		const std::size_t close = a_trimmedLine.find(']', 1);
		if (close == std::string_view::npos)
			return std::nullopt;
		return detail::TrimWs(a_trimmedLine.substr(1, close - 1));
	}

	// Parses an OptiScaler INI integer key value (e.g. [Menu] ShortcutKey) strictly:
	// accepts decimal or 0x-hex (including negative values such as -1) only if the entire
	// trimmed value is a valid number with no trailing text or comments (and no overflow).
	// Returns a_default otherwise (including empty or "auto").
	inline int ParseStrictIntOr(std::string_view a_val, int a_default)
	{
		const std::string v = detail::LowerAscii(detail::TrimWs(a_val));
		if (v.empty() || v == "auto")
			return a_default;
		errno = 0;
		char* end = nullptr;
		const long code = std::strtol(v.c_str(), &end, 0);
		if (end == v.c_str() || *end != '\0' || errno == ERANGE ||
		    code < (std::numeric_limits<int>::min)() || code > (std::numeric_limits<int>::max)()) {
			return a_default;
		}
		return static_cast<int>(code);
	}

	enum class AgilityPatchAction : std::uint8_t
	{
		kNoChange = 0,
		kPatchToFalse = 1,
		kPatchToTrue = 2,
	};

	// Decides what the startup check should do for [FSR] FsrAgilitySDKUpgrade based on the
	// whole trimmed value as OptiScaler sees it (including any trailing inline comment).
	inline AgilityPatchAction AssessAgilityValue(bool a_keyFound, std::string_view a_wholeVal)
	{
		if (a_keyFound && ParseBool(a_wholeVal).has_value())
			return AgilityPatchAction::kNoChange;

		if (a_keyFound) {
			if (const auto semi = a_wholeVal.find(';'); semi != std::string_view::npos) {
				if (ParseBool(a_wholeVal.substr(0, semi)) == true)
					return AgilityPatchAction::kPatchToTrue;
			}
		}

		return AgilityPatchAction::kPatchToFalse;
	}

	// Reads the last occurrence of [a_section] a_key from an INI file on disk without stripping
	// inline comments from the value (matching how OptiScaler v0.9.5 reads values).
	// Returns false if the file could not be opened.
	inline bool ReadWholeIniKey(const std::filesystem::path& a_path, std::string_view a_section,
		std::string_view a_key, bool& a_outFound, std::string& a_outWholeVal)
	{
		a_outFound = false;
		a_outWholeVal.clear();

		std::ifstream in{ a_path };
		if (!in.is_open())
			return false;

		const std::string secTarget = detail::LowerAscii(a_section);
		const std::string keyTarget = detail::LowerAscii(a_key);
		std::string section, line;
		bool firstLine = true;
		while (std::getline(in, line)) {
			if (firstLine) {
				firstLine = false;
				if (line.size() >= 3 && static_cast<unsigned char>(line[0]) == 0xEF &&
				    static_cast<unsigned char>(line[1]) == 0xBB && static_cast<unsigned char>(line[2]) == 0xBF) {
					line.erase(0, 3);
				}
			}
			const std::string trimmed = detail::TrimWs(line);
			if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
				continue;
			if (const auto sec = ParseSectionHeader(trimmed)) {
				section = detail::LowerAscii(*sec);
				continue;
			}
			const auto eq = line.find('=');
			if (eq == std::string::npos)
				continue;
			const auto key = detail::LowerAscii(detail::TrimWs(line.substr(0, eq)));
			if (section == secTarget && key == keyTarget) {
				a_outFound = true;
				a_outWholeVal = detail::TrimWs(line.substr(eq + 1));
			}
		}
		return true;
	}

	// Losslessly updates only [a_section] a_key in raw INI text (preserving UTF-8 BOM, per-line
	// CRLF/LF endings, blank lines, and comments). When a_dropTrailingComment is true, any trailing
	// spaces and inline ';...' comment on that key's line are removed so OptiScaler sees a clean value.
	inline std::string RewriteSingleKeyInText(const std::string& a_raw, std::string_view a_section,
		std::string_view a_key, const std::string& a_value, bool a_dropTrailingComment = false)
	{
		struct Line
		{
			std::string text;
			std::string eol;
			bool isKv = false;
			std::string prefix;
			std::string suffix;
		};

		bool hasBom = false;
		std::size_t pos = 0;
		if (a_raw.size() >= 3 && static_cast<unsigned char>(a_raw[0]) == 0xEF &&
		    static_cast<unsigned char>(a_raw[1]) == 0xBB && static_cast<unsigned char>(a_raw[2]) == 0xBF) {
			hasBom = true;
			pos = 3;
		}

		std::vector<Line> lines;
		while (pos < a_raw.size()) {
			const std::size_t nl = a_raw.find('\n', pos);
			Line rl;
			if (nl == std::string::npos) {
				rl.text = a_raw.substr(pos);
				rl.eol = "";
				pos = a_raw.size();
			} else if (nl > pos && a_raw[nl - 1] == '\r') {
				rl.text = a_raw.substr(pos, nl - pos - 1);
				rl.eol = "\r\n";
				pos = nl + 1;
			} else {
				rl.text = a_raw.substr(pos, nl - pos);
				rl.eol = "\n";
				pos = nl + 1;
			}
			lines.push_back(std::move(rl));
		}

		const std::string secL = detail::LowerAscii(a_section);
		const std::string keyL = detail::LowerAscii(a_key);
		std::string curSecL;
		std::size_t lastMatchIdx = std::string::npos;
		bool foundSec = false;
		std::size_t secEndIdx = lines.size();

		for (std::size_t i = 0; i < lines.size(); ++i) {
			auto& rl = lines[i];
			const std::string trimmed = detail::TrimWs(rl.text);
			if (trimmed.empty() || trimmed[0] == ';' || trimmed[0] == '#')
				continue;
			if (const auto sec = ParseSectionHeader(trimmed)) {
				if (foundSec && secEndIdx == lines.size())
					secEndIdx = i;
				curSecL = detail::LowerAscii(*sec);
				if (curSecL == secL)
					foundSec = true;
				continue;
			}
			const std::size_t eq = rl.text.find('=');
			if (eq == std::string::npos || curSecL != secL)
				continue;
			const std::string k = detail::LowerAscii(detail::TrimWs(rl.text.substr(0, eq)));
			if (k != keyL)
				continue;

			const std::string rhs = rl.text.substr(eq + 1);
			std::size_t valStart = 0;
			while (valStart < rhs.size() && (rhs[valStart] == ' ' || rhs[valStart] == '\t'))
				++valStart;
			const std::size_t semi = rhs.find(';', valStart);
			const std::string valPortion = semi == std::string::npos ? rhs.substr(valStart) : rhs.substr(valStart, semi - valStart);
			std::size_t valEnd = valPortion.size();
			while (valEnd > 0 && (valPortion[valEnd - 1] == ' ' || valPortion[valEnd - 1] == '\t'))
				--valEnd;

			rl.isKv = true;
			rl.prefix = rl.text.substr(0, eq + 1) + rhs.substr(0, valStart);
			rl.suffix = valPortion.substr(valEnd) + (semi == std::string::npos ? std::string() : rhs.substr(semi));
			lastMatchIdx = i;
		}

		if (lastMatchIdx != std::string::npos) {
			auto& rl = lines[lastMatchIdx];
			if (a_dropTrailingComment) {
				rl.suffix.clear();
				rl.text = rl.prefix + a_value;
			} else {
				rl.text = rl.prefix + a_value + rl.suffix;
			}
		} else {
			const std::string eol = (!lines.empty() && !lines[0].eol.empty()) ? lines[0].eol : "\r\n";
			std::size_t insertPos = secEndIdx;
			if (!foundSec) {
				if (!lines.empty() && lines.back().eol.empty())
					lines.back().eol = eol;
				lines.push_back({ std::format("[{}]", a_section), eol, false, {}, {} });
				insertPos = lines.size();
			} else {
				while (insertPos > 0) {
					const std::string prev = detail::TrimWs(lines[insertPos - 1].text);
					if (prev.empty() || prev[0] == ';' || prev[0] == '#')
						--insertPos;
					else
						break;
				}
				if (insertPos > 0 && lines[insertPos - 1].eol.empty())
					lines[insertPos - 1].eol = eol;
			}
			Line rl;
			rl.text = std::format("{}={}", a_key, a_value);
			rl.eol = eol;
			rl.isKv = true;
			rl.prefix = std::format("{}=", a_key);
			lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(insertPos), std::move(rl));
		}

		std::string buf;
		if (hasBom)
			buf.append("\xEF\xBB\xBF", 3);
		for (const auto& rl : lines) {
			buf += rl.text;
			buf += rl.eol;
		}
		return buf;
	}
}

namespace OptiScalerBridge
{
	inline std::string FormatSwapChainFailedMessage(bool a_fromGameFolder, bool a_iniExists,
		bool a_agilityExplicitTrue, bool a_agilityNotExplicitFalse, bool a_agilityPatchSaveFailed)
	{
		if (a_fromGameFolder) {
			return a_agilityExplicitTrue
			           ? "D3D12 setup failed - set Agility SDK Upgrade to false in the OptiScaler tab and restart."
			           : "D3D12 setup failed - remove OptiScaler from game folder (see log)";
		}
		if (a_iniExists && a_agilityNotExplicitFalse) {
			return a_agilityPatchSaveFailed
			           ? "D3D12 setup failed - set Agility SDK Upgrade to false in the OptiScaler tab (check that OptiScaler.ini is not read-only) and restart."
			           : "D3D12 setup failed - set Agility SDK Upgrade to false in the OptiScaler tab and restart.";
		}
		return "D3D12 setup failed - disable OptiScaler and restart (see log)";
	}
}
