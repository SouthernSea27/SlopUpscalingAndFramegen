#include "Config.h"

#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <thread>

namespace Config
{
	Settings& Get();

	namespace
	{
		constexpr const char* kIniPath = "Data/SKSE/Plugins/FSR4Standalone.ini";
		constexpr std::string_view kIniBeginMarker = "; SLOP_INI_BEGIN (do not remove)";
		constexpr std::string_view kIniEndMarker = "; SLOP_INI_END (do not remove)";

		std::mutex g_versionMutex;
		std::mutex g_hotkeyMutex;
		std::string g_enbVersion = "FSR 3";  // guarded by g_versionMutex
		StartupValues startupValues;

		std::mutex g_autoSaveMutex;
		std::condition_variable g_autoSaveCv;
		bool g_autoSaveStopping = false;
		std::thread* g_autoSaveThread = nullptr;  // stopped and joined in atexit(Shutdown)
		std::once_flag g_autoSaveOnce;

		void CaptureStartup()
		{
			auto& s = Get();
			startupValues.frameGenBackend = s.frameGenBackend.load();
			startupValues.upscalerBackend = s.upscalerBackend.load();
			startupValues.spoofNvidia = s.spoofNvidia.load();
			startupValues.optiScaler = s.optiScaler.load();
			startupValues.replaceSwapChain = s.replaceSwapChain.load();
			startupValues.renderSmallerWithEnb = s.renderSmallerWithEnb.load();
			startupValues.enbQuality = s.enbQuality.load();
			startupValues.enbTextureSharpening = s.enbTextureSharpening.load();
		}

		std::string Trim(std::string a_s)
		{
			const auto isWs = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
			while (!a_s.empty() && isWs(a_s.back())) {
				a_s.pop_back();
			}
			std::size_t i = 0;
			while (i < a_s.size() && isWs(a_s[i])) {
				++i;
			}
			return a_s.substr(i);
		}

		std::string Lower(std::string a_s)
		{
			std::ranges::transform(a_s, a_s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return a_s;
		}

		bool ParseBool(const std::string& a_v, bool a_default)
		{
			const auto v = Lower(a_v);
			if (v == "1" || v == "true" || v == "yes" || v == "on") {
				return true;
			}
			if (v == "0" || v == "false" || v == "no" || v == "off") {
				return false;
			}
			return a_default;
		}

		std::uint32_t ParseUInt(const std::string& a_v, std::uint32_t a_default)
		{
			char* end = nullptr;
			const auto r = std::strtoul(a_v.c_str(), &end, 0);  // base 0: accepts 0x.. and decimal
			return (end == a_v.c_str()) ? a_default : static_cast<std::uint32_t>(r);
		}

		float ParseFloat(const std::string& a_v, float a_default)
		{
			char* end = nullptr;
			const auto r = std::strtof(a_v.c_str(), &end);
			return (end == a_v.c_str() || !std::isfinite(r)) ? a_default : r;
		}

		Hotkey ParseHotkey(const std::string& a_v, const Hotkey& a_default)
		{
			const auto comma = a_v.find(',');
			Hotkey     hk;
			if (comma == std::string::npos) {
				hk.key1 = ParseUInt(Trim(a_v), a_default.key1);
				hk.key2 = 0;
			} else {
				hk.key1 = ParseUInt(Trim(a_v.substr(0, comma)), a_default.key1);
				hk.key2 = ParseUInt(Trim(a_v.substr(comma + 1)), 0);
			}
			if (hk.key1 == 0) {  // key2 without key1 is meaningless
				hk.key2 = 0;
			}
			return hk;
		}

		std::string NumStr(float a_value)
		{
			char buf[32];
			std::snprintf(buf, sizeof(buf), "%.2f", a_value);
			return buf;
		}

		std::string HotkeyToString(const Hotkey& a_hk)
		{
			char buf[32];
			std::snprintf(buf, sizeof(buf), "0x%02X,0x%02X", a_hk.key1, a_hk.key2);
			return buf;
		}

		bool Apply(Settings* a_s, const std::string& a_section, const std::string& a_key, const std::string& a_value)
		{
			const auto sec = Lower(a_section);
			const auto key = Lower(a_key);

			if (sec == "upscaling") {
				if (key == "enabled") {
					if (a_s)
						a_s->upscaling = ParseBool(a_value, a_s->upscaling);
					return true;
				}
				if (key == "versionwithenb") {
					if (a_s) {
						std::lock_guard lock(g_versionMutex);
						g_enbVersion = a_value.empty() ? "Auto" : std::string(a_value);
					}
					return true;
				}
				if (key == "rendersmallerwithenb") {
					if (a_s)
						a_s->renderSmallerWithEnb = ParseBool(a_value, a_s->renderSmallerWithEnb);
					return true;
				}
				if (key == "lowerresolutionwithenb") {
					if (a_s)
						a_s->lowerResolutionWithEnb = ParseBool(a_value, a_s->lowerResolutionWithEnb);
					return true;
				}
				if (key == "quality") {
					if (a_s)
						a_s->quality = std::min<std::uint32_t>(ParseUInt(a_value, a_s->quality), 4);
					return true;
				}
				if (key == "sharpness") {
					if (a_s)
						a_s->sharpness = std::clamp(ParseFloat(a_value, a_s->sharpness), 0.0f, 1.0f);
					return true;
				}
				if (key == "version") {
					if (a_s) {
						const auto v = Trim(a_value);
						std::lock_guard lock(g_versionMutex);
						a_s->upscalerVersion = v.empty() ? "Auto" : v;
					}
					return true;
				}
				if (key == "backend") {
					if (a_s)
						a_s->upscalerBackend = std::min<std::uint32_t>(ParseUInt(a_value, a_s->upscalerBackend), 2);
					return true;
				}
				if (key == "dlsspreset") {
					if (a_s)
						a_s->dlssPreset = std::min<std::uint32_t>(ParseUInt(a_value, a_s->dlssPreset), 4);
					return true;
				}
			} else if (sec == "neuralrendering") {
				if (key == "enabled") {
					if (a_s)
						a_s->neuralRendering = ParseBool(a_value, a_s->neuralRendering);
					return true;
				}
				if (key == "intensity") {
					if (a_s)
						a_s->neuralRenderingIntensity = std::clamp(ParseFloat(a_value, a_s->neuralRenderingIntensity), 0.0f, 1.0f);
					return true;
				}
			} else if (sec == "enb") {
				if (key == "backend") {
					if (a_s)
						a_s->enbUpscalerBackend = std::min<std::uint32_t>(ParseUInt(a_value, a_s->enbUpscalerBackend), 1);
					return true;
				}
				if (key == "rendersmaller") {
					if (a_s)
						a_s->renderSmallerWithEnb = ParseBool(a_value, a_s->renderSmallerWithEnb);
					return true;
				}
				if (key == "rendersize") {
					if (a_s)
						a_s->enbQuality = std::min<std::uint32_t>(ParseUInt(a_value, a_s->enbQuality), 4);
					return true;
				}
				if (key == "fsrversion") {
					if (a_s) {
						std::lock_guard lock(g_versionMutex);
						g_enbVersion = a_value.empty() ? "Auto" : std::string(a_value);
					}
					return true;
				}
				if (key == "sharpness") {
					if (a_s)
						a_s->enbSharpness = std::clamp(ParseFloat(a_value, a_s->enbSharpness), 0.0f, 1.0f);
					return true;
				}
				if (key == "sharpui") {
					if (a_s)
						a_s->enbSharpUI = ParseBool(a_value, a_s->enbSharpUI);
					return true;
				}
				if (key == "texturesharpening") {
					if (a_s)
						a_s->enbTextureSharpening = ParseBool(a_value, a_s->enbTextureSharpening);
					return true;
				}
			} else if (sec == "framerate") {
				if (key == "cap") {
					if (a_s)
						a_s->fpsCap = std::min<std::uint32_t>(ParseUInt(a_value, a_s->fpsCap), 1000);
					return true;
				}
				if (key == "vsync") {
					if (a_s)
						a_s->vsyncOverride = std::min<std::uint32_t>(ParseUInt(a_value, a_s->vsyncOverride), 2);
					return true;
				}
				if (key == "forceoverridevsyncandcap") {
					if (a_s)
						a_s->forceUnlockFramerate = ParseBool(a_value, a_s->forceUnlockFramerate);
					return true;
				}
			} else if (sec == "gpu") {
				if (key == "spoofnvidia") {
					if (a_s)
						a_s->spoofNvidia = ParseBool(a_value, a_s->spoofNvidia);
					return true;
				}
			} else if (sec == "optiscaler") {
				if (key == "enabled") {
					if (a_s)
						a_s->optiScaler = ParseBool(a_value, a_s->optiScaler);
					return true;
				}
				if (key == "lastshortcutkey") {
					if (a_s) {
						char* end = nullptr;
						const long v = std::strtol(a_value.c_str(), &end, 0);
						if (end != a_value.c_str() && v > 0 && v <= 0xFF)
							a_s->optiScalerLastShortcutKey = static_cast<std::int32_t>(v);
					}
					return true;
				}
			} else if (sec == "framegeneration") {
				if (key == "enabled") {
					if (a_s)
						a_s->frameGeneration = ParseBool(a_value, a_s->frameGeneration);
					return true;
				}
				if (key == "asynccompute") {
					if (a_s)
						a_s->frameGenerationAsync = ParseBool(a_value, a_s->frameGenerationAsync);
					return true;
				}
				if (key == "allowinmenus") {
					if (a_s)
						a_s->frameGenerationInMenus = ParseBool(a_value, a_s->frameGenerationInMenus);
					return true;
				}
				if (key == "allowinloadingscreens") {
					if (a_s)
						a_s->frameGenerationInLoading = ParseBool(a_value, a_s->frameGenerationInLoading);
					return true;
				}
				if (key == "replaceswapchain") {
					if (a_s)
						a_s->replaceSwapChain = ParseBool(a_value, a_s->replaceSwapChain);
					return true;
				}
				if (key == "framelimiter") {
					if (a_s)
						a_s->frameLimiter = ParseBool(a_value, a_s->frameLimiter);
					return true;
				}
				if (key == "allowbelow120hz") {
					if (a_s)
						a_s->frameGenerationLowRefresh = ParseBool(a_value, a_s->frameGenerationLowRefresh);
					return true;
				}
				if (key == "backend") {
					if (a_s)
						a_s->frameGenBackend = std::min<std::uint32_t>(ParseUInt(a_value, a_s->frameGenBackend), 2);
					return true;
				}
				if (key == "dlssgframes") {
					if (a_s)
						a_s->dlssgGenerated = std::clamp<std::uint32_t>(ParseUInt(a_value, a_s->dlssgGenerated), 1, 9);
					return true;
				}
				if (key == "lowlatency") {
					if (a_s)
						a_s->reflexMode = std::min<std::uint32_t>(ParseUInt(a_value, a_s->reflexMode), 2);
					return true;
				}
			} else if (sec == "hotkeys") {
				if (key == "toggleframegeneration") {
					if (a_s) {
						const auto parsed = ParseHotkey(a_value, ReadHotkey(a_s->toggleFrameGeneration));
						WriteHotkey(a_s->toggleFrameGeneration, parsed.key1, parsed.key2);
					}
					return true;
				}
				if (key == "toggleupscaling") {
					if (a_s) {
						const auto parsed = ParseHotkey(a_value, ReadHotkey(a_s->toggleUpscaling));
						WriteHotkey(a_s->toggleUpscaling, parsed.key1, parsed.key2);
					}
					return true;
				}
				if (key == "toggleoverlay") {
					if (a_s) {
						const auto parsed = ParseHotkey(a_value, ReadHotkey(a_s->toggleOverlay));
						WriteHotkey(a_s->toggleOverlay, parsed.key1, parsed.key2);
					}
					return true;
				}
				if (key == "openoptiscalerwindow") {
					if (a_s) {
						const auto parsed = ParseHotkey(a_value, ReadHotkey(a_s->openOptiScalerWindow));
						WriteHotkey(a_s->openOptiScalerWindow, parsed.key1, parsed.key2);
					}
					return true;
				}
			} else if (sec == "overlay") {
				if (key == "enabled") {
					if (a_s)
						a_s->showOverlay = ParseBool(a_value, a_s->showOverlay);
					return true;
				}
				if (key == "corner") {
					if (a_s)
						a_s->overlayCorner = std::min<std::uint32_t>(ParseUInt(a_value, a_s->overlayCorner), 3);
					return true;
				}
				if (key == "diagnosticslog") {
					if (a_s)
						a_s->diagnosticsLog = ParseBool(a_value, a_s->diagnosticsLog);
					return true;
				}
				if (key == "size") {
					if (a_s)
						a_s->overlaySize = std::min<std::uint32_t>(ParseUInt(a_value, a_s->overlaySize), 2);
					return true;
				}
				if (key == "showversion") {
					if (a_s)
						a_s->overlayVersion = ParseBool(a_value, a_s->overlayVersion);
					return true;
				}
				if (key == "showrealfps") {
					if (a_s)
						a_s->overlayRealFps = ParseBool(a_value, a_s->overlayRealFps);
					return true;
				}
				if (key == "showshownfps") {
					if (a_s)
						a_s->overlayShownFps = ParseBool(a_value, a_s->overlayShownFps);
					return true;
				}
				if (key == "showframetime") {
					if (a_s)
						a_s->overlayFrameTime = ParseBool(a_value, a_s->overlayFrameTime);
					return true;
				}
				if (key == "showlows") {
					if (a_s)
						a_s->overlayLows = ParseBool(a_value, a_s->overlayLows);
					return true;
				}
				if (key == "showgraph") {
					if (a_s)
						a_s->overlayGraph = ParseBool(a_value, a_s->overlayGraph);
					return true;
				}
				if (key == "showupscaler") {
					if (a_s)
						a_s->overlayUpscaler = ParseBool(a_value, a_s->overlayUpscaler);
					return true;
				}
				if (key == "showframegen") {
					if (a_s)
						a_s->overlayFrameGen = ParseBool(a_value, a_s->overlayFrameGen);
					return true;
				}
				if (key == "showlatency") {
					if (a_s)
						a_s->overlayLatency = ParseBool(a_value, a_s->overlayLatency);
					return true;
				}
				if (key == "showgpu") {
					if (a_s)
						a_s->overlayGpu = ParseBool(a_value, a_s->overlayGpu);
					return true;
				}
				if (key == "showvram") {
					if (a_s)
						a_s->overlayVram = ParseBool(a_value, a_s->overlayVram);
					return true;
				}
				if (key == "showcpu") {
					if (a_s)
						a_s->overlayCpu = ParseBool(a_value, a_s->overlayCpu);
					return true;
				}
				if (key == "showram") {
					if (a_s)
						a_s->overlayRam = ParseBool(a_value, a_s->overlayRam);
					return true;
				}
				if (key == "showgputime") {
					if (a_s)
						a_s->overlayGpuTime = ParseBool(a_value, a_s->overlayGpuTime);
					return true;
				}
			}

			return false;
		}

		std::optional<std::filesystem::path> BackupIniPath()
		{
			auto dir = SKSE::log::log_directory();
			if (!dir)
				return std::nullopt;
			return *dir / "FSR4Standalone_settings.ini";
		}

		std::optional<std::filesystem::path> CorruptIniPath()
		{
			auto dir = SKSE::log::log_directory();
			if (!dir)
				return std::nullopt;
			return *dir / "FSR4Standalone_corrupt.ini";
		}

		bool ReadFileBytes(const std::filesystem::path& a_path, std::string& a_out)
		{
			std::ifstream in(a_path, std::ios::binary);
			if (!in.is_open())
				return false;
			a_out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
			return !in.bad();
		}

		bool WriteFileInPlace(const std::filesystem::path& a_path, const std::string& a_content)
		{
			std::error_code ec;
			if (a_path.has_parent_path()) {
				std::filesystem::create_directories(a_path.parent_path(), ec);
			}

			// Write in place (open/truncate existing handle directly, create only if missing)
			// to preserve MO2 mod-folder routing (no Overwrite leftovers) and Vortex hardlinks;
			// the begin/end markers guard against mid-write truncation.
			HANDLE h = CreateFileW(
				a_path.c_str(),
				GENERIC_WRITE,
				FILE_SHARE_READ,
				nullptr,
				CREATE_ALWAYS,
				FILE_ATTRIBUTE_NORMAL,
				nullptr);
			if (h == INVALID_HANDLE_VALUE) {
				return false;
			}

			const char* ptr = a_content.data();
			std::size_t remaining = a_content.size();
			bool ok = true;
			while (remaining > 0) {
				const DWORD chunk = static_cast<DWORD>(std::min<std::size_t>(remaining, 0x40000000u));
				DWORD written = 0;
				if (!WriteFile(h, ptr, chunk, &written, nullptr) || written == 0) {
					ok = false;
					break;
				}
				ptr += written;
				remaining -= written;
			}

			if (ok && !FlushFileBuffers(h)) {
				ok = false;
			}
			CloseHandle(h);
			return ok;
		}

		bool WriteFileAtomic(const std::filesystem::path& a_path, const std::string& a_content)
		{
			std::error_code ec;
			if (a_path.has_parent_path()) {
				std::filesystem::create_directories(a_path.parent_path(), ec);
			}

			std::filesystem::path tmpPath = a_path;
			tmpPath += L".tmp";

			{
				std::ofstream out(tmpPath, std::ios::trunc | std::ios::binary);
				if (!out.is_open()) {
					return false;
				}
				if (!a_content.empty()) {
					out.write(a_content.data(), static_cast<std::streamsize>(a_content.size()));
				}
				out.flush();
				if (!out.good()) {
					out.close();
					std::filesystem::remove(tmpPath, ec);
					return false;
				}
			}

			if (!MoveFileExW(tmpPath.c_str(), a_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
				if (!MoveFileExW(tmpPath.c_str(), a_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
					std::filesystem::remove(tmpPath, ec);
					return false;
				}
			}
			return true;
		}

		void QuarantineDamagedIni(const std::string& a_bytes)
		{
			const auto corrupt = CorruptIniPath();
			if (!corrupt)
				return;
			if (WriteFileAtomic(*corrupt, a_bytes)) {
				logger::warn("Config: quarantined damaged INI to {}", corrupt->string());
			} else {
				logger::warn("Config: failed to quarantine damaged INI to {}", corrupt->string());
			}
		}

		struct ParseResult
		{
			bool damaged = false;
			std::string damageReason;
			bool freshInstall = false;
			bool hasBeginMarker = false;
			bool hasEndMarker = false;
			std::size_t recognizedKeys = 0;
			std::vector<std::size_t> skippedLines;
		};

		ParseResult ParseIniBytes(const std::string& a_bytes, Settings* a_target)
		{
			ParseResult res;

			if (a_bytes.empty()) {
				res.damaged = true;
				res.damageReason = "file is empty";
				return res;
			}

			for (const unsigned char c : a_bytes) {
				if (c == 0x00) {
					res.damaged = true;
					res.damageReason = "file contains NUL byte";
					return res;
				}
				if ((c < 0x20 && c != '\t' && c != '\n' && c != '\r') || c == 0x7F) {
					res.damaged = true;
					res.damageReason = "file contains non-text binary bytes";
					return res;
				}
			}

			std::string_view view(a_bytes);
			if (view.size() >= 3 &&
				static_cast<unsigned char>(view[0]) == 0xEF &&
				static_cast<unsigned char>(view[1]) == 0xBB &&
				static_cast<unsigned char>(view[2]) == 0xBF) {
				view.remove_prefix(3);
			}

			const bool allWhitespace = std::ranges::all_of(view, [](unsigned char c) {
				return c == ' ' || c == '\t' || c == '\r' || c == '\n';
			});
			if (allWhitespace) {
				res.damaged = true;
				res.damageReason = "file is empty or whitespace-only";
				return res;
			}

			{
				std::istringstream markerIn{ std::string(view) };
				std::string markerLine;
				while (std::getline(markerIn, markerLine)) {
					const auto trimmed = Trim(markerLine);
					if (trimmed == kIniBeginMarker) {
						res.hasBeginMarker = true;
					} else if (trimmed == kIniEndMarker) {
						res.hasEndMarker = true;
					}
				}
			}

			if (res.hasBeginMarker && !res.hasEndMarker) {
				res.damaged = true;
				res.damageReason = "file is truncated (missing end marker)";
				return res;
			}

			std::istringstream in{ std::string(view) };
			std::string section;
			bool inMalformedSection = false;
			std::string line;
			std::size_t lineNo = 0;
			while (std::getline(in, line)) {
				++lineNo;
				if (const auto semi = line.find(';'); semi != std::string::npos) {
					line.erase(semi);
				}
				if (const auto slashes = line.find("//"); slashes != std::string::npos) {
					line.erase(slashes);
				}
				line = Trim(line);
				if (line.empty() || line[0] == '#') {
					continue;
				}
				if (line.front() == '[') {
					const auto closeBracket = line.find(']');
					std::string secName;
					if (closeBracket == line.size() - 1) {
						secName = Trim(line.substr(1, closeBracket - 1));
					}
					if (secName.empty() || secName.find('[') != std::string::npos) {
						if (a_target) {
							logger::warn("Config: malformed section header at line {} ({}); skipping keys until next valid section", lineNo, line);
						}
						inMalformedSection = true;
						section.clear();
						res.skippedLines.push_back(lineNo);
						continue;
					}
					inMalformedSection = false;
					section = secName;
					continue;
				}
				if (inMalformedSection) {
					res.skippedLines.push_back(lineNo);
					continue;
				}
				const auto eq = line.find('=');
				if (eq == std::string::npos || section.empty()) {
					res.skippedLines.push_back(lineNo);
					continue;
				}
				const auto key = Trim(line.substr(0, eq));
				const auto val = Trim(line.substr(eq + 1));
				if (key.empty() || val.empty()) {
					res.skippedLines.push_back(lineNo);
					continue;
				}
				if (Lower(section) == "internal" && Lower(key) == "freshinstall") {
					res.freshInstall = ParseBool(val, false);
					continue;
				}
				if (Apply(a_target, section, key, val)) {
					++res.recognizedKeys;
				} else {
					res.skippedLines.push_back(lineNo);
				}
			}

			if (res.recognizedKeys == 0) {
				res.damaged = true;
				res.damageReason = "no recognized valid settings keys found";
			}
			return res;
		}

		void LogSkippedLines(std::string_view a_source, const std::vector<std::size_t>& a_lines)
		{
			if (a_lines.empty())
				return;

			std::string list;
			const std::size_t limit = std::min<std::size_t>(a_lines.size(), 20);
			for (std::size_t i = 0; i < limit; ++i) {
				if (i > 0)
					list += ", ";
				list += std::to_string(a_lines[i]);
			}
			if (a_lines.size() > limit) {
				list += std::format(", ... (+{} more)", a_lines.size() - limit);
			}
			logger::warn("Config: skipped {} invalid/unknown line(s) in {} (lines: {})", a_lines.size(), a_source, list);
		}

		void RefreshBackupFromCurrentIni()
		{
			const auto backup = BackupIniPath();
			if (!backup)
				return;

			std::string iniBytes;
			if (!ReadFileBytes(kIniPath, iniBytes)) {
				logger::warn("Config: skipping settings backup refresh ({} does not exist or could not be read)", kIniPath);
				return;
			}

			const auto probe = ParseIniBytes(iniBytes, nullptr);
			if (probe.damaged) {
				logger::warn("Config: skipping settings backup refresh ({} is damaged: {}); keeping existing backup untouched", kIniPath, probe.damageReason);
				return;
			}
			if (probe.freshInstall) {
				logger::warn("Config: skipping settings backup refresh ({} contains FreshInstall marker); keeping existing backup untouched", kIniPath);
				return;
			}

			std::string backupContent = iniBytes;
			if (!probe.hasBeginMarker) {
				std::string_view body(iniBytes);
				if (body.size() >= 3 &&
					static_cast<unsigned char>(body[0]) == 0xEF &&
					static_cast<unsigned char>(body[1]) == 0xBB &&
					static_cast<unsigned char>(body[2]) == 0xBF) {
					body.remove_prefix(3);
				}
				std::string wrapped;
				wrapped.reserve(kIniBeginMarker.size() + 1 + body.size() + 2 + kIniEndMarker.size() + 1);
				wrapped.append(kIniBeginMarker);
				wrapped.push_back('\n');
				wrapped.append(body);
				if (!probe.hasEndMarker) {
					if (!wrapped.empty() && wrapped.back() != '\n') {
						wrapped.push_back('\n');
					}
					wrapped.append(kIniEndMarker);
					wrapped.push_back('\n');
				}
				backupContent = std::move(wrapped);
			}

			std::error_code ec;
			std::string backupBytes;
			if (std::filesystem::exists(*backup, ec) && ReadFileBytes(*backup, backupBytes) && backupBytes == backupContent)
				return;

			if (WriteFileAtomic(*backup, backupContent)) {
				logger::info("Config: refreshed settings backup {}", backup->string());
			} else {
				logger::warn("Config: failed to refresh settings backup {}", backup->string());
			}
		}

		void SaveImpl(bool a_writeBackup);

		bool TryRestoreFromBackup(Settings& a_s, const char* a_reason, bool* a_backupPresent = nullptr)
		{
			if (a_backupPresent)
				*a_backupPresent = false;

			const auto backup = BackupIniPath();
			if (!backup)
				return false;

			std::error_code ec;
			if (!std::filesystem::exists(*backup, ec))
				return false;

			if (a_backupPresent)
				*a_backupPresent = true;

			std::string backupBytes;
			if (!ReadFileBytes(*backup, backupBytes)) {
				logger::warn("Config: settings backup {} could not be read; cannot restore", backup->string());
				return false;
			}

			const auto probe = ParseIniBytes(backupBytes, nullptr);
			if (probe.damaged) {
				logger::warn("Config: settings backup {} is damaged ({}); cannot restore", backup->string(), probe.damageReason);
				return false;
			}

			const auto applied = ParseIniBytes(backupBytes, &a_s);
			LogSkippedLines(backup->string(), applied.skippedLines);

			logger::info("Config: restored settings from {} ({})", backup->string(), a_reason);
			SaveImpl(false);
			return true;
		}
	}

	Settings& Get()
	{
		static Settings s;
		return s;
	}

	Status& GetStatus()
	{
		static Status s;
		return s;
	}

	std::string GetUpscalerVersion()
	{
		std::lock_guard lock(g_versionMutex);
		return Get().upscalerVersion;
	}

	void SetUpscalerVersion(const std::string& a_version)
	{
		{
			std::lock_guard lock(g_versionMutex);
			Get().upscalerVersion = a_version.empty() ? "Auto" : a_version;
		}
		upscalerVersionDirty = true;
	}

	std::string GetEnbUpscalerVersion()
	{
		std::lock_guard lock(g_versionMutex);
		return g_enbVersion;
	}

	void SetEnbUpscalerVersion(const std::string& a_version)
	{
		{
			std::lock_guard lock(g_versionMutex);
			g_enbVersion = a_version.empty() ? "Auto" : a_version;
		}
		upscalerVersionDirty = true;
	}

	std::string EffectiveUpscalerVersion()
	{
		bool enb = false;
		{
			auto& st = GetStatus();
			std::scoped_lock lock(st.mutex);
			enb = st.enbDetected;
		}
		return enb ? GetEnbUpscalerVersion() : GetUpscalerVersion();
	}

	void Load()
	{
		auto& s = Get();

		std::string iniBytes;
		if (!ReadFileBytes(kIniPath, iniBytes)) {
			if (TryRestoreFromBackup(s, "missing or unreadable INI")) {
				CaptureStartup();
				return;
			}
			logger::info("Config: {} not found or unreadable and no valid backup exists, writing defaults", kIniPath);
			SaveImpl(false);
			CaptureStartup();
			return;
		}

		const auto probe = ParseIniBytes(iniBytes, nullptr);
		if (probe.damaged) {
			logger::warn("Config: {} is damaged ({}); quarantining and attempting restore from backup", kIniPath, probe.damageReason);
			QuarantineDamagedIni(iniBytes);
			if (TryRestoreFromBackup(s, "damaged INI")) {
				CaptureStartup();
				return;
			}
			logger::warn("Config: no valid backup available to restore {}; writing defaults", kIniPath);
			SaveImpl(false);
			CaptureStartup();
			return;
		}

		if (probe.freshInstall) {
			bool backupPresent = false;
			if (TryRestoreFromBackup(s, "mod update", &backupPresent)) {
				logger::info("Config: loaded {}", kIniPath);
				CaptureStartup();
				return;
			}
			const auto applied = ParseIniBytes(iniBytes, &s);
			LogSkippedLines(kIniPath, applied.skippedLines);
			if (!backupPresent) {
				logger::info("Config: fresh install with no backup; saving loaded settings to remove FreshInstall marker and creating initial backup");
				SaveImpl(false);
				if (!saveFailed.load()) {
					RefreshBackupFromCurrentIni();
				}
			} else {
				logger::warn("Config: fresh install with damaged existing backup; keeping loaded settings and leaving existing backup untouched");
				SaveImpl(false);
			}
		} else {
			const auto applied = ParseIniBytes(iniBytes, &s);
			LogSkippedLines(kIniPath, applied.skippedLines);
			RefreshBackupFromCurrentIni();
		}

		logger::info("Config: loaded {}", kIniPath);
		CaptureStartup();
	}

	const StartupValues& Startup() { return startupValues; }

	Hotkey ReadHotkey(const Hotkey& a_hotkey)
	{
		std::lock_guard lock(g_hotkeyMutex);
		return a_hotkey;
	}

	void WriteHotkey(Hotkey& a_hotkey, std::uint32_t a_key1, std::uint32_t a_key2)
	{
		std::lock_guard lock(g_hotkeyMutex);
		a_hotkey.key1 = a_key1;
		a_hotkey.key2 = a_key2;
	}

	void MarkDirty()
	{
		lastEditMs = GetTickCount64();
		{
			std::lock_guard lock(g_autoSaveMutex);
			dirty = true;
		}
		g_autoSaveCv.notify_one();
	}

	namespace
	{
		std::string SerializeSettings()
		{
			auto& s = Get();

			// Re-clamp in case the menu wrote something out of range.
			const auto quality = std::min<std::uint32_t>(s.quality.load(), 4);
			const auto sharp = std::clamp(s.sharpness.load(), 0.0f, 1.0f);

			char sharpBuf[32];
			std::snprintf(sharpBuf, sizeof(sharpBuf), "%.2f", sharp);

			const auto b = [](bool v) { return v ? "true" : "false"; };

			const auto hkFg = ReadHotkey(s.toggleFrameGeneration);
			const auto hkUp = ReadHotkey(s.toggleUpscaling);
			const auto hkOv = ReadHotkey(s.toggleOverlay);
			const auto hkOpti = ReadHotkey(s.openOptiScalerWindow);

			std::ostringstream o;
			o << kIniBeginMarker << "\n"
			  << "; FSR4Standalone settings. Edited by the in-game menu (SKSE Menu Framework) or by hand.\n\n"
			  << "[Upscaling]\n"
			  << "; Replace the game's TAA with upscaling (see Backend). false = leave TAA alone (frame generation only).\n"
			  << "Enabled=" << b(s.upscaling.load()) << "\n"
			  << "; 0 = Native AA (100%), 1 = Quality (67%), 2 = Balanced (59%), 3 = Performance (50%), 4 = Ultra Performance (33%).\n"
			  << "Quality=" << quality << "\n"
			  << "; RCAS sharpening strength, 0.0 to 1.0.\n"
			  << "Sharpness=" << sharpBuf << "\n"
			  << "; FSR provider name, or Auto for the newest the GPU/driver supports.\n"
			  << "Version=" << GetUpscalerVersion() << "\n"
			  << "; Upscaler: 0 = AMD FSR, 1 = Intel XeSS, 2 = NVIDIA DLSS (DLAA at Native AA). Falls back to FSR if unavailable.\n"
			  << "Backend=" << s.upscalerBackend.load() << "\n"
			  << "; DLSS model preset: 0 = default, 1 = J, 2 = K, 3 = L, 4 = M.\n"
			  << "DLSSPreset=" << s.dlssPreset.load() << "\n"
			  << "\n"
			  << "[ENB]\n"
			  << "; ENB profile: used only while ENB is present; the [Upscaling] settings apply without ENB.\n"
			  << "; Upscaler with ENB: 0 = AMD FSR, 1 = Intel XeSS. Live.\n"
			  << "Backend=" << s.enbUpscalerBackend.load() << "\n"
			  << "; FSR version: FSR 3 = newest FSR 3.x (fast at native, like doodlum's ENB Anti-Aliasing), FSR 4 = newest\n"
			  << "; FSR 4.x (best quality), Auto, or an exact name from the menu. Live.\n"
			  << "FSRVersion=" << GetEnbUpscalerVersion() << "\n"
			  << "; FSR sharpening with ENB, 0.0 to 1.0. Live.\n"
			  << "Sharpness=" << NumStr(s.enbSharpness.load()) << "\n"
			  << "; Render smaller for more FPS: the game and ENB render at RenderSize, FSR brings it back to full size.\n"
			  << "; false = FSR as native anti-aliasing. Restart.\n"
			  << "RenderSmaller=" << b(s.renderSmallerWithEnb.load()) << "\n"
			  << "; Render size when rendering smaller: 1 = 67%, 2 = 59%, 3 = 50%, 4 = 33%. Restart.\n"
			  << "RenderSize=" << s.enbQuality.load() << "\n"
			  << "; Native-resolution UI: HUD and menus are drawn at full resolution in their own layer and laid over\n"
			  << "; the upscaled frame. false = the UI is upscaled with the frame. Live.\n"
			  << "SharpUI=" << b(s.enbSharpUI.load()) << "\n"
			  << "; Texture sharpening: negative texture LOD bias (full-res bias when rendering smaller, -0.5 for Native AA). Restart.\n"
			  << "TextureSharpening=" << b(s.enbTextureSharpening.load()) << "\n\n"
			  << "[NeuralRendering]\n"
			  << "; NVIDIA DLSS 5 Neural Rendering on the upscaled frame. Needs nvngx_dlssnr.dll in SKSE\\Plugins\\FSR4Standalone\\\n"
			  << "; and an RTX GPU (or a DLSS-on-AMD layer such as DLSS-NR-on-AMD).\n"
			  << "Enabled=" << b(s.neuralRendering.load()) << "\n"
			  << "; Blend of the Neural Rendering result, 0.0 to 1.0.\n"
			  << "Intensity=" << NumStr(s.neuralRenderingIntensity.load()) << "\n\n"
			  << "[FrameGeneration]\n"
			  << "; Generate extra frames (needs the D3D12 swap chain, i.e. borderless/windowed).\n"
			  << "Enabled=" << b(s.frameGeneration.load()) << "\n"
			  << "; Run FSR frame generation on an async compute queue alongside rendering. Usually smoother;\n"
			  << "; turn off if you see stutter, flicker or crashes. Live.\n"
			  << "AsyncCompute=" << b(s.frameGenerationAsync.load()) << "\n"
			  << "; Keep generating frames while a game menu is open (menus that stop the 3D scene are\n"
			  << "; interpolated without motion vectors). Live.\n"
			  << "AllowInMenus=" << b(s.frameGenerationInMenus.load()) << "\n"
			  << "; Keep generating frames during loading screens (interpolated without motion vectors if needed). Live.\n"
			  << "AllowInLoadingScreens=" << b(s.frameGenerationInLoading.load()) << "\n"
			  << "; Replace the game's swap chain (needed for frame generation; works under ENB/ReShade).\n"
			  << "; false = leave the swap chain to ENB/ReShade: no frame generation, upscaling still works. Restart.\n"
			  << "ReplaceSwapChain=" << b(s.replaceSwapChain.load()) << "\n"
			  << "; Pace frames to the refresh rate when VSync is off (for VRR displays).\n"
			  << "FrameLimiter=" << b(s.frameLimiter.load()) << "\n"
			  << "; Allow frame generation on displays below 120 Hz. Live.\n"
			  << "AllowBelow120Hz=" << b(s.frameGenerationLowRefresh.load()) << "\n"
			  << "; Frame generator: 0 = AMD FSR FG, 1 = Intel XeFG (+XeLL), 2 = NVIDIA DLSS-G (+Reflex). Restart required.\n"
			  << "Backend=" << s.frameGenBackend.load() << "\n"
			  << "; Generated frames per real frame for DLSS-G and XeFG: 1 = 2x, 2 = 3x, 3 = 4x (capped by what the\n"
			  << "; runtime supports). FSR FG is always 2x. Live.\n"
			  << "DLSSGFrames=" << s.dlssgGenerated.load() << "\n"
			  << "; Low latency (AMD Anti-Lag 2 with FSR FG, Intel XeLL with XeFG, NVIDIA Reflex with DLSS-G): 0 = off, 1 = on, 2 = on + boost (Reflex only).\n"
			  << "LowLatency=" << s.reflexMode.load() << "\n\n"
			  << "[FrameRate]\n"
			  << "; FPS cap on frames shown (generated ones included), enforced last before the display, so it\n"
			  << "; wins over in-game limiters that are set higher. 0 = off. Live.\n"
			  << "Cap=" << s.fpsCap.load() << "\n"
			  << "; VSync: 0 = auto (off while FG generates), 1 = force off, 2 = force on. Live.\n"
			  << "VSync=" << s.vsyncOverride.load() << "\n"
			  << "; Force override VSync and FPS cap: forces VSync off, disables all plugin/XeLL caps, and clears iVSyncPresentInterval. Live.\n"
			  << "ForceOverrideVsyncAndCap=" << b(s.forceUnlockFramerate.load()) << "\n\n"
			  << "[GPU]\n"
			  << "; Report the GPU as an NVIDIA RTX 4090 to NVIDIA components only (Streamline, NGX), for use with a\n"
			  << "; DLSS-on-AMD layer such as DLSS-NR-on-AMD / OptiScaler. Restart required.\n"
			  << "SpoofNvidia=" << b(s.spoofNvidia.load()) << "\n\n"
			  << "[OptiScaler]\n"
			  << "; Load Data\\OptiScaler\\OptiScaler.asi (fallback OptiScaler.dll) and hand off a plain D3D12 swap chain\n"
			  << "; so OptiScaler can own both upscaling and frame generation (press Insert in-game). Restart required.\n"
			  << "Enabled=" << b(s.optiScaler.load()) << "\n"
			  << "; Remembered Virtual-Key code for OptiScaler's own menu when 'Keep OptiScaler's own menu' is toggled back on.\n"
			  << "LastShortcutKey=" << std::format("0x{:02X}", static_cast<unsigned int>(std::clamp(s.optiScalerLastShortcutKey.load(), 1, 255))) << "\n\n"
			  << "[Overlay]\n"
			  << "; Performance overlay. Every Show* line is a separate item. All live.\n"
			  << "Enabled=" << b(s.showOverlay.load()) << "\n"
			  << "; 0 = top-left, 1 = top-right, 2 = bottom-left, 3 = bottom-right.\n"
			  << "Corner=" << s.overlayCorner.load() << "\n"
			  << "; 0 = small, 1 = normal, 2 = large.\n"
			  << "Size=" << s.overlaySize.load() << "\n"
			  << "ShowVersion=" << b(s.overlayVersion.load()) << "\n"
			  << "ShowRealFPS=" << b(s.overlayRealFps.load()) << "\n"
			  << "ShowShownFPS=" << b(s.overlayShownFps.load()) << "\n"
			  << "ShowFrameTime=" << b(s.overlayFrameTime.load()) << "\n"
			  << "ShowLows=" << b(s.overlayLows.load()) << "\n"
			  << "ShowGraph=" << b(s.overlayGraph.load()) << "\n"
			  << "ShowUpscaler=" << b(s.overlayUpscaler.load()) << "\n"
			  << "ShowFrameGen=" << b(s.overlayFrameGen.load()) << "\n"
			  << "ShowLatency=" << b(s.overlayLatency.load()) << "\n"
			  << "ShowGPU=" << b(s.overlayGpu.load()) << "\n"
			  << "ShowVRAM=" << b(s.overlayVram.load()) << "\n"
			  << "ShowCPU=" << b(s.overlayCpu.load()) << "\n"
			  << "ShowRAM=" << b(s.overlayRam.load()) << "\n"
			  << "ShowGPUTime=" << b(s.overlayGpuTime.load()) << "\n"
			  << "; Write one line of frame statistics per second to FSR4Standalone.log.\n"
			  << "DiagnosticsLog=" << b(s.diagnosticsLog.load()) << "\n\n"
			  << "[Hotkeys]\n"
			  << "; Two numbers per binding: key1,key2 (key2 = 0 for a single key, 0,0 = unbound).\n"
			  << "; Keyboard = DirectInput scan code (0x2A = Left Shift, 0x43 = F9). Mouse = 0x100 + button (0x100 = Left).\n"
			  << "; Both keys must be held; order does not matter.\n"
			  << "ToggleFrameGeneration=" << HotkeyToString(hkFg) << "\n"
			  << "ToggleUpscaling=" << HotkeyToString(hkUp) << "\n"
			  << "ToggleOverlay=" << HotkeyToString(hkOv) << "\n"
			  << "OpenOptiScalerWindow=" << HotkeyToString(hkOpti) << "\n";

			if (s.lowerResolutionWithEnb.load())
				o << "\n; Legacy option (preserved because enabled).\n[Upscaling]\nLowerResolutionWithENB=true\n";

			o << "\n" << kIniEndMarker << "\n";
			return o.str();
		}

		void SaveImpl(bool a_writeBackup)
		{
			static std::mutex saveMutex;
			std::scoped_lock lock(saveMutex);
			// Clear dirty before snapshotting settings so an edit during Save() isn't lost, and a
			// locked/read-only file never triggers an infinite retry loop.
			{
				std::lock_guard dirtyLock(g_autoSaveMutex);
				dirty = false;
			}

			const std::string content = SerializeSettings();

			const std::filesystem::path iniPath(kIniPath);
			if (!WriteFileInPlace(iniPath, content)) {
				saveFailed = true;
				logger::warn("Config: could not write {}", kIniPath);
				return;
			}
			saveFailed = false;

			if (a_writeBackup) {
				if (const auto backup = BackupIniPath(); backup) {
					if (!WriteFileAtomic(*backup, content)) {
						logger::warn("Config: failed to write settings backup {}", backup->string());
					}
				}
			}
		}

		void AutoSaveLoop()
		{
			constexpr std::uint64_t kDebounceMs = 500;
			std::unique_lock lock(g_autoSaveMutex);
			for (;;) {
				g_autoSaveCv.wait(lock, []() {
					return g_autoSaveStopping || dirty.load();
				});
				if (g_autoSaveStopping) {
					break;
				}

				const auto now = GetTickCount64();
				const auto lastEdit = lastEditMs.load();
				if (lastEdit != 0 && now >= lastEdit && (now - lastEdit) < kDebounceMs) {
					const auto remaining = kDebounceMs - (now - lastEdit);
					g_autoSaveCv.wait_for(lock, std::chrono::milliseconds(remaining), []() {
						return g_autoSaveStopping;
					});
					if (g_autoSaveStopping) {
						break;
					}
					const auto now2 = GetTickCount64();
					const auto lastEdit2 = lastEditMs.load();
					if (dirty.load() && lastEdit2 != 0 && now2 >= lastEdit2 && (now2 - lastEdit2) < kDebounceMs) {
						continue;
					}
				}

				if (!dirty.load()) {
					continue;
				}

				lock.unlock();
				SaveImpl(true);
				logger::info("Config: settings auto-saved");
				lock.lock();
			}
		}
	}

	void StartAutoSaveWorker()
	{
		std::call_once(g_autoSaveOnce, []() {
			{
				std::lock_guard lock(g_autoSaveMutex);
				g_autoSaveStopping = false;
				g_autoSaveThread = new std::thread(AutoSaveLoop);
			}
			std::atexit(Shutdown);
		});
	}

	void Shutdown()
	{
		std::thread* worker = nullptr;
		{
			std::lock_guard lock(g_autoSaveMutex);
			g_autoSaveStopping = true;
			worker = g_autoSaveThread;
			g_autoSaveThread = nullptr;
		}
		g_autoSaveCv.notify_all();
		if (worker) {
			if (worker->joinable()) {
				worker->join();
			}
			delete worker;
		}
		if (dirty.load()) {
			SaveImpl(true);
			logger::info("Config: flushed pending settings on shutdown");
		}
	}

	void Save()
	{
		SaveImpl(true);
	}

	std::string KeyName(std::uint32_t a_code)
	{
		// Mouse buttons: 0x100 + N.
		if (a_code >= 0x100) {
			switch (a_code - 0x100) {
			case 0:
				return "Left Mouse";
			case 1:
				return "Right Mouse";
			case 2:
				return "Middle Mouse";
			default:
				return std::format("Mouse {}", a_code - 0x100 + 1);
			}
		}

		// DirectInput scan codes.
		static const std::pair<std::uint32_t, const char*> kNames[] = {
			{ 0x01, "Escape" }, { 0x02, "1" }, { 0x03, "2" }, { 0x04, "3" }, { 0x05, "4" }, { 0x06, "5" },
			{ 0x07, "6" }, { 0x08, "7" }, { 0x09, "8" }, { 0x0A, "9" }, { 0x0B, "0" }, { 0x0C, "-" },
			{ 0x0D, "=" }, { 0x0E, "Backspace" }, { 0x0F, "Tab" },
			{ 0x10, "Q" }, { 0x11, "W" }, { 0x12, "E" }, { 0x13, "R" }, { 0x14, "T" }, { 0x15, "Y" },
			{ 0x16, "U" }, { 0x17, "I" }, { 0x18, "O" }, { 0x19, "P" }, { 0x1A, "[" }, { 0x1B, "]" },
			{ 0x1C, "Enter" }, { 0x1D, "Left Ctrl" },
			{ 0x1E, "A" }, { 0x1F, "S" }, { 0x20, "D" }, { 0x21, "F" }, { 0x22, "G" }, { 0x23, "H" },
			{ 0x24, "J" }, { 0x25, "K" }, { 0x26, "L" }, { 0x27, ";" }, { 0x28, "'" }, { 0x29, "`" },
			{ 0x2A, "Left Shift" }, { 0x2B, "\\" },
			{ 0x2C, "Z" }, { 0x2D, "X" }, { 0x2E, "C" }, { 0x2F, "V" }, { 0x30, "B" }, { 0x31, "N" },
			{ 0x32, "M" }, { 0x33, "," }, { 0x34, "." }, { 0x35, "/" }, { 0x36, "Right Shift" },
			{ 0x37, "Numpad *" }, { 0x38, "Left Alt" }, { 0x39, "Space" }, { 0x3A, "Caps Lock" },
			{ 0x3B, "F1" }, { 0x3C, "F2" }, { 0x3D, "F3" }, { 0x3E, "F4" }, { 0x3F, "F5" }, { 0x40, "F6" },
			{ 0x41, "F7" }, { 0x42, "F8" }, { 0x43, "F9" }, { 0x44, "F10" },
			{ 0x45, "Num Lock" }, { 0x46, "Scroll Lock" },
			{ 0x47, "Numpad 7" }, { 0x48, "Numpad 8" }, { 0x49, "Numpad 9" }, { 0x4A, "Numpad -" },
			{ 0x4B, "Numpad 4" }, { 0x4C, "Numpad 5" }, { 0x4D, "Numpad 6" }, { 0x4E, "Numpad +" },
			{ 0x4F, "Numpad 1" }, { 0x50, "Numpad 2" }, { 0x51, "Numpad 3" }, { 0x52, "Numpad 0" },
			{ 0x53, "Numpad ." },
			{ 0x57, "F11" }, { 0x58, "F12" }, { 0x64, "F13" }, { 0x65, "F14" }, { 0x66, "F15" },
			{ 0x9C, "Numpad Enter" }, { 0x9D, "Right Ctrl" }, { 0xB3, "Numpad ," }, { 0xB5, "Numpad /" },
			{ 0xB7, "Print Screen" }, { 0xB8, "Right Alt" }, { 0xC5, "Pause" },
			{ 0xC7, "Home" }, { 0xC8, "Up Arrow" }, { 0xC9, "Page Up" }, { 0xCB, "Left Arrow" },
			{ 0xCD, "Right Arrow" }, { 0xCF, "End" }, { 0xD0, "Down Arrow" }, { 0xD1, "Page Down" },
			{ 0xD2, "Insert" }, { 0xD3, "Delete" }, { 0xDB, "Left Win" }, { 0xDC, "Right Win" },
			{ 0xDD, "Apps" },
		};
		for (const auto& [code, name] : kNames) {
			if (code == a_code) {
				return name;
			}
		}
		return std::format("Key 0x{:02X}", a_code);
	}

	std::string HotkeyName(const Hotkey& a_hotkey)
	{
		const auto hk = ReadHotkey(a_hotkey);
		if (hk.key1 == 0) {
			return "Unbound";
		}
		if (hk.key2 == 0) {
			return KeyName(hk.key1);
		}
		return KeyName(hk.key1) + " + " + KeyName(hk.key2);
	}

	int DirectInputToVk(std::uint32_t a_dik)
	{
		if (a_dik == 0 || a_dik >= 0x100)
			return 0;
		switch (a_dik) {
		case 0xC7: return VK_HOME;
		case 0xC8: return VK_UP;
		case 0xC9: return VK_PRIOR;
		case 0xCB: return VK_LEFT;
		case 0xCD: return VK_RIGHT;
		case 0xCF: return VK_END;
		case 0xD0: return VK_DOWN;
		case 0xD1: return VK_NEXT;
		case 0xD2: return VK_INSERT;
		case 0xD3: return VK_DELETE;
		case 0x9C: return VK_RETURN;
		case 0x9D: return VK_RCONTROL;
		case 0xB5: return VK_DIVIDE;
		case 0xB7: return VK_SNAPSHOT;
		case 0xB8: return VK_RMENU;
		case 0xC5: return VK_PAUSE;
		case 0xDB: return VK_LWIN;
		case 0xDC: return VK_RWIN;
		case 0xDD: return VK_APPS;
		default: break;
		}
		const UINT vk = MapVirtualKeyA(a_dik, MAPVK_VSC_TO_VK_EX);
		if (vk)
			return static_cast<int>(vk);
		return static_cast<int>(MapVirtualKeyA(a_dik, MAPVK_VSC_TO_VK));
	}

	std::uint32_t VkToDirectInput(int a_vk)
	{
		if (a_vk <= 0)
			return 0;
		switch (a_vk) {
		case VK_HOME: return 0xC7;
		case VK_UP: return 0xC8;
		case VK_PRIOR: return 0xC9;
		case VK_LEFT: return 0xCB;
		case VK_RIGHT: return 0xCD;
		case VK_END: return 0xCF;
		case VK_DOWN: return 0xD0;
		case VK_NEXT: return 0xD1;
		case VK_INSERT: return 0xD2;
		case VK_DELETE: return 0xD3;
		case VK_RCONTROL: return 0x9D;
		case VK_DIVIDE: return 0xB5;
		case VK_SNAPSHOT: return 0xB7;
		case VK_RMENU: return 0xB8;
		case VK_PAUSE: return 0xC5;
		case VK_LWIN: return 0xDB;
		case VK_RWIN: return 0xDC;
		case VK_APPS: return 0xDD;
		default: break;
		}
		return static_cast<std::uint32_t>(MapVirtualKeyA(static_cast<UINT>(a_vk), MAPVK_VK_TO_VSC));
	}

	bool HotkeyContainsVk(const Hotkey& a_hotkey, int a_vk)
	{
		if (a_vk <= 0)
			return false;
		const auto hk = ReadHotkey(a_hotkey);
		auto matchesKey = [&](std::uint32_t a_dik) -> bool {
			if (a_dik == 0 || a_dik >= 0x100)
				return false;
			const int vk = DirectInputToVk(a_dik);
			if (vk == a_vk)
				return true;
			// Match generic modifier VK against left/right DirectInput keys.
			if (a_vk == VK_SHIFT && (vk == VK_LSHIFT || vk == VK_RSHIFT))
				return true;
			if (a_vk == VK_CONTROL && (vk == VK_LCONTROL || vk == VK_RCONTROL))
				return true;
			if (a_vk == VK_MENU && (vk == VK_LMENU || vk == VK_RMENU))
				return true;
			return false;
		};
		return matchesKey(hk.key1) || matchesKey(hk.key2);
	}
}
