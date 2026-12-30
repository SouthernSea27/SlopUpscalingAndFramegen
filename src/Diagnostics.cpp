#include "Diagnostics.h"

#include <optional>

#include "Config.h"
#include "EnbBridge.h"
#include "Game.h"
#include "Interop.h"
#include "OptiScalerBridge.h"
#include "Overlay.h"

#include <deque>
#include <fstream>
#include <psapi.h>
#include <spdlog/sinks/base_sink.h>

namespace Diagnostics
{
	// =========================================================================================
	// Log ring
	// =========================================================================================
	namespace
	{
		constexpr std::size_t kLogLines = 600;
		std::mutex logMutex;
		std::deque<std::string> logLines;

		class RingSink final : public spdlog::sinks::base_sink<std::mutex>
		{
		protected:
			void sink_it_(const spdlog::details::log_msg& a_msg) override
			{
				spdlog::memory_buf_t formatted;
				formatter_->format(a_msg, formatted);
				std::string line(formatted.data(), formatted.size());
				while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
					line.pop_back();
				std::scoped_lock lock(logMutex);
				logLines.push_back(std::move(line));
				if (logLines.size() > kLogLines)
					logLines.pop_front();
			}
			void flush_() override {}
		};
	}

	std::shared_ptr<spdlog::sinks::sink> MakeRingSink()
	{
		return std::make_shared<RingSink>();
	}

	std::vector<std::string> RecentLog(std::size_t a_maxLines)
	{
		std::scoped_lock lock(logMutex);
		const std::size_t start = logLines.size() > a_maxLines ? logLines.size() - a_maxLines : 0;
		return { logLines.begin() + static_cast<std::ptrdiff_t>(start), logLines.end() };
	}

	// =========================================================================================
	// Frame statistics
	// =========================================================================================
	namespace
	{
		std::mutex statsMutex;
		FrameStats current;
		std::deque<FrameStats> history;  // one entry per second, last 180 s
		std::deque<float> frameTimes;    // last kGraphFrames real frame times (ms), for the graph
		constexpr std::size_t kGraphFrames = 200;

		LARGE_INTEGER qpf{};
		std::int64_t windowStart = 0, lastFrame = 0;
		std::uint32_t windowFrames = 0, windowGenerated = 0;
		std::uint64_t windowPresentStart = 0;
		std::vector<double> windowTimes;
		double worstMs = 0.0;
		bool anyGenerating = false;

		std::int64_t Now()
		{
			LARGE_INTEGER t;
			QueryPerformanceCounter(&t);
			return t.QuadPart;
		}

		void QueryVram(FrameStats& a_stats)
		{
			static winrt::com_ptr<IDXGIAdapter3> adapter;
			static bool tried = false;
			if (!tried) {
				tried = true;
				winrt::com_ptr<IDXGIDevice> dxgi;
				winrt::com_ptr<IDXGIAdapter> base;
				if (auto* dev = Interop::Device11(); dev && SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(dxgi.put()))) && SUCCEEDED(dxgi->GetAdapter(base.put())))
					base->QueryInterface(IID_PPV_ARGS(adapter.put()));
			}
			DXGI_QUERY_VIDEO_MEMORY_INFO info{};
			if (adapter && SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) {
				a_stats.vramUsedGB = static_cast<double>(info.CurrentUsage) / (1024.0 * 1024.0 * 1024.0);
				a_stats.vramBudgetGB = static_cast<double>(info.Budget) / (1024.0 * 1024.0 * 1024.0);
			}
		}
	}

	namespace
	{
		std::uint64_t FileTimeValue(const FILETIME& a_ft) { return (static_cast<std::uint64_t>(a_ft.dwHighDateTime) << 32) | a_ft.dwLowDateTime; }

		// CPU: deltas since the previous call (once per second). RAM: current values.
		void QueryCpuRam(FrameStats& a_stats)
		{
			static std::uint64_t lastIdle = 0, lastKernel = 0, lastUser = 0, lastProc = 0;
			static const std::uint32_t cores = [] {
				SYSTEM_INFO si{};
				GetSystemInfo(&si);
				return std::max<std::uint32_t>(1, si.dwNumberOfProcessors);
			}();

			FILETIME idle{}, kernel{}, user{};
			FILETIME created{}, exited{}, pKernel{}, pUser{};
			if (GetSystemTimes(&idle, &kernel, &user) && GetProcessTimes(GetCurrentProcess(), &created, &exited, &pKernel, &pUser)) {
				const auto i = FileTimeValue(idle), k = FileTimeValue(kernel), u = FileTimeValue(user);
				const auto proc = FileTimeValue(pKernel) + FileTimeValue(pUser);
				if (lastKernel) {
					const auto total = (k - lastKernel) + (u - lastUser);  // system kernel time includes idle
					const auto busy = total - (i - lastIdle);
					if (total > 0) {
						a_stats.cpuSystem = 100.0 * static_cast<double>(busy) / static_cast<double>(total);
						// Process time is summed over its threads; 'total' is summed over all cores.
						a_stats.cpuGame = std::min(100.0, 100.0 * static_cast<double>(proc - lastProc) / static_cast<double>(total));
					}
				}
				lastIdle = i;
				lastKernel = k;
				lastUser = u;
				lastProc = proc;
			}
			(void)cores;

			constexpr double kGB = 1024.0 * 1024.0 * 1024.0;
			PROCESS_MEMORY_COUNTERS_EX pmc{};
			pmc.cb = sizeof(pmc);
			if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
				a_stats.ramGameGB = static_cast<double>(pmc.PrivateUsage) / kGB;
			MEMORYSTATUSEX ms{};
			ms.dwLength = sizeof(ms);
			if (GlobalMemoryStatusEx(&ms)) {
				a_stats.ramTotalGB = static_cast<double>(ms.ullTotalPhys) / kGB;
				a_stats.ramUsedGB = static_cast<double>(ms.ullTotalPhys - ms.ullAvailPhys) / kGB;
			}
		}
	}

	void OnRealFrame(bool a_generating, std::uint32_t a_generatedPerReal, std::uint64_t a_presentCount)
	{
		if (!qpf.QuadPart)
			QueryPerformanceFrequency(&qpf);
		const auto now = Now();
		if (windowStart == 0) {
			windowStart = lastFrame = now;
			windowPresentStart = a_presentCount;
			return;
		}

		const double frameMs = static_cast<double>(now - lastFrame) * 1000.0 / static_cast<double>(qpf.QuadPart);
		lastFrame = now;
		worstMs = std::max(worstMs, frameMs);
		windowTimes.push_back(frameMs);
		++windowFrames;
		if (a_generating) {
			windowGenerated += a_generatedPerReal;
			anyGenerating = true;
		}
		{
			std::scoped_lock lock(statsMutex);
			frameTimes.push_back(static_cast<float>(frameMs));
			if (frameTimes.size() > kGraphFrames)
				frameTimes.pop_front();
		}

		const double seconds = static_cast<double>(now - windowStart) / static_cast<double>(qpf.QuadPart);
		if (seconds < 1.0)
			return;

		FrameStats s;
		s.realFps = windowFrames / seconds;
		s.frameTimeMs = windowFrames ? seconds * 1000.0 / windowFrames : 0.0;
		s.worstFrameMs = worstMs;
		s.generating = anyGenerating;
		s.generatedPerReal = anyGenerating ? std::max<std::uint32_t>(1, a_generatedPerReal) : 0;
		// 1% low: the frame time 99% of frames beat, as fps.
		if (!windowTimes.empty()) {
			auto sorted = windowTimes;
			const std::size_t idx = std::min(sorted.size() - 1, static_cast<std::size_t>(static_cast<double>(sorted.size()) * 0.99));
			std::nth_element(sorted.begin(), sorted.begin() + static_cast<std::ptrdiff_t>(idx), sorted.end());
			s.lowFps = sorted[idx] > 0.0 ? 1000.0 / sorted[idx] : 0.0;
		}
		// The swap chain counter includes generated presents when the frame generator forwards them
		// through it; only trust it if it actually exceeds the real frame count.
		const std::uint64_t presents = a_presentCount >= windowPresentStart ? a_presentCount - windowPresentStart : 0;
		if (a_presentCount && presents > windowFrames + windowFrames / 5) {
			s.shownFps = presents / seconds;
			s.shownMeasured = true;
		} else {
			s.shownFps = (windowFrames + windowGenerated) / seconds;
			s.shownMeasured = !anyGenerating;  // without FG, shown == real exactly
		}
		QueryVram(s);
		QueryCpuRam(s);

		{
			std::scoped_lock lock(statsMutex);
			current = s;
			history.push_back(s);
			if (history.size() > 180)
				history.pop_front();
		}

		if (Config::Get().diagnosticsLog.load()) {
			logger::info("[Stats] real {:.1f} fps ({:.2f} ms avg, {:.2f} ms worst, 1% low {:.1f}), shown {:.1f} fps{}, FG {}",
				s.realFps, s.frameTimeMs, s.worstFrameMs, s.lowFps, s.shownFps, s.shownMeasured ? "" : " (est.)", s.generating ? "generating" : "off");
		}

		windowStart = now;
		windowFrames = windowGenerated = 0;
		windowPresentStart = a_presentCount;
		windowTimes.clear();
		worstMs = 0.0;
		anyGenerating = false;
	}

	FrameStats Current()
	{
		std::scoped_lock lock(statsMutex);
		return current;
	}

	std::vector<float> FrameTimes()
	{
		std::scoped_lock lock(statsMutex);
		return { frameTimes.begin(), frameTimes.end() };
	}

	namespace
	{
		// Minimal INI reader: last uncommented "key = value" (case-insensitive), any section.
		std::optional<std::string> IniValue(const std::filesystem::path& a_file, std::string_view a_key)
		{
			std::ifstream in(a_file);
			if (!in)
				return std::nullopt;
			std::optional<std::string> found;
			std::string line;
			while (std::getline(in, line)) {
				const auto start = line.find_first_not_of(" \t");
				if (start == std::string::npos || line[start] == ';' || line[start] == '#')
					continue;
				const auto eq = line.find('=');
				if (eq == std::string::npos)
					continue;
				auto key = line.substr(start, eq - start);
				while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
					key.pop_back();
				if (key.size() != a_key.size() || !std::equal(key.begin(), key.end(), a_key.begin(), [](char a, char b) { return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b)); }))
					continue;
				auto value = line.substr(eq + 1);
				if (const auto c = value.find_first_of(";#"); c != std::string::npos)
					value.resize(c);
				const auto b = value.find_first_not_of(" \t\r");
				const auto e = value.find_last_not_of(" \t\r");
				found = b == std::string::npos ? std::string() : value.substr(b, e - b + 1);
			}
			return found;
		}

		bool IniTrue(const std::optional<std::string>& a_value)
		{
			if (!a_value)
				return false;
			std::string v = *a_value;
			std::ranges::transform(v, v.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
			return v == "true" || v == "1" || v == "yes" || v == "on";
		}

		double IniNumber(const std::optional<std::string>& a_value)
		{
			if (!a_value)
				return 0.0;
			try {
				return std::stod(*a_value);
			} catch (...) {
				return 0.0;
			}
		}
	}

	void LogScaleEnvironment()
	{
		const auto root = std::filesystem::current_path();
		const auto local = root / "enblocal.ini";
		std::string enb;
		for (const char* key : { "ForceDisplaySize", "DisplayWidth", "DisplayHeight", "ForceBorderless", "ForceBorderlessFullscreen", "EnableTemporalAA", "EnableEdgeAA", "EnableUpscaling", "ResolutionScale" })
			if (const auto v = IniValue(local, key))
				enb += std::format(" {}={}", key, *v);
		logger::info("[Scale] enblocal.ini:{}", enb.empty() ? " (no size-related keys)" : enb);
		if (GetModuleHandleW(L"SSEDisplayTweaks.dll")) {
			const auto ini = root / "Data" / "SKSE" / "Plugins" / "SSEDisplayTweaks.ini";
			std::string dt;
			for (const char* key : { "Resolution", "Fullscreen", "Borderless", "BorderlessUpscale", "ResolutionScale", "UpscaleSharpness" })
				if (const auto v = IniValue(ini, key))
					dt += std::format(" {}={}", key, *v);
			logger::info("[Scale] SSEDisplayTweaks.ini:{}", dt.empty() ? " (no size-related keys)" : dt);
		}
	}

	std::vector<std::string> EnbSettingWarnings()
	{
		std::vector<std::string> out;
		const auto root = std::filesystem::current_path();
		const auto local = root / "enblocal.ini";
		const auto series = root / "enbseries.ini";
		if (IniTrue(IniValue(local, "EnableEdgeAA")))
			out.emplace_back("ENB Edge AA is on (enblocal.ini [ANTIALIASING]) - turn it off, FSR does the anti-aliasing.");
		if (IniTrue(IniValue(local, "EnableTemporalAA")))
			out.emplace_back("ENB Temporal AA is on (enblocal.ini [ANTIALIASING]) - turn it off, it fights FSR.");
		if (IniTrue(IniValue(series, "EnableDepthOfField")))
			out.emplace_back("ENB Depth of Field is on (enbseries.ini [EFFECT]) - in Render-Smaller mode it runs before FSR and can smear; turn it off or use Native AA.");
		return out;
	}

	std::vector<Limiter> OtherLimiters()
	{
		std::vector<Limiter> out;
		const auto root = std::filesystem::current_path();
		double refresh = 60.0;
		std::int32_t gameSync = -1;
		bool fgRunning = false;
		{
			auto& st = Config::GetStatus();
			std::scoped_lock lock(st.mutex);
			refresh = st.refreshRate > 1.0 ? st.refreshRate : 60.0;
			gameSync = st.gameSyncInterval;
			fgRunning = st.frameGenerationRunning;
		}
		const bool forceUnlocked = Config::Get().forceUnlockFramerate.load();

		// Game VSync (SkyrimPrefs.ini iPresentInterval), as the game actually requests it.
		{
			Limiter l{ "Game VSync (iPresentInterval)" };
			const auto mode = Config::Get().vsyncOverride.load();
			if (forceUnlocked) {
				l.how = "overridden by Force override VSync & FPS cap";
			} else if (mode == 1) {
				l.how = "forced off by Slop Upscaling";
			} else if (mode == 2) {
				l.active = true;
				l.fps = refresh;
				l.how = "forced on by Slop Upscaling";
			} else if (mode == 0 && fgRunning && gameSync > 0) {
				l.how = "auto-off while frame generation is active";
			} else if (gameSync > 0) {
				l.active = true;
				l.fps = refresh / gameSync;
				l.how = "SkyrimPrefs.ini iPresentInterval, or set VSync to 'Force off' here";
			} else {
				l.how = gameSync == 0 ? "off" : "not known yet";
			}
			out.push_back(std::move(l));
		}

		if (GetModuleHandleW(L"SSEDisplayTweaks.dll")) {
			Limiter l{ "SSE Display Tweaks" };
			const auto ini = root / "Data" / "SKSE" / "Plugins" / "SSEDisplayTweaks.ini";
			const auto limit = IniNumber(IniValue(ini, "FramerateLimit"));
			const auto enable = IniValue(ini, "EnableFramerateLimit");
			const auto uiLim = IniNumber(IniValue(ini, "UIFramerateLimit"));
			const auto loadLim = IniNumber(IniValue(ini, "LoadingScreenFramerateLimit"));
			l.active = limit > 0.0 && (!enable || IniTrue(enable));
			l.fps = l.active ? limit : 0.0;
			l.how = "SSEDisplayTweaks.ini: FramerateLimit";
			if (uiLim > 0.0 || loadLim > 0.0) {
				l.how += std::format(" (UI: {:.0f}, loading: {:.0f})", uiLim, loadLim);
				if (!l.active) {
					l.active = true;
					l.fps = 0.0;
				}
			}
			if (IniTrue(IniValue(ini, "EnableVSync")))
				l.how += " (its EnableVSync=true also limits to the refresh rate)";
			out.push_back(std::move(l));
		}

		if (HMODULE d3d11 = GetModuleHandleW(L"d3d11.dll")) {
			wchar_t path[MAX_PATH]{};
			GetModuleFileNameW(d3d11, path, MAX_PATH);
			const auto local = root / "enblocal.ini";
			if (std::filesystem::exists(local) && std::filesystem::path(path).parent_path() == root) {
				Limiter l{ "ENB limiter" };
				l.active = IniTrue(IniValue(local, "EnableFPSLimit"));
				l.fps = l.active ? IniNumber(IniValue(local, "FPSLimit")) : 0.0;
				if (l.active && forceUnlocked && EnbBridge::LimiterOverridden()) {
					l.active = false;
					l.fps = 0.0;
					l.how = "overridden at runtime by Force override VSync & FPS cap";
				} else {
					l.how = "enblocal.ini [LIMITER] EnableFPSLimit / FPSLimit";
				}
				out.push_back(std::move(l));
			}
		}

		if (GetModuleHandleW(L"RTSSHooks64.dll"))
			out.push_back({ "RivaTuner Statistics Server", 0.0, true, "limit set in RTSS (value not readable)" });
		if (GetModuleHandleW(L"SSEFpsStabilizer.dll"))
			out.push_back({ "SSE FPS Stabilizer", 0.0, true, "its own settings (value not readable)" });
		return out;
	}

	namespace
	{
		const char* QualityName(std::uint32_t a_quality)
		{
			static const char* const kNames[] = { "Native AA", "Quality", "Balanced", "Performance", "Ultra Perf." };
			return kNames[std::min<std::uint32_t>(a_quality, 4)];
		}

		std::string FormatQualityLabel(std::uint32_t a_quality, std::uint32_t a_rw, std::uint32_t a_rh, std::uint32_t a_dw, std::uint32_t a_dh)
		{
			if (a_dw == 0 || a_rw == 0)
				return QualityName(a_quality);
			const auto actualPct = static_cast<int>(std::lround(100.0 * static_cast<double>(a_rw) / static_cast<double>(a_dw)));
			const auto presetPct = static_cast<int>(std::lround(100.0 * static_cast<double>(Config::QualityRatio(a_quality))));
			if (std::abs(actualPct - presetPct) >= 2)
				return std::format("{} ({}%)", QualityName(a_quality), actualPct);
			if (a_rw == a_dw && a_rh == a_dh)
				return "Native AA";
			return QualityName(a_quality);
		}

		void Tint(Overlay::Line& a_line, float r, float g, float b)
		{
			a_line.color[0] = r;
			a_line.color[1] = g;
			a_line.color[2] = b;
		}
	}

	void DrawOverlay(ID3D11RenderTargetView* a_target, std::uint32_t a_width, std::uint32_t a_height)
	{
		if (Menu::IsSmfHudActive())
			return;
		auto& settings = Config::Get();
		if (!settings.showOverlay.load() || !Interop::IsReady() || !a_target)
			return;

		const auto s = Current();
		std::string upscaler, frameGen, fgState, gpu, optiRoles;
		std::uint32_t rw = 0, rh = 0, dw = 0, dh = 0;
		double refresh = 60.0;
		bool fgRunning = false, antiLag2 = false, optiLoaded = false, optiFgActive = false, enbDetected = false;
		Config::OptiScalerState optiState = Config::OptiScalerState::kNone;
		{
			auto& st = Config::GetStatus();
			std::scoped_lock lock(st.mutex);
			upscaler = st.upscalerProvider;
			frameGen = st.frameGenProvider;
			fgState = st.frameGenState;
			gpu = st.gpuName;
			optiLoaded = st.optiScalerLoaded;
			optiFgActive = st.optiScalerFgActive;
			optiState = st.optiScalerState;
			optiRoles = st.optiScalerRoles;
			enbDetected = st.enbDetected;
			rw = st.renderWidth;
			rh = st.renderHeight;
			dw = st.displayWidth;
			dh = st.displayHeight;
			refresh = st.refreshRate > 1.0 ? st.refreshRate : 60.0;
			fgRunning = st.frameGenerationRunning;
			antiLag2 = st.antiLag2Available;
		}

		std::vector<Overlay::Line> lines;
		auto add = [&](std::string a_text) -> Overlay::Line& {
			lines.push_back(Overlay::Line{ std::move(a_text) });
			return lines.back();
		};
		auto addRow = [&](std::string a_label, std::string a_value) -> Overlay::Line& {
			Overlay::Line l;
			l.label = std::move(a_label);
			l.text = std::move(a_value);
			lines.push_back(std::move(l));
			return lines.back();
		};

		if (settings.overlayVersion.load())
			Tint(add(std::string("Slop Upscaling and Framegen ") + Config::kVersion), 0.6f, 0.75f, 1.0f);
		if (settings.overlayRealFps.load())
			addRow("Real", std::format("{:.1f} fps", s.realFps));
		if (settings.overlayShownFps.load()) {
			auto& l = addRow("Shown", std::format("{:.1f} fps  {}x{}", s.shownFps, s.generating ? s.generatedPerReal + 1 : 1, s.shownMeasured ? "" : " est."));
			if (s.generating)
				Tint(l, 0.45f, 1.0f, 0.45f);
		}
		if (settings.overlayFrameTime.load())
			addRow("Frame", std::format("{:.2f} ms  worst {:.1f}", s.frameTimeMs, s.worstFrameMs));
		if (settings.overlayLows.load())
			addRow("1% low", std::format("{:.1f} fps", s.lowFps));
		const bool optiOk = (optiState == Config::OptiScalerState::kOk);
		const bool optiFg = optiFgActive;
		if (settings.overlayUpscaler.load()) {
			if (settings.upscaling.load()) {
				const std::string qLabel = FormatQualityLabel(enbDetected ? settings.enbQuality.load() : settings.quality.load(), rw, rh, dw, dh);
				Tint(add(std::format("{} {} {}x{}>{}x{}", optiOk ? "OptiScaler" : upscaler.c_str(), qLabel, rw, rh, dw, dh)), 0.85f, 0.85f, 0.85f);
			} else {
				Tint(add("Upscaling off (game TAA)"), 0.85f, 0.85f, 0.85f);
			}
		}
		if (settings.overlayFrameGen.load()) {
			auto& l = addRow("FG", std::format("{}: {}", optiFg ? "OptiScaler" : frameGen.c_str(), fgState));
			if (fgRunning)
				Tint(l, 0.45f, 1.0f, 0.45f);
			else
				Tint(l, 1.0f, 0.85f, 0.35f);
		}
		if (optiLoaded && !optiRoles.empty())
			Tint(addRow("OptiScaler", optiRoles), 0.45f, 0.78f, 1.0f);
		if (settings.overlayLatency.load()) {
			static const char* const kModes[] = { "off", "on", "on + boost" };
			const char* tech = frameGen.starts_with("DLSS-G") ? "Reflex" :
			                   frameGen.starts_with("XeFG")   ? "XeLL" :
			                   antiLag2                       ? "Anti-Lag 2" : nullptr;
			const std::uint32_t m = std::min(settings.reflexMode.load(), 2u);
			const bool fgForced = tech && fgRunning && m == 0 && (std::string_view(tech) == "Reflex" || std::string_view(tech) == "XeLL");
			const char* modeText = fgForced ? "on (FG)" :
			                       (tech && std::string_view(tech) != "Reflex" && m == 2) ? "on" : kModes[m];
			Tint(addRow("Latency", tech ? std::format("{} {}", tech, modeText) : std::string("unavailable")),
				0.85f, 0.85f, 0.85f);
		}
		if (settings.overlayGpu.load())
			Tint(add(gpu.substr(0, std::min<std::size_t>(gpu.size(), 44))), 0.75f, 0.75f, 0.75f);
		if (settings.overlayVram.load())
			Tint(addRow("VRAM", std::format("{:.1f} / {:.1f} GB", s.vramUsedGB, s.vramBudgetGB)), 0.75f, 0.75f, 0.75f);
		if (settings.overlayGpuTime.load()) {
			const float aa = Interop::GpuMs(Interop::kScopeUpscale);
			const float fg = Interop::GpuMs(Interop::kScopeFrameGen);
			Tint(addRow("GPU", std::format("AA {:.2f} ms  FG {:.2f} ms", aa, fg)), 0.75f, 0.75f, 0.75f);
		}
		if (settings.overlayCpu.load())
			Tint(addRow("CPU", std::format("{:.0f}%  game {:.0f}%", s.cpuSystem, s.cpuGame)), 0.75f, 0.75f, 0.75f);
		if (settings.overlayRam.load())
			Tint(addRow("RAM", std::format("game {:.1f} GB  {:.1f} / {:.1f} GB", s.ramGameGB, s.ramUsedGB, s.ramTotalGB)), 0.75f, 0.75f, 0.75f);

		Overlay::Graph graph;
		const Overlay::Graph* graphPtr = nullptr;
		if (settings.overlayGraph.load()) {
			graph.values = FrameTimes();
			// Target for real frames: the refresh rate divided by how many frames each real one becomes.
			const double shownPerReal = s.generating ? static_cast<double>(s.generatedPerReal + 1) : 1.0;
			graph.goodMs = static_cast<float>(1000.0 / std::max(20.0, refresh / shownPerReal));
			graph.badMs = graph.goodMs * 2.0f;
			float peak = 0.0f;
			for (float v : graph.values)
				peak = std::max(peak, v);
			graph.maxValue = std::clamp(std::max(graph.badMs * 1.25f, peak * 1.1f), 10.0f, 100.0f);
			graphPtr = &graph;
		}

		Overlay::Draw(Interop::Device11(), Interop::Context11(), a_target, a_width, a_height, lines,
			static_cast<Overlay::Corner>(std::min<std::uint32_t>(settings.overlayCorner.load(), 3)), graphPtr,
			std::min<std::uint32_t>(settings.overlaySize.load(), 2));
	}

	// =========================================================================================
	// Conflicts
	// =========================================================================================
	namespace
	{
		std::mutex conflictMutex;
		std::vector<Conflict> lastConflicts;

		bool Loaded(const wchar_t* a_module) { return GetModuleHandleW(a_module) != nullptr; }

		bool FileExists(const char* a_path)
		{
			std::error_code ec;
			return std::filesystem::exists(a_path, ec);
		}

		// A system DLL name loaded from outside System32 is a wrapper (ENB, ReShade, OptiScaler...).
		std::string WrapperPath(const wchar_t* a_module)
		{
			HMODULE module = GetModuleHandleW(a_module);
			wchar_t path[MAX_PATH]{}, system[MAX_PATH]{};
			if (!module || !GetModuleFileNameW(module, path, MAX_PATH) || !GetSystemDirectoryW(system, MAX_PATH))
				return {};
			if (_wcsnicmp(path, system, wcslen(system)) == 0)
				return {};
			return stl::utf16_to_utf8(path).value_or("?");
		}

		std::string ProductName(const std::string& a_path)
		{
			const auto wide = stl::utf8_to_utf16(a_path).value_or(L"");
			DWORD handle = 0;
			const DWORD size = GetFileVersionInfoSizeW(wide.c_str(), &handle);
			if (!size)
				return {};
			std::vector<std::uint8_t> data(size);
			if (!GetFileVersionInfoW(wide.c_str(), 0, size, data.data()))
				return {};
			struct Translation
			{
				WORD language, codePage;
			}* translation = nullptr;
			UINT len = 0;
			if (!VerQueryValueW(data.data(), L"\\VarFileInfo\\Translation", reinterpret_cast<void**>(&translation), &len) || !translation)
				return {};
			const auto key = std::format(L"\\StringFileInfo\\{:04x}{:04x}\\ProductName", translation->language, translation->codePage);
			wchar_t* value = nullptr;
			if (!VerQueryValueW(data.data(), key.c_str(), reinterpret_cast<void**>(&value), &len) || !value)
				return {};
			return stl::utf16_to_utf8(value).value_or("");
		}
	}

	std::vector<Conflict> ScanConflicts()
	{
		std::vector<Conflict> found;
		auto add = [&](std::string a_name, std::string a_area, std::string a_effect, bool a_blocking) {
			found.push_back({ std::move(a_name), std::move(a_area), std::move(a_effect), a_blocking });
		};

		// Frame generators that own the swap chain.
		const bool fgEnabled = Config::Get().frameGeneration.load();
		const char* fgEffect = fgEnabled ? "Owns the swap chain too; FSR4Standalone's frame generation is disabled while it is installed." :
		                                   "Owns the swap chain too (FSR4Standalone frame generation is off anyway).";
		if (Loaded(L"ENBFrameGeneration.dll"))
			add("ENB Frame Generation (doodlum)", "Frame generation", fgEffect, true);
		if (Loaded(L"DynamicShaderFrameGen.dll"))
			add("DynamicShaderFrameGen", "Frame generation + upscaling", fgEffect, true);
		if (Loaded(L"SkyrimUpscaler.dll"))
			add("Skyrim Upscaler (PureDark)", "Frame generation + upscaling", fgEffect, true);
		if (Loaded(L"OptiScaler.dll") || Loaded(L"OptiScaler.asi")) {
			if (OptiScalerBridge::WillActivate())
				add("OptiScaler", "Info", "Running via OptiScaler passthrough mode (plain D3D12 swap chain).", false);
			else
				add("OptiScaler", "Frame generation + upscaling", fgEffect, true);
		}

		// Upscalers / TAA replacements.
		if (Loaded(L"ENBAntiAliasing.dll"))
			add("ENB Anti-Aliasing (doodlum)", "Upscaling / TAA",
				"Also replaces the game's TAA. Disable one of them (FSR4Standalone: Upscaling Enabled=false).", false);
		if (Loaded(L"CommunityShaders.dll")) {
			if (FileExists("Data/Shaders/Features/FrameGeneration.ini"))
				add("Community Shaders Frame Generation", "Frame generation", fgEffect, true);
			if (FileExists("Data/Shaders/Features/Upscaling.ini"))
				add("Community / Open / Bottled Shaders Upscaling", "Upscaling / TAA + Frame generation",
					std::string("Replaces TAA and can generate frames. ") + fgEffect + " Turn its upscaling off or disable FSR4Standalone upscaling.", true);
			else
				add("Community Shaders", "Info", "No upscaling feature installed; should coexist.", false);
		}

		// Wrappers and pacing tools.
		if (const auto path = WrapperPath(L"d3d11.dll"); !path.empty()) {
			const auto product = ProductName(path);
			const bool enb = FileExists("enbseries.ini") || product.find("ENB") != std::string::npos;
			add(enb ? "ENBSeries" : (product.empty() ? "d3d11.dll wrapper" : product), "Graphics wrapper",
				"Allowed. Frame generation on top of a d3d11.dll wrapper is untested: if its effects disappear, report it. (" + path + ")", false);
		}
		if (const auto path = WrapperPath(L"dxgi.dll"); !path.empty()) {
			const auto product = ProductName(path);
			add(product.empty() ? "dxgi.dll wrapper" : product, "Graphics wrapper",
				"A dxgi.dll proxy (ReShade, OptiScaler, ...) sees the frame generator's swap chain. (" + path + ")", false);
		}
		if (Loaded(L"SSEDisplayTweaks.dll"))
			add("SSE Display Tweaks", "Frame pacing",
				"Its frame limiter and borderless settings also manage the swap chain. Keep its FramerateLimit off and let one tool pace frames.", false);
		if (Loaded(L"EngineFixes.dll"))
			add("SSE Engine Fixes", "Info", "No conflict expected.", false);

		{
			std::scoped_lock lock(conflictMutex);
			lastConflicts = found;
		}
		for (const auto& c : found)
			logger::info("[Conflicts] {}: {} - {}", c.name, c.area, c.effect);
		if (found.empty())
			logger::info("[Conflicts] none detected");
		return found;
	}

	std::vector<Conflict> Conflicts()
	{
		std::scoped_lock lock(conflictMutex);
		return lastConflicts;
	}

	std::string FrameGenConflict()
	{
		for (const auto& c : ScanConflicts())
			if (c.blocking && (c.area.find("Frame generation") != std::string::npos || c.area.find("frame generation") != std::string::npos))
				return c.name;
		return {};
	}

	// =========================================================================================
	// Export
	// =========================================================================================
	namespace
	{
		std::string FileVersion(const std::wstring& a_path)
		{
			DWORD handle = 0;
			const DWORD size = GetFileVersionInfoSizeW(a_path.c_str(), &handle);
			if (!size)
				return {};
			std::vector<std::uint8_t> data(size);
			VS_FIXEDFILEINFO* info = nullptr;
			UINT len = 0;
			if (!GetFileVersionInfoW(a_path.c_str(), 0, size, data.data()) || !VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info)
				return {};
			return std::format("{}.{}.{}.{}", HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
		}

		std::string ReadFile(const char* a_path)
		{
			std::ifstream in(a_path);
			if (!in)
				return "(not found)\n";
			return { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
		}
	}

	std::string Export()
	{
		auto dir = SKSE::log::log_directory();
		if (!dir)
			return {};
		const auto now = std::chrono::system_clock::now();
		const auto stamp = std::format("{:%Y%m%d_%H%M%S}", std::chrono::floor<std::chrono::seconds>(now));
		const auto path = *dir / std::format("FSR4Standalone_diagnostics_{}.txt", stamp);

		std::ofstream out(path);
		if (!out) {
			logger::error("[Diagnostics] Cannot write {}", path.string());
			return {};
		}

		out << "Slop Upscaling and Framegen diagnostics, " << std::format("{:%Y-%m-%d %H:%M:%S}", std::chrono::floor<std::chrono::seconds>(now)) << " (UTC)\n";
		out << "Skyrim " << REL::Module::get().version().string() << "\n\n";

		{
			auto& st = Config::GetStatus();
			std::scoped_lock lock(st.mutex);
			out << "== Status\n"
				<< "GPU: " << st.gpuName << "\n"
				<< "AMD runtime loaded: " << (st.ffxLoaded ? "yes" : "no") << "\n"
				<< "Upscaler: " << st.upscalerProvider << "\n"
				<< "Frame generator: " << st.frameGenProvider << " (swap chain proxy " << (st.proxyActive ? "active" : "inactive")
				<< ", generating " << (st.frameGenerationRunning ? "yes" : "no") << ")\n"
				<< "Neural Rendering: " << st.neuralRenderingStatus << "\n"
				<< std::format("Resolution: {}x{} render -> {}x{} display, {:.1f} Hz\n", st.renderWidth, st.renderHeight, st.displayWidth, st.displayHeight, st.refreshRate)
				<< "Backend notes:\n" << (st.backendNotes.empty() ? "  none\n" : st.backendNotes)
				<< "Last error: " << (st.lastError.empty() ? "none" : st.lastError) << "\n\n";
		}

		out << "== Conflicts\n";
		const auto conflicts = ScanConflicts();
		if (conflicts.empty())
			out << "none detected\n";
		for (const auto& c : conflicts)
			out << "- " << c.name << " [" << c.area << (c.blocking ? ", blocks a feature" : "") << "]: " << c.effect << "\n";

		out << "\n== Settings (FSR4Standalone.ini)\n" << ReadFile("Data/SKSE/Plugins/FSR4Standalone.ini") << "\n";

		out << "== FPS history (one line per second, oldest first)\n";
		{
			std::scoped_lock lock(statsMutex);
			for (const auto& s : history)
				out << std::format("real {:6.1f}  shown {:6.1f}{}  avg {:5.2f} ms  worst {:6.2f} ms  FG {}\n",
					s.realFps, s.shownFps, s.shownMeasured ? "      " : " (est.)", s.frameTimeMs, s.worstFrameMs, s.generating ? "on" : "off");
			if (history.empty())
				out << "(no frames yet)\n";
		}

		out << "\n== Loaded modules outside Windows\n";
		{
			std::vector<HMODULE> modules(1024);
			DWORD needed = 0;
			if (EnumProcessModules(GetCurrentProcess(), modules.data(), static_cast<DWORD>(modules.size() * sizeof(HMODULE)), &needed)) {
				modules.resize(std::min<std::size_t>(modules.size(), needed / sizeof(HMODULE)));
				wchar_t windows[MAX_PATH]{};
				GetWindowsDirectoryW(windows, MAX_PATH);
				for (auto module : modules) {
					wchar_t path[MAX_PATH]{};
					if (!GetModuleFileNameW(module, path, MAX_PATH) || _wcsnicmp(path, windows, wcslen(windows)) == 0)
						continue;
					out << stl::utf16_to_utf8(path).value_or("?") << "  " << FileVersion(path) << "\n";
				}
			}
		}

		out << "\n== Recent log\n";
		for (const auto& line : RecentLog(kLogLines))
			out << line << "\n";

		logger::info("[Diagnostics] Exported {}", path.string());
		return path.string();
	}
}
