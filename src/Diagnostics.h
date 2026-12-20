#pragma once
// Frame statistics (FPS overlay), an in-memory copy of the log, conflicting-mod detection and a
// one-click diagnostics export.

namespace Diagnostics
{
	// ---- log ------------------------------------------------------------------------------
	// spdlog sink keeping the last lines in memory (menu viewer + export). Add to the logger at load.
	std::shared_ptr<spdlog::sinks::sink> MakeRingSink();
	std::vector<std::string> RecentLog(std::size_t a_maxLines);

	// ---- frame statistics -----------------------------------------------------------------
	// Called once per real (rendered) frame on the render thread.
	// a_generating: frame generation produced frames for this one; a_generatedPerReal: how many.
	// a_presentCount: the frame generator's swap chain present counter (0 = unknown).
	void OnRealFrame(bool a_generating, std::uint32_t a_generatedPerReal, std::uint64_t a_presentCount);

	struct FrameStats
	{
		double realFps = 0.0;       // frames the game rendered
		double shownFps = 0.0;      // frames sent to the display, generated ones included
		bool shownMeasured = false; // true: counted from the swap chain; false: real x multiplier estimate
		double frameTimeMs = 0.0;   // average real frame time
		double worstFrameMs = 0.0;  // slowest real frame in the last second
		double lowFps = 0.0;        // 1% low
		bool generating = false;
		std::uint32_t generatedPerReal = 0;
		double vramUsedGB = 0.0, vramBudgetGB = 0.0;
		double cpuSystem = 0.0, cpuGame = 0.0;                   // % of all logical cores
		double ramGameGB = 0.0, ramUsedGB = 0.0, ramTotalGB = 0.0;  // game private bytes, system in use / total
	};
	FrameStats Current();
	std::vector<float> FrameTimes();

	// Other frame-rate limits in effect (game VSync, SSE Display Tweaks, ENB, RTSS ...). fps 0 = unknown.
	struct Limiter
	{
		std::string name;
		double fps = 0.0;
		bool active = false;
		std::string how;  // where it is set / how to change it
	};
	std::vector<Limiter> OtherLimiters();

	// ENB settings that hurt FSR (edge AA / temporal AA / depth of field on a jittered image).
	std::vector<std::string> EnbSettingWarnings();
	void LogScaleEnvironment();  // ENB / Display Tweaks settings that change render sizes  // last ~200 real frame times in ms, oldest first

	// Draws the performance overlay into a_target if enabled. Called at Present (after the game's UI
	// and SKSE Menu Framework), on the render thread.
	void DrawOverlay(ID3D11RenderTargetView* a_target, std::uint32_t a_width, std::uint32_t a_height);

	// ---- conflicts --------------------------------------------------------------------------
	struct Conflict
	{
		std::string name;    // "ENB Frame Generation (doodlum)"
		std::string area;    // "Frame generation", "Upscaling", "Frame pacing", "Graphics wrapper"
		std::string effect;  // what happens / what the plugin does about it
		bool blocking = false;  // FSR4Standalone disables the overlapping feature because of it
	};
	// Scans loaded modules and known config files. Cheap; call at kDataLoaded and from the menu.
	std::vector<Conflict> ScanConflicts();
	std::vector<Conflict> Conflicts();  // result of the last scan
	// Name of an installed frame generator that owns the swap chain, or empty.
	std::string FrameGenConflict();

	// ---- export ---------------------------------------------------------------------------------
	// Writes FSR4Standalone_diagnostics_<date>_<time>.txt next to FSR4Standalone.log (settings, status,
	// GPU, conflicts, loaded modules with versions, FPS history, recent log). Returns its path or "".
	std::string Export();
}

// Startup breadcrumbs: log the first time a code path runs (log is flushed per line), so a crash
// before the main menu shows the last step reached.
#define FSR4_TRACE_ONCE(msg)                        \
	do {                                            \
		static bool fsr4TraceDone = false;          \
		if (!fsr4TraceDone) {                       \
			fsr4TraceDone = true;                   \
			SKSE::log::info("[Trace] " msg);        \
		}                                           \
	} while (false)

