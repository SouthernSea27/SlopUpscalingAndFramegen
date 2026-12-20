#pragma once
// NVIDIA DLSS 5 Neural Rendering (NGX feature 18, nvngx_dlssnr.dll 310.8.x/310.9.x).
// Runs on the upscaled, still linear-HDR frame (display size) before tone mapping.
// On RTX GPUs via the NVIDIA driver's NGX; on AMD only with a DLSS-on-AMD layer such as
// DLSS-NR-on-AMD installed. Fails gracefully (Available() == false) everywhere else.

#include "Backends.h"

namespace NeuralRendering
{
	struct Tuning
	{
		float intensity = 1.0f;  // 0..1, blend of NR result over the input
	};

	// Looks for nvngx_dlssnr.dll in Data/SKSE/Plugins/FSR4Standalone/ and initialises NGX on the
	// device. Safe to call repeatedly; returns false and records a reason if unavailable.
	bool Init(ID3D12Device* a_device);
	bool Available();
	std::string StatusText();  // "ready (310.8.2)", "nvngx_dlssnr.dll not found", ...

	// Records NR into a_params.list. color is display size, linear HDR, in UNORDERED_ACCESS state;
	// the result is written back into it. depth/motion are render size (NON_PIXEL_SHADER_RESOURCE).
	// Returns false on failure (input left unchanged).
	bool Apply(const Backends::UpscaleParams& a_params, ID3D12Resource* a_colorInOut, const Tuning& a_tuning);

	void Shutdown();
}
