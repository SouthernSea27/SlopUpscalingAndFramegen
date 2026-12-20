#pragma once
// D3D12 swap chain proxy for frame generation. The game keeps rendering with D3D11 into a
// shared "back buffer" texture; Present() copies it into the frame generator's swap chain
// (FSR FG, XeFG or DLSS-G, chosen at startup - see Backends.h).

#include "Backends.h"
#include "Interop.h"
#include "FSR4Probe.h"

namespace SwapChain
{
	// Called from the device-creation hook when frame generation is possible.
	// Returns the IDXGISwapChain the game should use, or null on failure (caller falls back).
	IDXGISwapChain* Create(IDXGIAdapter* a_adapter, const DXGI_SWAP_CHAIN_DESC& a_desc);
	bool IsActive();

	// "Render smaller for more FPS" (ENB): the game and ENB render at the render size; the real swap
	// chain is display size and each finished frame is upscaled with FSR at Present. Set before the
	// device is created.
	void SetPresentScale(std::uint32_t a_displayWidth, std::uint32_t a_displayHeight, std::uint32_t a_renderWidth, std::uint32_t a_renderHeight);
	void ClearPresentScale();
	bool PresentScaling();
	float PresentScaleFactor();  // display / render width (1 when off)
	void RequestHistoryReset();
	// ENB "Sharp UI": called right before the UI is drawn. Enlarges the scene with FSR into a full-size
	// buffer and points the engine's frame buffer at it, so the UI draws at full resolution.
	void UpscaleBeforeUI();
	// Without the proxy: hooks the game's own DXGI swap chain for the FPS overlay and records why
	// frame generation is unavailable.
	void HookNativePresent(IDXGISwapChain* a_swapChain, const std::string& a_reason);
	double QueryRefreshRate(HWND a_window);

	// Frame-generation inputs for this frame (filled by the render hooks, consumed at Present).
	struct FrameInputs
	{
		bool valid = false;                 // depth/motion vectors were copied this frame
		ID3D12Resource* depth = nullptr;    // R32_FLOAT, render-size region at top-left
		ID3D12Resource* motion = nullptr;   // R16G16_FLOAT, render-size region at top-left
		std::uint32_t renderWidth = 0, renderHeight = 0;
		float jitterX = 0.0f, jitterY = 0.0f;  // Backends.h convention
		bool reset = false;
		Backends::Camera camera;
	};
	FrameInputs& Inputs();

	// Copies the finished scene (before UI) for frame generation's HUD-less input.
	void CaptureHUDLess();
	// Ends the UI redirect at the game's present call (before ENB's present-time passes).
	void CloseUiWindow();

	// Latency markers (Reflex / XeLL), forwarded to the active frame generator.
	enum class MarkerKind
	{
		kSimulationStart,
		kRenderSubmitStart,
	};
	void Marker(MarkerKind a_kind);

	// For the FPS counter: whether this frame was generated from, how many generated frames per real
	// one, and the frame generator's swap chain present counter (0 if unknown).
	bool Generating();
	std::uint32_t GeneratedPerReal();
	std::uint64_t PresentCount();

	// FSR4Diag probe (see FSR4Probe.h); nullptr detaches.
	void SetProbe(FSR4Probe::Callback a_callback);
}
