#include "Config.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <sstream>

namespace Config
{
	Settings& Get();

	namespace
	{
		constexpr const char* kIniPath = "Data/SKSE/Plugins/FSR4Standalone.ini";

		std::mutex g_versionMutex;
		std::string g_enbVersion = "FSR 3";  // guarded by g_versionMutex
		StartupValues startupValues;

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

		void Apply(Settings& s, const std::string& a_section, const std::string& a_key, const std::string& a_value)
		{
			const auto sec = Lower(a_section);
			const auto key = Lower(a_key);

			if (sec == "upscaling") {
				if (key == "enabled") {
					s.upscaling = ParseBool(a_value, s.upscaling);
				} else if (key == "versionwithenb") {
					std::lock_guard lock(g_versionMutex);
					g_enbVersion = a_value.empty() ? "Auto" : std::string(a_value);
				} else if (key == "rendersmallerwithenb") {
					s.renderSmallerWithEnb = ParseBool(a_value, s.renderSmallerWithEnb);
				} else if (key == "lowerresolutionwithenb") {
					s.lowerResolutionWithEnb = ParseBool(a_value, s.lowerResolutionWithEnb);
				} else if (key == "quality") {
					s.quality = std::min<std::uint32_t>(ParseUInt(a_value, s.quality), 4);
				} else if (key == "sharpness") {
					s.sharpness = std::clamp(ParseFloat(a_value, s.sharpness), 0.0f, 1.0f);
				} else if (key == "version") {
					const auto v = Trim(a_value);
					std::lock_guard lock(g_versionMutex);
					s.upscalerVersion = v.empty() ? "Auto" : v;
				} else if (key == "backend") {
					s.upscalerBackend = std::min<std::uint32_t>(ParseUInt(a_value, s.upscalerBackend), 2);
				} else if (key == "dlsspreset") {
					s.dlssPreset = std::min<std::uint32_t>(ParseUInt(a_value, s.dlssPreset), 4);
				}
			} else if (sec == "neuralrendering") {
				if (key == "enabled") {
					s.neuralRendering = ParseBool(a_value, s.neuralRendering);
				} else if (key == "intensity") {
					s.neuralRenderingIntensity = std::clamp(ParseFloat(a_value, s.neuralRenderingIntensity), 0.0f, 1.0f);
				}
			} else if (sec == "enb") {
				if (key == "backend") {
					s.enbUpscalerBackend = std::min<std::uint32_t>(ParseUInt(a_value, s.enbUpscalerBackend), 1);
				} else if (key == "rendersmaller") {
					s.renderSmallerWithEnb = ParseBool(a_value, s.renderSmallerWithEnb);
				} else if (key == "rendersize") {
					s.enbQuality = std::min<std::uint32_t>(ParseUInt(a_value, s.enbQuality), 4);
				} else if (key == "fsrversion") {
					std::lock_guard lock(g_versionMutex);
					g_enbVersion = a_value.empty() ? "Auto" : std::string(a_value);
				} else if (key == "sharpness") {
					s.enbSharpness = std::clamp(ParseFloat(a_value, s.enbSharpness), 0.0f, 1.0f);
				} else if (key == "sharpui") {
					s.enbSharpUI = ParseBool(a_value, s.enbSharpUI);
				} else if (key == "texturesharpening") {
					s.enbTextureSharpening = ParseBool(a_value, s.enbTextureSharpening);
				}
			} else if (sec == "framerate") {
				if (key == "cap") {
					s.fpsCap = std::min<std::uint32_t>(ParseUInt(a_value, s.fpsCap), 1000);
				} else if (key == "vsync") {
					s.vsyncOverride = std::min<std::uint32_t>(ParseUInt(a_value, s.vsyncOverride), 2);
				} else if (key == "forceoverridevsyncandcap") {
					s.forceUnlockFramerate = ParseBool(a_value, s.forceUnlockFramerate);
				}
			} else if (sec == "gpu") {
				if (key == "spoofnvidia") {
					s.spoofNvidia = ParseBool(a_value, s.spoofNvidia);
				}
			} else if (sec == "optiscaler") {
				if (key == "enabled") {
					s.optiScaler = ParseBool(a_value, s.optiScaler);
				}
			} else if (sec == "framegeneration") {
				if (key == "enabled") {
					s.frameGeneration = ParseBool(a_value, s.frameGeneration);
				} else if (key == "asynccompute") {
					s.frameGenerationAsync = ParseBool(a_value, s.frameGenerationAsync);
				} else if (key == "allowinmenus") {
					s.frameGenerationInMenus = ParseBool(a_value, s.frameGenerationInMenus);
				} else if (key == "allowinloadingscreens") {
					s.frameGenerationInLoading = ParseBool(a_value, s.frameGenerationInLoading);
				} else if (key == "replaceswapchain") {
					s.replaceSwapChain = ParseBool(a_value, s.replaceSwapChain);
				} else if (key == "framelimiter") {
					s.frameLimiter = ParseBool(a_value, s.frameLimiter);
				} else if (key == "allowbelow120hz") {
					s.frameGenerationLowRefresh = ParseBool(a_value, s.frameGenerationLowRefresh);
				} else if (key == "backend") {
					s.frameGenBackend = std::min<std::uint32_t>(ParseUInt(a_value, s.frameGenBackend), 2);
				} else if (key == "dlssgframes") {
					s.dlssgGenerated = std::clamp<std::uint32_t>(ParseUInt(a_value, s.dlssgGenerated), 1, 9);
				} else if (key == "lowlatency") {
					s.reflexMode = std::min<std::uint32_t>(ParseUInt(a_value, s.reflexMode), 2);
				}
			} else if (sec == "hotkeys") {
				if (key == "toggleframegeneration") {
					s.toggleFrameGeneration = ParseHotkey(a_value, s.toggleFrameGeneration);
				} else if (key == "toggleupscaling") {
					s.toggleUpscaling = ParseHotkey(a_value, s.toggleUpscaling);
				} else if (key == "toggleoverlay") {
					s.toggleOverlay = ParseHotkey(a_value, s.toggleOverlay);
				}
			} else if (sec == "overlay") {
				if (key == "enabled") {
					s.showOverlay = ParseBool(a_value, s.showOverlay);
				} else if (key == "corner") {
					s.overlayCorner = std::min<std::uint32_t>(ParseUInt(a_value, s.overlayCorner), 3);
				} else if (key == "diagnosticslog") {
					s.diagnosticsLog = ParseBool(a_value, s.diagnosticsLog);
				} else if (key == "size") {
					s.overlaySize = std::min<std::uint32_t>(ParseUInt(a_value, s.overlaySize), 2);
				} else if (key == "showversion") {
					s.overlayVersion = ParseBool(a_value, s.overlayVersion);
				} else if (key == "showrealfps") {
					s.overlayRealFps = ParseBool(a_value, s.overlayRealFps);
				} else if (key == "showshownfps") {
					s.overlayShownFps = ParseBool(a_value, s.overlayShownFps);
				} else if (key == "showframetime") {
					s.overlayFrameTime = ParseBool(a_value, s.overlayFrameTime);
				} else if (key == "showlows") {
					s.overlayLows = ParseBool(a_value, s.overlayLows);
				} else if (key == "showgraph") {
					s.overlayGraph = ParseBool(a_value, s.overlayGraph);
				} else if (key == "showupscaler") {
					s.overlayUpscaler = ParseBool(a_value, s.overlayUpscaler);
				} else if (key == "showframegen") {
					s.overlayFrameGen = ParseBool(a_value, s.overlayFrameGen);
				} else if (key == "showlatency") {
					s.overlayLatency = ParseBool(a_value, s.overlayLatency);
				} else if (key == "showgpu") {
					s.overlayGpu = ParseBool(a_value, s.overlayGpu);
				} else if (key == "showvram") {
					s.overlayVram = ParseBool(a_value, s.overlayVram);
				} else if (key == "showcpu") {
					s.overlayCpu = ParseBool(a_value, s.overlayCpu);
				} else if (key == "showram") {
					s.overlayRam = ParseBool(a_value, s.overlayRam);
				} else if (key == "showgputime") {
					s.overlayGpuTime = ParseBool(a_value, s.overlayGpuTime);
				}
			}
		}

		std::optional<std::filesystem::path> BackupIniPath()
		{
			auto dir = SKSE::log::log_directory();
			if (!dir)
				return std::nullopt;
			return *dir / "FSR4Standalone_settings.ini";
		}

		bool ReadFileBytes(const std::filesystem::path& a_path, std::string& a_out)
		{
			std::ifstream in(a_path, std::ios::binary);
			if (!in.is_open())
				return false;
			a_out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
			return !in.bad();
		}

		bool ValidateIniBytes(const std::string& a_bytes, std::string& a_reason, bool* a_freshInstall = nullptr)
		{
			if (a_freshInstall)
				*a_freshInstall = false;

			if (a_bytes.empty()) {
				a_reason = "file is empty";
				return false;
			}
			if (a_bytes.find('\0') != std::string::npos) {
				a_reason = "file contains binary/NUL data";
				return false;
			}

			std::string_view view(a_bytes);
			if (view.size() >= 3 &&
				static_cast<unsigned char>(view[0]) == 0xEF &&
				static_cast<unsigned char>(view[1]) == 0xBB &&
				static_cast<unsigned char>(view[2]) == 0xBF) {
				view.remove_prefix(3);
			}

			bool hasUpscalingEnabled = false;
			bool hasFrameGenEnabled = false;
			bool hasOverlayEnabled = false;
			bool hasHotkeysToggleOverlay = false;

			std::istringstream in{ std::string(view) };
			std::string section;
			std::string line;
			std::size_t lineNo = 0;
			while (std::getline(in, line)) {
				++lineNo;
				if (const auto semi = line.find(';'); semi != std::string::npos) {
					line.erase(semi);
				}
				line = Trim(line);
				if (line.empty() || line[0] == '#') {
					continue;
				}
				if (line.front() == '[') {
					if (line.back() != ']') {
						a_reason = std::format("malformed or truncated section header on line {}", lineNo);
						return false;
					}
					const auto secName = Trim(line.substr(1, line.size() - 2));
					if (secName.empty()) {
						a_reason = std::format("empty section header on line {}", lineNo);
						return false;
					}
					section = Lower(secName);
					continue;
				}
				const auto eq = line.find('=');
				if (eq == std::string::npos) {
					a_reason = std::format("malformed or truncated line {} (missing '=')", lineNo);
					return false;
				}
				if (section.empty()) {
					a_reason = std::format("key outside any section on line {}", lineNo);
					return false;
				}
				const auto key = Lower(Trim(line.substr(0, eq)));
				const auto val = Trim(line.substr(eq + 1));
				if (key.empty()) {
					a_reason = std::format("empty key name on line {}", lineNo);
					return false;
				}

				if (section == "internal" && key == "freshinstall") {
					if (a_freshInstall)
						*a_freshInstall = ParseBool(val, false);
					continue;
				}

				if (section == "upscaling" && key == "enabled" && !val.empty()) {
					hasUpscalingEnabled = true;
				} else if (section == "framegeneration" && key == "enabled" && !val.empty()) {
					hasFrameGenEnabled = true;
				} else if (section == "overlay" && key == "enabled" && !val.empty()) {
					hasOverlayEnabled = true;
				} else if (section == "hotkeys" && key == "toggleoverlay" && !val.empty() && val.back() != ',') {
					hasHotkeysToggleOverlay = true;
				}
			}

			if (!hasUpscalingEnabled || !hasFrameGenEnabled || !hasOverlayEnabled || !hasHotkeysToggleOverlay) {
				std::string missing;
				const auto addMissing = [&](const char* a_name) {
					if (!missing.empty())
						missing += ", ";
					missing += a_name;
				};
				if (!hasUpscalingEnabled)
					addMissing("[Upscaling] Enabled");
				if (!hasFrameGenEnabled)
					addMissing("[FrameGeneration] Enabled");
				if (!hasOverlayEnabled)
					addMissing("[Overlay] Enabled");
				if (!hasHotkeysToggleOverlay)
					addMissing("[Hotkeys] ToggleOverlay");
				a_reason = std::format("truncated or missing expected sections/keys ({})", missing);
				return false;
			}

			a_reason.clear();
			return true;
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

			std::string invalidReason;
			bool hasFreshInstall = false;
			if (!ValidateIniBytes(iniBytes, invalidReason, &hasFreshInstall)) {
				logger::warn("Config: skipping settings backup refresh ({} is invalid: {}); keeping existing backup untouched", kIniPath, invalidReason);
				return;
			}
			if (hasFreshInstall) {
				logger::warn("Config: skipping settings backup refresh ({} contains FreshInstall marker); keeping existing backup untouched", kIniPath);
				return;
			}

			std::error_code ec;
			std::string backupBytes;
			if (std::filesystem::exists(*backup, ec) && ReadFileBytes(*backup, backupBytes) && backupBytes == iniBytes)
				return;

			std::filesystem::create_directories(backup->parent_path(), ec);
			std::ofstream bout(*backup, std::ios::trunc | std::ios::binary);
			if (bout.is_open()) {
				bout.write(iniBytes.data(), static_cast<std::streamsize>(iniBytes.size()));
				bout.flush();
				if (!bout.good())
					logger::warn("Config: failed to refresh settings backup {}", backup->string());
				else
					logger::info("Config: refreshed settings backup {}", backup->string());
			} else {
				logger::warn("Config: could not open settings backup {}", backup->string());
			}
		}

		void SaveImpl(bool a_writeBackup);

		bool LoadFile(const std::filesystem::path& a_path, Settings& a_s, bool* a_freshInstall = nullptr)
		{
			std::ifstream in(a_path);
			if (!in.is_open())
				return false;

			std::string section, line;
			bool firstLine = true;
			while (std::getline(in, line)) {
				if (firstLine) {
					firstLine = false;
					if (line.size() >= 3 &&
						static_cast<unsigned char>(line[0]) == 0xEF &&
						static_cast<unsigned char>(line[1]) == 0xBB &&
						static_cast<unsigned char>(line[2]) == 0xBF) {
						line.erase(0, 3);
					}
				}
				// Strip comments (';' anywhere, '#' at line start) and whitespace.
				if (const auto semi = line.find(';'); semi != std::string::npos) {
					line.erase(semi);
				}
				line = Trim(line);
				if (line.empty() || line[0] == '#') {
					continue;
				}
				if (line.front() == '[' && line.back() == ']') {
					section = Trim(line.substr(1, line.size() - 2));
					continue;
				}
				const auto eq = line.find('=');
				if (eq == std::string::npos) {
					continue;
				}
				const auto key = Trim(line.substr(0, eq));
				const auto val = Trim(line.substr(eq + 1));
				if (a_freshInstall && Lower(section) == "internal" && Lower(key) == "freshinstall") {
					*a_freshInstall = ParseBool(val, false);
					continue;
				}
				Apply(a_s, section, key, val);
			}
			return true;
		}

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

			std::string invalidReason;
			if (!ValidateIniBytes(backupBytes, invalidReason)) {
				logger::warn("Config: settings backup {} is invalid ({}); cannot restore", backup->string(), invalidReason);
				return false;
			}

			if (!LoadFile(*backup, a_s, nullptr)) {
				logger::warn("Config: failed to load settings backup {}", backup->string());
				return false;
			}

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

		std::string invalidReason;
		if (!ValidateIniBytes(iniBytes, invalidReason)) {
			logger::warn("Config: {} is invalid ({}); attempting restore from backup", kIniPath, invalidReason);
			if (TryRestoreFromBackup(s, "invalid INI")) {
				CaptureStartup();
				return;
			}
			logger::warn("Config: no valid backup available to restore {}; writing defaults", kIniPath);
			SaveImpl(false);
			CaptureStartup();
			return;
		}

		bool freshInstall = false;
		if (!LoadFile(kIniPath, s, &freshInstall)) {
			if (TryRestoreFromBackup(s, "unreadable INI")) {
				CaptureStartup();
				return;
			}
			logger::info("Config: {} could not be opened and no valid backup exists, writing defaults", kIniPath);
			SaveImpl(false);
			CaptureStartup();
			return;
		}

		if (freshInstall) {
			bool backupPresent = false;
			if (TryRestoreFromBackup(s, "mod update", &backupPresent)) {
				logger::info("Config: loaded {}", kIniPath);
				CaptureStartup();
				return;
			}
			if (!backupPresent) {
				logger::info("Config: fresh install with no backup; saving loaded settings to remove FreshInstall marker and creating initial backup");
				SaveImpl(false);
				if (!saveFailed.load()) {
					RefreshBackupFromCurrentIni();
				}
			} else {
				logger::warn("Config: fresh install with invalid existing backup; keeping loaded settings and leaving existing backup untouched");
				SaveImpl(false);
			}
		} else {
			RefreshBackupFromCurrentIni();
		}

		logger::info("Config: loaded {}", kIniPath);
		CaptureStartup();
	}

	const StartupValues& Startup() { return startupValues; }

	void MarkDirty()
	{
		dirty = true;
		lastEditMs = GetTickCount64();
	}

	namespace
	{
		void SaveImpl(bool a_writeBackup)
		{
			static std::mutex saveMutex;
			std::scoped_lock lock(saveMutex);
			// Clear dirty before reading settings so an edit during Save() isn't lost, and a
			// locked/read-only file never triggers an infinite 250 ms retry loop.
			dirty.exchange(false);
			auto& s = Get();

		// Re-clamp in case the menu wrote something out of range.
		const auto quality = std::min<std::uint32_t>(s.quality, 4);
		const auto sharp = std::clamp(static_cast<float>(s.sharpness), 0.0f, 1.0f);

		char sharpBuf[32];
		std::snprintf(sharpBuf, sizeof(sharpBuf), "%.2f", sharp);

		const auto b = [](bool v) { return v ? "true" : "false"; };

		std::ostringstream o;
		o << "; FSR4Standalone settings. Edited by the in-game menu (SKSE Menu Framework) or by hand.\n\n"
		  << "[Upscaling]\n"
		  << "; Replace the game's TAA with upscaling (see Backend). false = leave TAA alone (frame generation only).\n"
		  << "Enabled=" << b(s.upscaling) << "\n"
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
		  << "Sharpness=" << NumStr(s.enbSharpness) << "\n"
		  << "; Render smaller for more FPS: the game and ENB render at RenderSize, FSR brings it back to full size.\n"
		  << "; false = FSR as native anti-aliasing. Restart.\n"
		  << "RenderSmaller=" << b(s.renderSmallerWithEnb) << "\n"
		  << "; Render size when rendering smaller: 1 = 67%, 2 = 59%, 3 = 50%, 4 = 33%. Restart.\n"
		  << "RenderSize=" << s.enbQuality.load() << "\n"
		  << "; Native-resolution UI: HUD and menus are drawn at full resolution in their own layer and laid over\n"
		  << "; the upscaled frame. false = the UI is upscaled with the frame. Live.\n"
		  << "SharpUI=" << b(s.enbSharpUI) << "\n"
		  << "; Texture sharpening: negative texture LOD bias (full-res bias when rendering smaller, -0.5 for Native AA). Restart.\n"
		  << "TextureSharpening=" << b(s.enbTextureSharpening) << "\n\n"
		  << "[NeuralRendering]\n"
		  << "; NVIDIA DLSS 5 Neural Rendering on the upscaled frame. Needs nvngx_dlssnr.dll in SKSE\\Plugins\\FSR4Standalone\\\n"
		  << "; and an RTX GPU (or a DLSS-on-AMD layer such as DLSS-NR-on-AMD).\n"
		  << "Enabled=" << b(s.neuralRendering) << "\n"
		  << "; Blend of the Neural Rendering result, 0.0 to 1.0.\n"
		  << "Intensity=" << NumStr(s.neuralRenderingIntensity) << "\n\n"
		  << "[FrameGeneration]\n"
		  << "; Generate extra frames (needs the D3D12 swap chain, i.e. borderless/windowed).\n"
		  << "Enabled=" << b(s.frameGeneration) << "\n"
		  << "; Run FSR frame generation on an async compute queue alongside rendering. Usually smoother;\n"
		  << "; turn off if you see stutter, flicker or crashes. Live.\n"
		  << "AsyncCompute=" << b(s.frameGenerationAsync) << "\n"
		  << "; Keep generating frames while a game menu is open (menus that stop the 3D scene are\n"
		  << "; interpolated without motion vectors). Live.\n"
		  << "AllowInMenus=" << b(s.frameGenerationInMenus) << "\n"
		  << "; Keep generating frames during loading screens (interpolated without motion vectors if needed). Live.\n"
		  << "AllowInLoadingScreens=" << b(s.frameGenerationInLoading) << "\n"
		  << "; Replace the game's swap chain (needed for frame generation; works under ENB/ReShade).\n"
		  << "; false = leave the swap chain to ENB/ReShade: no frame generation, upscaling still works. Restart.\n"
		  << "ReplaceSwapChain=" << b(s.replaceSwapChain) << "\n"
		  << "; Pace frames to the refresh rate when VSync is off (for VRR displays).\n"
		  << "FrameLimiter=" << b(s.frameLimiter) << "\n"
		  << "; Allow frame generation on displays below 120 Hz. Live.\n"
		  << "AllowBelow120Hz=" << b(s.frameGenerationLowRefresh) << "\n"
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
		  << "ForceOverrideVsyncAndCap=" << b(s.forceUnlockFramerate) << "\n\n"
		  << "[GPU]\n"
		  << "; Report the GPU as an NVIDIA RTX 4090 to NVIDIA components only (Streamline, NGX), for use with a\n"
		  << "; DLSS-on-AMD layer such as DLSS-NR-on-AMD / OptiScaler. Restart required.\n"
		  << "SpoofNvidia=" << b(s.spoofNvidia) << "\n\n"
		  << "[OptiScaler]\n"
		  << "; Load Data\\OptiScaler\\OptiScaler.asi (fallback OptiScaler.dll) and hand off a plain D3D12 swap chain\n"
		  << "; so OptiScaler can own both upscaling and frame generation (press Insert in-game). Restart required.\n"
		  << "Enabled=" << b(s.optiScaler) << "\n\n"
		  << "[Overlay]\n"
		  << "; Performance overlay. Every Show* line is a separate item. All live.\n"
		  << "Enabled=" << b(s.showOverlay) << "\n"
		  << "; 0 = top-left, 1 = top-right, 2 = bottom-left, 3 = bottom-right.\n"
		  << "Corner=" << s.overlayCorner.load() << "\n"
		  << "; 0 = small, 1 = normal, 2 = large.\n"
		  << "Size=" << s.overlaySize.load() << "\n"
		  << "ShowVersion=" << b(s.overlayVersion) << "\n"
		  << "ShowRealFPS=" << b(s.overlayRealFps) << "\n"
		  << "ShowShownFPS=" << b(s.overlayShownFps) << "\n"
		  << "ShowFrameTime=" << b(s.overlayFrameTime) << "\n"
		  << "ShowLows=" << b(s.overlayLows) << "\n"
		  << "ShowGraph=" << b(s.overlayGraph) << "\n"
		  << "ShowUpscaler=" << b(s.overlayUpscaler) << "\n"
		  << "ShowFrameGen=" << b(s.overlayFrameGen) << "\n"
		  << "ShowLatency=" << b(s.overlayLatency) << "\n"
		  << "ShowGPU=" << b(s.overlayGpu) << "\n"
		  << "ShowVRAM=" << b(s.overlayVram) << "\n"
		  << "ShowCPU=" << b(s.overlayCpu) << "\n"
		  << "ShowRAM=" << b(s.overlayRam) << "\n"
		  << "ShowGPUTime=" << b(s.overlayGpuTime) << "\n"
		  << "; Write one line of frame statistics per second to FSR4Standalone.log.\n"
		  << "DiagnosticsLog=" << b(s.diagnosticsLog) << "\n\n"
		  << "[Hotkeys]\n"
		  << "; Two numbers per binding: key1,key2 (key2 = 0 for a single key, 0,0 = unbound).\n"
		  << "; Keyboard = DirectInput scan code (0x2A = Left Shift, 0x43 = F9). Mouse = 0x100 + button (0x100 = Left).\n"
		  << "; Both keys must be held; order does not matter.\n"
		  << "ToggleFrameGeneration=" << HotkeyToString(s.toggleFrameGeneration) << "\n"
		  << "ToggleUpscaling=" << HotkeyToString(s.toggleUpscaling) << "\n"
		  << "ToggleOverlay=" << HotkeyToString(s.toggleOverlay) << "\n";

		if (s.lowerResolutionWithEnb.load())
			o << "\n; Legacy option (preserved because enabled).\n[Upscaling]\nLowerResolutionWithENB=true\n";

		const std::string content = o.str();

		std::error_code ec;
		const std::filesystem::path iniPath(kIniPath);
		std::filesystem::create_directories(iniPath.parent_path(), ec);
		// Write directly in-place so Mod Organizer 2's USVFS updates the existing INI inside its mod folder
		// instead of spilling a new .tmp / INI into Overwrite.
		std::ofstream out(iniPath, std::ios::trunc | std::ios::binary);
		if (!out.is_open()) {
			saveFailed = true;
			logger::warn("Config: could not write {}", kIniPath);
			return;
		}
		out << content;
		out.flush();
		if (!out.good()) {
			saveFailed = true;
			logger::warn("Config: write failed for {}", kIniPath);
			return;
		}
		saveFailed = false;

		if (a_writeBackup) {
			if (const auto backup = BackupIniPath(); backup) {
				std::error_code bec;
				std::filesystem::create_directories(backup->parent_path(), bec);
				std::ofstream bout(*backup, std::ios::trunc | std::ios::binary);
				if (bout.is_open()) {
					bout << content;
					bout.flush();
					if (!bout.good())
						logger::warn("Config: failed to write settings backup {}", backup->string());
				} else {
					logger::warn("Config: could not open settings backup {}", backup->string());
				}
			}
		}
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
		if (a_hotkey.key1 == 0) {
			return "Unbound";
		}
		if (a_hotkey.key2 == 0) {
			return KeyName(a_hotkey.key1);
		}
		return KeyName(a_hotkey.key1) + " + " + KeyName(a_hotkey.key2);
	}
}
