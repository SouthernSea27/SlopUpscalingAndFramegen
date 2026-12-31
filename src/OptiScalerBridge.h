#pragma once
// Optional OptiScaler passthrough loader (Data\OptiScaler\OptiScaler.asi or fallback OptiScaler.dll).
// When enabled at startup and present, loads OptiScaler right before D3D12 device creation so
// OptiScaler sees a clean native D3D12 device, fresh DXGI factory, and plain passthrough swap chain.

#include <string>

namespace OptiScalerBridge
{
	// Shared pre-init check (evaluated once after Config::Load()).
	// True only when Config::Startup().optiScaler is true AND either an existing OptiScaler
	// module is already loaded in the process or Data\OptiScaler\OptiScaler.asi|.dll exists on disk.
	bool WillActivate();

	// Called from the non-proxy D3D11 hook branch when the D3D12 swap chain proxy was skipped
	// (e.g. exclusive fullscreen or another frame generator conflict), so LoadIfEnabled() will not
	// load OptiScaler onto the live D3D11 swap chain.
	void SetProxySkipped(const std::string& a_reason);

	// Loads Data\OptiScaler\OptiScaler.asi (or fallback .dll) if WillActivate() is true and no
	// existing OptiScaler instance is already loaded. Safe to call repeatedly.
	bool LoadIfEnabled();

	// True once OptiScaler is active in this session (loaded by us or already loaded from game root).
	bool IsActive();

	// True once OptiScaler is active and was already loaded from the game folder (not Data\OptiScaler).
	bool IsLoadedFromGameFolder();

	// True when OptiScaler is active and OptiScaler.ini [FrameGen] FGInput selects FSR-FG (or nofg/auto),
	// so the plugin should feed its FFX FG + real HUD-less buffer instead of a plain passthrough swap chain.
	bool ShouldFeedFsrFg();

	// Updates the feed flag if SwapChain::Create() had to fall back to PassthroughFrameGen.
	void SetFeedFsrFg(bool a_feed);

	// One-time late check (~present 60): inspects Present (and optional fresh factory) jump targets
	// to verify OptiScaler actually hooked the swap chain, updating status/log if not.
	void VerifyHooked(IDXGISwapChain* a_swapChain, IDXGIFactory2* a_factory = nullptr);

	// Called if SwapChain::Create() fails after OptiScaler was already loaded.
	void NotifySwapChainFailed();

	// True if OptiScaler.ini had [FSR] FsrAgilitySDKUpgrade=true (or 1) at startup inspection.
	bool IsAgilityUpgradeEnabled();

	// Human-readable status for the menu and logs.
	std::string StatusText();
}
