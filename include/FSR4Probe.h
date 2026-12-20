#pragma once

// Probe interface between FSR4Standalone and the optional FSR4Diag plugin (diagnostics only).
// FSR4Standalone exports:
//   bool  FSR4S_SetProbe(std::uint32_t version, FSR4Probe::Callback callback)  (nullptr detaches)
//   bool  FSR4S_GetSharpUi() / void FSR4S_SetSharpUi(bool)   (live, not saved to the INI)
//   const char* FSR4S_Version()
// The callback runs on the render thread inside Present, after the UI, before the frame is handed
// to D3D12. It may record D3D11 work on Frame::context but must restore any state it changes.

#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11Texture2D;

namespace FSR4Probe
{
	inline constexpr std::uint32_t kVersion = 1;

	struct Frame
	{
		std::uint32_t version;
		ID3D11DeviceContext* context;
		ID3D11Texture2D* smallFrame;       // game-size back buffer as it is at present
		ID3D11Texture2D* smallPreUi;  // game-size copy taken when the UI starts (null if none this frame)
		ID3D11Texture2D* scenePreUi;  // display-size FSR result before the UI (Sharp UI only, else null)
		ID3D11Texture2D* final;       // display-size image sent to the display (null if none)
		std::uint32_t gameWidth, gameHeight, displayWidth, displayHeight;
		std::uint32_t stateWidth, stateHeight, viewportWidth, viewportHeight;  // engine State after this frame
		float jitterX, jitterY;            // jitter FSR was given (render pixels)
		std::uint32_t presentScaling;      // 1: render smaller with ENB
		std::uint32_t sharpUi;             // 1: Sharp UI ran this frame
		std::uint32_t worldValid;          // 1: a 3D frame was rendered (depth/motion captured)
		std::uint32_t finalIsPrevious;     // 1: 'final' holds the previous frame (whole-frame FSR path)
		std::uint64_t presentIndex;
	};

	using Callback = void (*)(const Frame*);
	using SetProbeFn = bool (*)(std::uint32_t, Callback);
	using GetSharpUiFn = bool (*)();
	using SetSharpUiFn = void (*)(bool);
	using VersionFn = const char* (*)();
}
