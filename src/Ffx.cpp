#include "Ffx.h"

namespace Ffx
{
	namespace
	{
		bool loaded = false;
		bool frameGeneration = false;

		HMODULE LoadFromPluginDir(const wchar_t* a_name)
		{
			const std::wstring path = std::wstring(kDir) + a_name;
			HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (!module)
				logger::warn("[FFX] Could not load {} (error {})", stl::utf16_to_utf8(path).value_or("?"), GetLastError());
			return module;
		}

		void LogFileVersion(const wchar_t* a_name)
		{
			const std::wstring path = std::wstring(kDir) + a_name;
			DWORD handle = 0;
			const DWORD size = GetFileVersionInfoSizeW(path.c_str(), &handle);
			if (!size)
				return;
			std::vector<std::uint8_t> data(size);
			VS_FIXEDFILEINFO* info = nullptr;
			UINT len = 0;
			if (GetFileVersionInfoW(path.c_str(), 0, size, data.data()) && VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) && info) {
				logger::info("[FFX] {} {}.{}.{}.{}", stl::utf16_to_utf8(a_name).value_or("?"),
					HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS), HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
			}
		}
	}

	bool Load()
	{
		if (loaded)
			return true;

		// Providers first, so the loader binds to these copies (same module name) rather than
		// searching the game folder.
		const bool upscaler = LoadFromPluginDir(L"amd_fidelityfx_upscaler_dx12.dll") != nullptr;
		frameGeneration = LoadFromPluginDir(L"amd_fidelityfx_framegeneration_dx12.dll") != nullptr;
		loaded = LoadFromPluginDir(L"amd_fidelityfx_loader_dx12.dll") != nullptr;

		for (auto name : { L"amd_fidelityfx_loader_dx12.dll", L"amd_fidelityfx_upscaler_dx12.dll", L"amd_fidelityfx_framegeneration_dx12.dll" })
			LogFileVersion(name);

		if (!loaded) {
			logger::error("[FFX] amd_fidelityfx_loader_dx12.dll missing; upscaling and frame generation are disabled");
			frameGeneration = false;
		} else if (!upscaler) {
			logger::warn("[FFX] Upscaler DLL missing; upscaling disabled");
		}
		return loaded;
	}

	bool IsLoaded() { return loaded; }
	bool HasFrameGeneration() { return loaded && frameGeneration; }

	namespace
	{
		struct VersionList
		{
			std::vector<std::uint64_t> ids;
			std::vector<std::string> names;
		};

		VersionList Enumerate(ID3D12Device* a_device)
		{
			VersionList list;
			if (!loaded || !a_device)
				return list;

			uint64_t count = 0;
			ffxQueryDescGetVersions query{};
			query.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
			query.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
			query.device = a_device;
			query.outputCount = &count;
			if (ffxQuery(nullptr, &query.header) != FFX_API_RETURN_OK || count == 0)
				return list;

			list.ids.resize(count);
			std::vector<const char*> names(count, nullptr);
			query.versionIds = list.ids.data();
			query.versionNames = names.data();
			if (ffxQuery(nullptr, &query.header) != FFX_API_RETURN_OK)
				return {};

			list.ids.resize(count);
			for (uint64_t i = 0; i < count; ++i)
				list.names.emplace_back(names[i] ? names[i] : "unknown");
			return list;
		}
	}

	std::vector<std::string> QueryUpscalerVersions(ID3D12Device* a_device)
	{
		return Enumerate(a_device).names;
	}

	std::uint64_t FindUpscalerVersionId(ID3D12Device* a_device, const std::string& a_name)
	{
		if (a_name.empty() || a_name == "Auto")
			return 0;
		const auto list = Enumerate(a_device);
		// "FSR 3" / "FSR 4": the newest provider with that major version.
		if (a_name == "FSR 3" || a_name == "FSR 4") {
			const int major = a_name.back() - '0';
			std::uint64_t best = 0;
			std::array<int, 3> bestVer{ -1, -1, -1 };
			for (std::size_t i = 0; i < list.names.size(); ++i) {
				std::array<int, 3> v{ -1, 0, 0 };
				const auto& n = list.names[i];
				const auto pos = n.find_first_of("0123456789");
				if (pos == std::string::npos)
					continue;
				std::sscanf(n.c_str() + pos, "%d.%d.%d", &v[0], &v[1], &v[2]);
				if (v[0] == major && v > bestVer) {
					bestVer = v;
					best = list.ids[i];
				}
			}
			if (!best)
				logger::warn("[FFX] No FSR {}.x provider for this GPU; using the default", major);
			return best;
		}
		for (std::size_t i = 0; i < list.names.size(); ++i)
			if (list.names[i] == a_name)
				return list.ids[i];
		return 0;
	}

	std::string ProviderName(ffx::Context& a_context)
	{
		ffxQueryGetProviderVersion query{};
		query.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
		if (a_context && ffxQuery(&a_context, &query.header) == FFX_API_RETURN_OK && query.versionName)
			return query.versionName;
		return "unknown";
	}

	const char* ReturnCodeName(ffx::ReturnCode a_code)
	{
		switch (static_cast<std::uint32_t>(a_code)) {
		case FFX_API_RETURN_OK: return "ok";
		case FFX_API_RETURN_ERROR: return "error";
		case FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE: return "unknown desc type";
		case FFX_API_RETURN_ERROR_RUNTIME_ERROR: return "runtime error";
		case FFX_API_RETURN_NO_PROVIDER: return "no provider";
		case FFX_API_RETURN_ERROR_MEMORY: return "out of memory";
		case FFX_API_RETURN_ERROR_PARAMETER: return "bad parameter";
		case FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE: return "provider too old";
		default: return "other";
		}
	}
}
