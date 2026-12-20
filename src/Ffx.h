#pragma once
// AMD FidelityFX SDK 2.4 runtime (loader + upscaler + frame generation DLLs, shipped in
// Data/SKSE/Plugins/FSR4Standalone/). The loader import library is delay-loaded; nothing may
// call into ffx before Load() succeeded.

#include <FidelityFX/api/include/ffx_api.h>
#include <FidelityFX/api/include/ffx_api.hpp>
#include <FidelityFX/api/include/dx12/ffx_api_dx12.hpp>
#include <FidelityFX/framegeneration/include/ffx_framegeneration.hpp>
#include <FidelityFX/framegeneration/include/dx12/ffx_api_framegeneration_dx12.hpp>
#include <FidelityFX/upscalers/include/ffx_upscale.hpp>

namespace Ffx
{
	inline constexpr auto kDir = L"Data\\SKSE\\Plugins\\FSR4Standalone\\";

	// Loads the AMD DLLs. Returns false (and logs) when the loader is missing.
	bool Load();
	bool IsLoaded();
	bool HasFrameGeneration();

	// Upscaler provider names the runtime offers for this D3D12 device ("FSR 4.1.2", "FSR 3.1.5", ...).
	std::vector<std::string> QueryUpscalerVersions(ID3D12Device* a_device);
	// Version id for a provider name, 0 if not found / "Auto".
	std::uint64_t FindUpscalerVersionId(ID3D12Device* a_device, const std::string& a_name);
	// Name of the provider a created context is using.
	std::string ProviderName(ffx::Context& a_context);

	const char* ReturnCodeName(ffx::ReturnCode a_code);
}
