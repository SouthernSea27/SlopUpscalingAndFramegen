#pragma once
// FSR4Standalone - settings, hotkeys and in-game menu (SKSE Menu Framework, optional).
// Shared contract between the render core (Core*, Upscaler*, SwapChain*) and the UI layer
// (Config.cpp, Hotkeys.cpp, Menu.cpp).

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <format>
#include <mutex>
#include <string>
#include <vector>

namespace Config
{
	inline constexpr const char* kVersion = FSR4_VERSION_STRING;

	// Two-key combination. Codes are SKSE/Skyrim input ids:
	//   keyboard   = DirectInput scan code (0x01..0xFF)
	//   mouse      = 0x100 + button index (0x100 left, 0x101 right, 0x102 middle, ...)
	// key2 == 0 means a single-key binding. key1 == 0 means unbound.
	struct Hotkey
	{
		std::uint32_t key1 = 0;
		std::uint32_t key2 = 0;
	};

	enum class Quality : std::uint32_t
	{
		kNativeAA = 0,
		kQuality = 1,
		kBalanced = 2,
		kPerformance = 3,
		kUltraPerformance = 4,
	};

	struct Settings
	{
		// Upscaling. false = leave the game's own TAA alone (plugin only does frame generation).
		std::atomic<bool> upscaling{ true };
		std::atomic<std::uint32_t> quality{ static_cast<std::uint32_t>(Quality::kQuality) };
		std::atomic<float> sharpness{ 0.55f };  // 0..1, FSR RCAS
		// Provider chosen by name from Status::upscalerVersions, or "Auto" (newest the GPU/driver supports).
		// Guarded by mutex because it is a string.
		std::string upscalerVersion = "Auto";

		// Frame generation.
		std::atomic<bool> frameGeneration{ true };
		std::atomic<bool> frameGenerationAsync{ true };        // FSR FG async compute workloads (live)
		std::atomic<bool> frameGenerationLowRefresh{ false };  // allow FG below 120 Hz (live)
		std::atomic<bool> frameGenerationInMenus{ true };
		std::atomic<bool> frameGenerationInLoading{ true };    // allow FG in loading screens (live)
		std::atomic<bool> lowerResolutionWithEnb{ false };     // ENB cannot handle a lower render resolution (live)
		std::atomic<bool> renderSmallerWithEnb{ false };       // ENB: render the whole game smaller, FSR at present (restart)

		// ENB profile: used only while ENB is present (the settings above stay for non-ENB play).
		std::atomic<std::uint32_t> enbUpscalerBackend{ 0 };    // 0 = AMD FSR, 1 = Intel XeSS (live)
		std::atomic<std::uint32_t> enbQuality{ 1 };            // render size when rendering smaller (restart)
		std::atomic<float> enbSharpness{ 0.65f };               // FSR sharpening with ENB
		std::atomic<bool> enbSharpUI{ true };                  // upscale before the UI, so the UI draws at full size (live)
		std::atomic<bool> enbTextureSharpening{ true };        // negative texture LOD bias when rendering smaller (restart)
		std::atomic<bool> replaceSwapChain{ true };            // off: ENB/ReShade keep the swap chain, no FG (restart)

		// Frame rate cap on frames shown (generated included); applied last before the display. 0 = off.
		std::atomic<std::uint32_t> fpsCap{ 0 };
		std::atomic<std::uint32_t> vsyncOverride{ 0 };         // 0 = auto (off during FG), 1 = force off, 2 = force on
		std::atomic<bool> frameLimiter{ false };  // pace to refresh rate when VSync is off (VRR)
		std::atomic<bool> forceUnlockFramerate{ false };       // override all VSync & FPS cap settings (live)

		// Backends (see Backends.h). Upscaler switches live; frame generator is read at startup.
		std::atomic<std::uint32_t> upscalerBackend{ 0 };  // 0 FSR, 1 XeSS, 2 DLSS
		std::atomic<std::uint32_t> frameGenBackend{ 0 };  // 0 FSR FG, 1 XeFG, 2 DLSS-G (restart)
		std::atomic<std::uint32_t> dlssPreset{ 0 };       // 0 default, 1 J, 2 K, 3 L, 4 M
		std::atomic<std::uint32_t> dlssgGenerated{ 1 };   // DLSS-G frames generated per real frame: 1 = 2x, 2 = 3x, 3 = 4x
		std::atomic<std::uint32_t> reflexMode{ 1 };       // 0 off, 1 on, 2 on + boost (DLSS-G); XeLL follows on/off for XeFG
		std::atomic<bool> neuralRendering{ false };        // DLSS 5 Neural Rendering on the upscaled frame
		std::atomic<float> neuralRenderingIntensity{ 1.0f };
		std::atomic<bool> spoofNvidia{ false };            // report the GPU as NVIDIA to other components (restart)
		std::atomic<bool> optiScaler{ false };             // load Data\OptiScaler\OptiScaler.asi and hand off swap chain (restart)
		std::atomic<std::int32_t> optiScalerLastShortcutKey{ 0x24 };  // remembered VK for OptiScaler's [Menu] ShortcutKey (default Home)

		// Performance overlay ("watermark") and diagnostics. Each item is shown on its own.
		std::atomic<bool> showOverlay{ false };
		std::atomic<std::uint32_t> overlayCorner{ 1 };    // 0 top-left, 1 top-right, 2 bottom-left, 3 bottom-right
		std::atomic<std::uint32_t> overlaySize{ 1 };      // 0 small, 1 normal, 2 large
		std::atomic<bool> overlayVersion{ true };          // "FSR4Standalone 1.3.0"
		std::atomic<bool> overlayRealFps{ true };          // rendered frames per second
		std::atomic<bool> overlayShownFps{ true };         // frames on screen incl. generated (+ multiplier)
		std::atomic<bool> overlayFrameTime{ true };        // average / worst real frame time
		std::atomic<bool> overlayLows{ true };             // 1% low fps
		std::atomic<bool> overlayGraph{ true };            // frame-time graph
		std::atomic<bool> overlayUpscaler{ true };         // upscaler, quality, render -> output resolution
		std::atomic<bool> overlayFrameGen{ true };         // frame generator and what it is doing right now
		std::atomic<bool> overlayLatency{ false };         // low-latency mode (Reflex / XeLL)
		std::atomic<bool> overlayGpu{ false };             // GPU name
		std::atomic<bool> overlayVram{ false };            // VRAM used / budget
		std::atomic<bool> overlayCpu{ false };             // CPU usage: whole system and the game process
		std::atomic<bool> overlayRam{ false };             // RAM: game process and whole system
		std::atomic<bool> overlayGpuTime{ true };          // GPU time of anti-aliasing / frame generation work
		std::atomic<bool> diagnosticsLog{ false };         // write a stats line to the log every second

		Hotkey toggleFrameGeneration{ 0x2A, 0x43 };  // LShift + F9
		Hotkey toggleUpscaling{ 0x2A, 0x44 };        // LShift + F10
		Hotkey toggleOverlay{ 0x2A, 0x57 };          // LShift + F11
		Hotkey openOptiScalerWindow{ 0xD2, 0x00 };   // Insert
	};

	enum class OptiScalerState : std::uint8_t
	{
		kNone = 0,
		kOk = 1,
		kWarn = 2,
		kError = 3,
	};

	// Live state the core publishes for the menu. Guarded by Status::mutex.
	struct Status
	{
		std::mutex mutex;
		std::string upscalerProvider = "not created";          // active provider name, e.g. "FSR 4.1.2"
		std::string frameGenProvider = "none";                  // e.g. "FSR FG 3.1.5", "XeFG 3.0", "DLSS-G 310.4"
		std::string neuralRenderingStatus = "off";              // NeuralRendering::StatusText()
		std::string backendNotes;                               // why a backend is unavailable (multi-line)
		std::string gpuName;                                    // adapter description + vendor/device id
		std::vector<std::string> upscalerVersions;              // names the runtime offers on this GPU
		std::string lastError;                                  // last core error, shown in the menu
		bool ffxLoaded = false;                                 // AMD runtime DLLs found and loaded
		bool antiLag2Available = false;                         // AMD Radeon Anti-Lag 2 driver interface available
		bool proxyActive = false;                               // D3D12 swap chain in use (needed for FG)
		bool frameGenerationRunning = false;                    // FG actually generating this frame
		std::string frameGenState = "not started";              // what FG is doing right now and why
		std::uint32_t vendorId = 0;                             // 0x1002 AMD, 0x10DE NVIDIA, 0x8086 Intel
		bool streamlineLoaded = false;                          // NVIDIA Streamline initialised at startup
		bool optiScalerLoaded = false;                          // OptiScaler passthrough active this session
		bool optiScalerFromGameFolder = false;                  // OptiScaler was already loaded from the game folder
		bool optiScalerFeedFsrFg = false;                       // feeding FSR FG + HUD-less to OptiScaler (auto-selected from FGInput)
		bool optiScalerFgActive = false;                        // true when OptiScaler is kOk and owns FG output
		bool optiScalerRatioOverrideActive = false;             // true only when active render scale came from OptiScaler's ratio query
		bool optiScalerAmdFgDirectWarn = false;                 // true if FGInput=fsrfg but AMD FG is running directly without OptiScaler
		OptiScalerState optiScalerState = OptiScalerState::kNone;
		std::string optiScalerStatus = "off";                   // status text for OptiScaler passthrough
		std::string optiScalerRoles;                            // e.g. "Upscaling (fsr31) + FG (fsrfg)" for HUD widget
		std::string scaleRefusalReason;                         // startup reason why ENB render smaller was not used (display only)
		std::string startupRenderSizeSource;                    // "Override all", "Quality override", or "Base preset"
		std::string upscalerRequested, frameGenRequested;       // what the settings asked for
		std::uint32_t frameGenMaxGenerated = 1;                 // frames the active generator can add per real one
		std::uint32_t frameGenKind = 0;                         // 0 FSR FG, 1 XeFG, 2 DLSS-G (what actually runs)
		std::int32_t gameSyncInterval = -1;                     // VSync interval the game asks for (-1 unknown)
		std::string capPacer;                                   // who enforces the FPS cap right now
		bool enbDetected = false;                               // ENB's d3d11.dll is loaded
		bool presentUpscaling = false;                          // ENB upscaling: whole frame upscaled at present
		float textureLodBias = 0.0f;                            // applied to world texture samplers (0 = none)
		std::uint32_t renderWidth = 0, renderHeight = 0;
		std::uint32_t displayWidth = 0, displayHeight = 0;
		double refreshRate = 0.0;
	};

	Settings& Get();
	Status& GetStatus();

	// Render scale of a quality preset (1.0 = Native AA).
	inline float QualityRatio(std::uint32_t a_quality)
	{
		switch (a_quality) {
		case 0: return 1.0f;
		case 1: return 1.0f / 1.5f;
		case 2: return 1.0f / 1.7f;
		case 3: return 0.5f;
		case 4: return 1.0f / 3.0f;
		default: return 1.0f / 1.5f;
		}
	}

	inline const char* QualityName(std::uint32_t a_quality)
	{
		static const char* const kNames[] = { "Native AA", "Quality", "Balanced", "Performance", "Ultra Perf." };
		return kNames[std::min<std::uint32_t>(a_quality, 4)];
	}

	inline std::string FormatQualityLabel(std::uint32_t a_quality, std::uint32_t a_rw, std::uint32_t a_rh,
		std::uint32_t a_dw, std::uint32_t a_dh, bool a_optiScalerRatioOverride)
	{
		if (a_dw > 0 && a_rw > 0 && a_rw == a_dw && a_rh == a_dh)
			return "Native AA";
		if (a_optiScalerRatioOverride && a_dw > 0 && a_rw > 0) {
			const auto actualPct = static_cast<int>(std::lround(100.0 * static_cast<double>(a_rw) / static_cast<double>(a_dw)));
			return std::format("{} ({}%)", QualityName(a_quality), actualPct);
		}
		return QualityName(a_quality);
	}

	// Values of the settings that only apply at startup, captured at plugin load (restart detection).
	struct StartupValues
	{
		std::uint32_t frameGenBackend = 0;
		std::uint32_t upscalerBackend = 0;
		bool spoofNvidia = false;
		bool optiScaler = false;
		bool replaceSwapChain = true;
		bool renderSmallerWithEnb = false;
		std::uint32_t enbQuality = 1;
		bool enbTextureSharpening = true;
	};
	const StartupValues& Startup();

	// Menu, ENB widget, and hotkey edits mark the settings dirty; a core background worker writes
	// them ~500 ms after the last edit (works with or without SKSE Menu Framework), and any pending
	// save is flushed synchronously on clean shutdown.
	inline std::atomic<bool> dirty{ false };
	inline std::atomic<std::uint64_t> lastEditMs{ 0 };
	inline std::atomic<bool> saveFailed{ false };
	void MarkDirty();
	void StartAutoSaveWorker();
	void Shutdown();

	// Thread-safe accessors for Hotkey bindings (shared between input, menu, and background save threads).
	Hotkey ReadHotkey(const Hotkey& a_hotkey);
	void WriteHotkey(Hotkey& a_hotkey, std::uint32_t a_key1, std::uint32_t a_key2);

	// Set when the user changes upscalerVersion; the core recreates its context and clears it.
	inline std::atomic<bool> upscalerVersionDirty{ false };

	// INI at Data/SKSE/Plugins/FSR4Standalone.ini. Load() at plugin load; missing file -> defaults
	// and the file is written. Save() writes all fields.
	void Load();
	void Save();
	// FSR version used while ENB is present ("FSR 3" = newest 3.x, like doodlum's ENB Anti-Aliasing).
	std::string GetEnbUpscalerVersion();
	void SetEnbUpscalerVersion(const std::string&);
	// The version the FSR backend should use right now (ENB-aware).
	std::string EffectiveUpscalerVersion();
	std::string GetUpscalerVersion();             // thread-safe copy
	void SetUpscalerVersion(const std::string&);  // thread-safe, sets upscalerVersionDirty

	// Human-readable name for an input id ("Left Shift", "F9", "Mouse 4"). Unknown -> "Key 0x.."
	std::string KeyName(std::uint32_t a_code);
	std::string HotkeyName(const Hotkey& a_hotkey);  // "Left Shift + F9", "Unbound"

	// DirectInput scan code <-> Win32 Virtual-Key conversion (for OptiScaler ShortcutKey collision checks).
	int DirectInputToVk(std::uint32_t a_dik);
	std::uint32_t VkToDirectInput(int a_vk);
	bool HotkeyContainsVk(const Hotkey& a_hotkey, int a_vk);
}

namespace Hotkeys
{
	// Registers an input event sink (call at kDataLoaded). Fires the actions in Config::Settings:
	// toggleFrameGeneration flips Settings::frameGeneration, toggleUpscaling flips Settings::upscaling.
	// Each toggle shows a short HUD notification ("FSR4: Frame generation ON").
	void Install();

	// Capture mode for the menu's "rebind" button: the next 1-2 keys pressed become the binding.
	void BeginCapture(Config::Hotkey* a_target);
	void CancelCapture();
	void PollCapture(int a_frameCount = -1, std::uint32_t a_uiMouseMask = 0, bool a_uiEscActive = false);
	bool IsCapturing();
	bool IsSwallowingMouse();
	bool IsSwallowingEscape();
	std::string LastCaptureError();
	void ClearCaptureError();

	// Notify the hotkey sink whenever Slop's window or SKSE Menu Framework opens or closes
	// so held keys are cleared and physically-held keys are latched until released.
	void NotifyMenuTransition();
}

namespace Menu
{
	// Registers pages and the HUD overlay widget with SKSE Menu Framework if SKSEMenuFramework.dll is installed (call at kDataLoaded).
	void Register();

	// True when the performance overlay is rendered by SKSE Menu Framework's HUD layer (so the D3D11 fallback should stay off).
	bool IsSmfHudActive();

	// Standalone OptiScaler settings window (opened via Insert or the OptiScaler tab).
	void ToggleOptiScalerWindow();
	void OpenOptiScalerWindow();
	bool IsOptiScalerWindowOpen();
	bool IsSmfMainMenuOpen();
	bool HasExactSmfMenuState();
	void OnPresentFrame();
}
