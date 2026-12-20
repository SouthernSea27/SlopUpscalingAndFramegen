// NVIDIA DLSS 5 Neural Rendering (NGX feature 18, nvngx_dlssnr.dll) on our own D3D12 device/list.
//
// Credit: the NGX bring-up (module probing, version gate, signed-runtime path proxy, parameter names and values,
// feature create/evaluate sequence) is ported from DynamicShaderFrameGen,
//   https://github.com/jatelop8/DynamicShaderFrameGen  src/NeuralRendering/Runtime.cpp
// which in turn ports Community Shaders / Open Shaders (YtzyFvra/skyrim-community-shaders, branch feature/dlssnr-vr,
// src/Features/Upscaling/NeuralRendering/Runtime.cpp). GPL-3.0-or-later.
//
// NGX is driven entirely through dynamically resolved exports (no nvsdk_ngx static libs are linked).
//
// Per frame (all recorded on a_params.list):
//   1. compute copy: colour (display) -> colourIn scratch, depth/motion (render-size region) -> exact render-size
//      scratch textures (NGX gets guide textures whose extent equals the guide extent, like the reference does).
//   2. NGX feature 18 evaluate: colourIn + depth + motion -> nrOut (all display / render size as described above).
//   3. compute blend: colour = lerp(colourIn, nrOut, intensity), written in place.
// NOTE for the caller: this binds its own compute root signature, PSO and shader-visible CBV/SRV/UAV heap on the
// list, and NGX may touch list state too; re-bind whatever the caller needs afterwards.

#include "NeuralRendering.h"

#include "Ffx.h"

#include <psapi.h>

#include <deque>

#include "nvsdk_ngx_defs.h"
#include "nvsdk_ngx_params.h"

namespace NeuralRendering
{
	namespace
	{
		constexpr wchar_t kRuntimeName[] = L"nvngx_dlssnr.dll";
		constexpr auto kFeatureDlssNr = static_cast<NVSDK_NGX_Feature>(18);

		using GetUnsignedValue = unsigned int(NVSDK_CONV*)();
		using InitD3D12Fn = NVSDK_NGX_Result(NVSDK_CONV*)(unsigned long long, const wchar_t*, ID3D12Device*, NVSDK_NGX_Version, const NVSDK_NGX_Parameter*);
		using ShutdownD3D12Fn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12Device*);
		using AllocateParametersFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter**);
		using DestroyParametersFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Parameter*);
		using CreateFeatureFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, NVSDK_NGX_Feature, NVSDK_NGX_Parameter*, NVSDK_NGX_Handle**);
		using EvaluateFeatureFn = NVSDK_NGX_Result(NVSDK_CONV*)(ID3D12GraphicsCommandList*, const NVSDK_NGX_Handle*, const NVSDK_NGX_Parameter*, PFN_NVSDK_NGX_ProgressCallback);
		using ReleaseFeatureFn = NVSDK_NGX_Result(NVSDK_CONV*)(NVSDK_NGX_Handle*);
		using GetModuleFileNameWFn = DWORD(WINAPI*)(HMODULE, LPWSTR, DWORD);

		// ---- signed-runtime path proxy (ported) ----
		// nvngx_dlssnr.dll validates its own load path at init: while NGX calls into it, its GetModuleFileNameW import
		// is redirected so it sees a proxy nvngx.dll beside it.
		GetModuleFileNameWFn g_origGetModuleFileNameW = nullptr;
		HMODULE g_callerModule = nullptr;
		std::wstring g_spoofedPath;

		DWORD WINAPI SpoofedGetModuleFileNameW(HMODULE a_module, LPWSTR a_name, DWORD a_size)
		{
			if (a_module == g_callerModule && a_name && a_size && !g_spoofedPath.empty()) {
				const DWORD length = static_cast<DWORD>(g_spoofedPath.size());
				const DWORD copy = std::min(length, a_size - 1);
				std::memcpy(a_name, g_spoofedPath.data(), copy * sizeof(wchar_t));
				a_name[copy] = L'\0';
				return copy < length ? a_size : length;
			}
			return g_origGetModuleFileNameW ? g_origGetModuleFileNameW(a_module, a_name, a_size) : 0;
		}

		class PathScope
		{
		public:
			PathScope(HMODULE a_runtime, const std::filesystem::path& a_ngxPath)
			{
				if (!a_runtime)
					return;
				GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					reinterpret_cast<LPCWSTR>(&SpoofedGetModuleFileNameW), &g_callerModule);
				g_spoofedPath = a_ngxPath.wstring();

				auto* base = reinterpret_cast<std::byte*>(a_runtime);
				auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
				if (dos->e_magic != IMAGE_DOS_SIGNATURE)
					return;
				auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
				if (nt->Signature != IMAGE_NT_SIGNATURE)
					return;
				const auto& imports = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
				if (!imports.VirtualAddress)
					return;
				auto* desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + imports.VirtualAddress);
				for (; desc->Name; ++desc) {
					if (!desc->OriginalFirstThunk)
						continue;
					auto* names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->OriginalFirstThunk);
					auto* funcs = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);
					for (; names->u1.AddressOfData; ++names, ++funcs) {
						if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal))
							continue;
						auto* import = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
						if (std::strcmp(reinterpret_cast<const char*>(import->Name), "GetModuleFileNameW"))
							continue;
						slot_ = reinterpret_cast<void**>(&funcs->u1.Function);
						g_origGetModuleFileNameW = reinterpret_cast<GetModuleFileNameWFn>(*slot_);
						DWORD old = 0;
						if (VirtualProtect(slot_, sizeof(*slot_), PAGE_READWRITE, &old)) {
							*slot_ = reinterpret_cast<void*>(&SpoofedGetModuleFileNameW);
							DWORD ignored = 0;
							VirtualProtect(slot_, sizeof(*slot_), old, &ignored);
							FlushInstructionCache(GetCurrentProcess(), slot_, sizeof(*slot_));
							installed_ = true;
						}
						return;
					}
				}
			}

			~PathScope()
			{
				if (installed_ && slot_) {
					DWORD old = 0;
					if (VirtualProtect(slot_, sizeof(*slot_), PAGE_READWRITE, &old)) {
						*slot_ = reinterpret_cast<void*>(g_origGetModuleFileNameW);
						DWORD ignored = 0;
						VirtualProtect(slot_, sizeof(*slot_), old, &ignored);
						FlushInstructionCache(GetCurrentProcess(), slot_, sizeof(*slot_));
					}
				}
				g_spoofedPath.clear();
				g_callerModule = nullptr;
				g_origGetModuleFileNameW = nullptr;
			}

			PathScope(const PathScope&) = delete;
			PathScope& operator=(const PathScope&) = delete;
			bool Installed() const { return installed_; }

		private:
			void** slot_ = nullptr;
			bool installed_ = false;
		};

		// The NGX core module (nvngx.dll or its proxy) is whichever loaded module exports the parameter API.
		HMODULE FindNgxCoreModule()
		{
			std::array<HMODULE, 1024> modules{};
			DWORD needed = 0;
			if (!K32EnumProcessModules(GetCurrentProcess(), modules.data(), static_cast<DWORD>(sizeof(modules)), &needed))
				return nullptr;
			const std::size_t count = std::min<std::size_t>(modules.size(), needed / sizeof(HMODULE));
			for (std::size_t i = 0; i < count; ++i) {
				if (GetProcAddress(modules[i], "NVSDK_NGX_D3D12_AllocateParameters") &&
					GetProcAddress(modules[i], "NVSDK_NGX_D3D12_DestroyParameters"))
					return modules[i];
			}
			return nullptr;
		}

		// ---- embedded compute shader: copy / blend ----
		// mode 0: O = A                      (copy of the top-left dim region; used for colour, depth, motion)
		// mode 1: O = lerp(B, A, k)          (A = NR result, B = original colour; alpha from B)
		constexpr std::string_view kShader = R"(
cbuffer C : register(b0) { uint2 dim; float k; uint mode; };
Texture2D<float4> A : register(t0);
Texture2D<float4> B : register(t1);
RWTexture2D<float4> O : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	if (id.x >= dim.x || id.y >= dim.y)
		return;
	float4 a = A[id.xy];
	if (mode == 0) {
		O[id.xy] = a;
	} else {
		float4 b = B[id.xy];
		O[id.xy] = float4(lerp(b.rgb, a.rgb, k), b.a);
	}
}
)";

		constexpr std::uint32_t kFramesInFlight = 16;  // descriptor ring depth
		constexpr std::uint32_t kDispatchesPerFrame = 4;
		constexpr std::uint32_t kDescriptorsPerDispatch = 3;  // t0, t1, u0
		constexpr std::uint32_t kRetireFrames = 8;

		DXGI_FORMAT ViewFormat(DXGI_FORMAT a_format)
		{
			switch (a_format) {
			case DXGI_FORMAT_R32_TYPELESS:
				return DXGI_FORMAT_R32_FLOAT;
			case DXGI_FORMAT_R16G16_TYPELESS:
				return DXGI_FORMAT_R16G16_FLOAT;
			case DXGI_FORMAT_R16G16B16A16_TYPELESS:
				return DXGI_FORMAT_R16G16B16A16_FLOAT;
			default:
				return a_format;
			}
		}

		struct Scratch
		{
			winrt::com_ptr<ID3D12Resource> colorIn;  // display size, rest state NON_PIXEL_SHADER_RESOURCE
			winrt::com_ptr<ID3D12Resource> nrOut;    // display size, rest state UNORDERED_ACCESS
			winrt::com_ptr<ID3D12Resource> depth;    // render size R32_FLOAT, rest NON_PIXEL_SHADER_RESOURCE
			winrt::com_ptr<ID3D12Resource> motion;   // render size, rest NON_PIXEL_SHADER_RESOURCE
			std::uint32_t renderW = 0, renderH = 0, displayW = 0, displayH = 0;
			DXGI_FORMAT colorFormat = DXGI_FORMAT_UNKNOWN, motionFormat = DXGI_FORMAT_UNKNOWN;
		};

		struct Retired
		{
			Scratch scratch;
			std::uint64_t frame = 0;
		};

		struct State
		{
			// runtime
			HMODULE module = nullptr;
			std::filesystem::path path;
			std::string version;
			std::string status = "not initialised";
			unsigned int appId = 0, apiVersion = 0;
			ID3D12Device* device = nullptr;  // AddRef'd while NGX is initialised
			NVSDK_NGX_Parameter* params = nullptr;
			NVSDK_NGX_Handle* feature = nullptr;
			std::uint32_t featRenderW = 0, featRenderH = 0, featDisplayW = 0, featDisplayH = 0;
			bool ready = false;   // NGX initialised and shaders built
			bool failed = false;  // latched runtime failure until Shutdown/Init
			bool missing = false; // DLL not found / unsupported: do not re-probe on the same state

			// GPU helpers
			winrt::com_ptr<ID3D12RootSignature> rootSig;
			winrt::com_ptr<ID3D12PipelineState> pso;
			winrt::com_ptr<ID3D12DescriptorHeap> heap;
			UINT descriptorSize = 0;
			Scratch scratch;
			std::deque<Retired> retired;
			std::uint64_t frame = 0;
		};

		State g;

		std::filesystem::path FindRuntime()
		{
			wchar_t full[MAX_PATH]{};
			const DWORD n = GetFullPathNameW(Ffx::kDir, MAX_PATH, full, nullptr);
			const std::filesystem::path dir = n && n < MAX_PATH ? std::filesystem::path(full) : std::filesystem::path(Ffx::kDir);
			const auto candidate = dir / kRuntimeName;
			std::error_code ec;
			return std::filesystem::is_regular_file(candidate, ec) ? candidate : std::filesystem::path{};
		}

		bool ReadVersion(const std::filesystem::path& a_path, WORD (&a_v)[4])
		{
			DWORD handle = 0;
			const DWORD size = GetFileVersionInfoSizeW(a_path.c_str(), &handle);
			if (!size)
				return false;
			std::vector<std::uint8_t> data(size);
			VS_FIXEDFILEINFO* info = nullptr;
			UINT len = 0;
			if (!GetFileVersionInfoW(a_path.c_str(), 0, size, data.data()) ||
				!VerQueryValueW(data.data(), L"\\", reinterpret_cast<void**>(&info), &len) || !info)
				return false;
			a_v[0] = HIWORD(info->dwFileVersionMS);
			a_v[1] = LOWORD(info->dwFileVersionMS);
			a_v[2] = HIWORD(info->dwFileVersionLS);
			a_v[3] = LOWORD(info->dwFileVersionLS);
			return true;
		}

		void SetStatus(std::string a_text, bool a_log = true)
		{
			if (a_log && a_text != g.status)
				logger::info("[NR] {}", a_text);
			g.status = std::move(a_text);
		}

		bool BuildShaders(ID3D12Device* a_device)
		{
			D3D12_DESCRIPTOR_RANGE ranges[2]{};
			ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
			ranges[0].NumDescriptors = 2;
			ranges[0].BaseShaderRegister = 0;
			ranges[0].OffsetInDescriptorsFromTableStart = 0;
			ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
			ranges[1].NumDescriptors = 1;
			ranges[1].BaseShaderRegister = 0;
			ranges[1].OffsetInDescriptorsFromTableStart = 2;
			D3D12_ROOT_PARAMETER rp[2]{};
			rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
			rp[0].Constants.ShaderRegister = 0;
			rp[0].Constants.Num32BitValues = 4;
			rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
			rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
			rp[1].DescriptorTable.NumDescriptorRanges = 2;
			rp[1].DescriptorTable.pDescriptorRanges = ranges;
			rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
			D3D12_ROOT_SIGNATURE_DESC rsd{};
			rsd.NumParameters = 2;
			rsd.pParameters = rp;

			winrt::com_ptr<ID3DBlob> rsBlob, rsErr;
			if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1_0, rsBlob.put(), rsErr.put()))) {
				logger::error("[NR] Root signature serialisation failed");
				return false;
			}
			if (FAILED(a_device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(g.rootSig.put())))) {
				logger::error("[NR] CreateRootSignature failed");
				return false;
			}
			auto cs = Interop::Compile(kShader, "main", "cs_5_0", "NeuralRendering");
			if (!cs)
				return false;
			D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
			pd.pRootSignature = g.rootSig.get();
			pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
			if (FAILED(a_device->CreateComputePipelineState(&pd, IID_PPV_ARGS(g.pso.put())))) {
				logger::error("[NR] CreateComputePipelineState failed");
				return false;
			}
			D3D12_DESCRIPTOR_HEAP_DESC hd{};
			hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
			hd.NumDescriptors = kFramesInFlight * kDispatchesPerFrame * kDescriptorsPerDispatch;
			hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
			if (FAILED(a_device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(g.heap.put())))) {
				logger::error("[NR] CreateDescriptorHeap failed");
				return false;
			}
			g.descriptorSize = a_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
			return true;
		}

		winrt::com_ptr<ID3D12Resource> MakeTexture(ID3D12Device* a_device, std::uint32_t a_w, std::uint32_t a_h, DXGI_FORMAT a_format,
			D3D12_RESOURCE_STATES a_state, const wchar_t* a_name)
		{
			D3D12_HEAP_PROPERTIES hp{};
			hp.Type = D3D12_HEAP_TYPE_DEFAULT;
			D3D12_RESOURCE_DESC rd{};
			rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
			rd.Width = a_w;
			rd.Height = a_h;
			rd.DepthOrArraySize = 1;
			rd.MipLevels = 1;
			rd.Format = a_format;
			rd.SampleDesc.Count = 1;
			rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
			rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
			winrt::com_ptr<ID3D12Resource> res;
			if (FAILED(a_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, a_state, nullptr, IID_PPV_ARGS(res.put()))))
				return nullptr;
			res->SetName(a_name);
			return res;
		}

		bool EnsureScratch(const Backends::UpscaleParams& a_p, DXGI_FORMAT a_colorFormat, DXGI_FORMAT a_motionFormat)
		{
			auto& s = g.scratch;
			if (s.colorIn && s.renderW == a_p.renderWidth && s.renderH == a_p.renderHeight && s.displayW == a_p.displayWidth &&
				s.displayH == a_p.displayHeight && s.colorFormat == a_colorFormat && s.motionFormat == a_motionFormat)
				return true;

			if (s.colorIn)
				g.retired.push_back({ std::move(s), g.frame });  // GPU may still use it for a few frames
			Scratch n;
			n.renderW = a_p.renderWidth;
			n.renderH = a_p.renderHeight;
			n.displayW = a_p.displayWidth;
			n.displayH = a_p.displayHeight;
			n.colorFormat = a_colorFormat;
			n.motionFormat = a_motionFormat;
			constexpr auto srv = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			n.colorIn = MakeTexture(g.device, n.displayW, n.displayH, a_colorFormat, srv, L"NR colorIn");
			n.nrOut = MakeTexture(g.device, n.displayW, n.displayH, a_colorFormat, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, L"NR out");
			n.depth = MakeTexture(g.device, n.renderW, n.renderH, DXGI_FORMAT_R32_FLOAT, srv, L"NR depth");
			n.motion = MakeTexture(g.device, n.renderW, n.renderH, a_motionFormat, srv, L"NR motion");
			if (!n.colorIn || !n.nrOut || !n.depth || !n.motion) {
				logger::error("[NR] Scratch texture creation failed ({}x{} -> {}x{})", n.renderW, n.renderH, n.displayW, n.displayH);
				s = {};
				return false;
			}
			s = std::move(n);
			logger::info("[NR] Scratch textures {}x{} guides, {}x{} colour", s.renderW, s.renderH, s.displayW, s.displayH);
			return true;
		}

		void Barrier(ID3D12GraphicsCommandList* a_list, std::initializer_list<std::pair<ID3D12Resource*, std::pair<D3D12_RESOURCE_STATES, D3D12_RESOURCE_STATES>>> a_items)
		{
			std::vector<D3D12_RESOURCE_BARRIER> b;
			for (auto& [res, st] : a_items) {
				D3D12_RESOURCE_BARRIER x{};
				x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
				x.Transition.pResource = res;
				x.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
				x.Transition.StateBefore = st.first;
				x.Transition.StateAfter = st.second;
				b.push_back(x);
			}
			a_list->ResourceBarrier(static_cast<UINT>(b.size()), b.data());
		}

		struct Recorder
		{
			ID3D12GraphicsCommandList* list;
			std::uint32_t slotBase;  // first descriptor of this frame's slice
			std::uint32_t used = 0;

			void Bind() const
			{
				ID3D12DescriptorHeap* heaps[] = { g.heap.get() };
				list->SetDescriptorHeaps(1, heaps);
				list->SetComputeRootSignature(g.rootSig.get());
				list->SetPipelineState(g.pso.get());
			}

			// mode 0: o = a (b ignored); mode 1: o = lerp(b, a, k).
			void Dispatch(std::uint32_t a_mode, ID3D12Resource* a_a, ID3D12Resource* a_b, ID3D12Resource* a_o, std::uint32_t a_w, std::uint32_t a_h, float a_k)
			{
				const std::uint32_t first = slotBase + used * kDescriptorsPerDispatch;
				++used;
				auto cpu = g.heap->GetCPUDescriptorHandleForHeapStart();
				cpu.ptr += static_cast<SIZE_T>(first) * g.descriptorSize;
				auto gpu = g.heap->GetGPUDescriptorHandleForHeapStart();
				gpu.ptr += static_cast<UINT64>(first) * g.descriptorSize;

				auto makeSrv = [&](ID3D12Resource* a_res, D3D12_CPU_DESCRIPTOR_HANDLE a_h2) {
					D3D12_SHADER_RESOURCE_VIEW_DESC d{};
					d.Format = ViewFormat(a_res->GetDesc().Format);
					d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
					d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
					d.Texture2D.MipLevels = 1;
					g.device->CreateShaderResourceView(a_res, &d, a_h2);
				};
				makeSrv(a_a, cpu);
				cpu.ptr += g.descriptorSize;
				makeSrv(a_b ? a_b : a_a, cpu);
				cpu.ptr += g.descriptorSize;
				D3D12_UNORDERED_ACCESS_VIEW_DESC u{};
				u.Format = ViewFormat(a_o->GetDesc().Format);
				u.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
				g.device->CreateUnorderedAccessView(a_o, nullptr, &u, cpu);

				const std::uint32_t constants[4] = { a_w, a_h, std::bit_cast<std::uint32_t>(a_k), a_mode };
				list->SetComputeRoot32BitConstants(0, 4, constants, 0);
				list->SetComputeRootDescriptorTable(1, gpu);
				list->Dispatch((a_w + 7) / 8, (a_h + 7) / 8, 1);
			}
		};

		void ReleaseFeature_()
		{
			if (g.feature && g.module) {
				if (auto release = reinterpret_cast<ReleaseFeatureFn>(GetProcAddress(g.module, "NVSDK_NGX_D3D12_ReleaseFeature"))) {
					PathScope scope(g.module, g.path.parent_path() / L"nvngx.dll");
					release(g.feature);
				}
			}
			g.feature = nullptr;
			g.featRenderW = g.featRenderH = g.featDisplayW = g.featDisplayH = 0;
		}

		void ShutdownAll()
		{
			ReleaseFeature_();
			if (g.module && g.device) {
				if (g.params) {
					if (HMODULE core = FindNgxCoreModule()) {
						if (auto destroy = reinterpret_cast<DestroyParametersFn>(GetProcAddress(core, "NVSDK_NGX_D3D12_DestroyParameters")))
							destroy(g.params);
					}
				}
				if (auto shutdown = reinterpret_cast<ShutdownD3D12Fn>(GetProcAddress(g.module, "NVSDK_NGX_D3D12_Shutdown1"))) {
					PathScope scope(g.module, g.path.parent_path() / L"nvngx.dll");
					shutdown(g.device);
				}
			}
			g.params = nullptr;
			if (g.device) {
				g.device->Release();
				g.device = nullptr;
			}
			if (g.module) {
				FreeLibrary(g.module);
				g.module = nullptr;
			}
			g.scratch = {};
			g.retired.clear();
			g.rootSig = nullptr;
			g.pso = nullptr;
			g.heap = nullptr;
			g.ready = g.failed = g.missing = false;
			g.path.clear();
			g.version.clear();
			g.appId = g.apiVersion = 0;
			g.status = "not initialised";
		}
	}

	bool Init(ID3D12Device* a_device)
	{
		if (!a_device)
			return false;
		if (g.ready && g.device == a_device)
			return !g.failed;
		if (g.module || g.device)
			ShutdownAll();

		g.path = FindRuntime();
		if (g.path.empty()) {
			g.missing = true;
			SetStatus("nvngx_dlssnr.dll not found");
			return false;
		}
		WORD v[4]{};
		if (!ReadVersion(g.path, v)) {
			g.missing = true;
			SetStatus("nvngx_dlssnr.dll has no version resource");
			return false;
		}
		g.version = std::format("{}.{}.{}.{}", v[0], v[1], v[2], v[3]);
		// Version gate: only the 310.8.x / 310.9.x runtimes are known to expose feature 18 with these parameters.
		if (v[0] != 310 || (v[1] != 8 && v[1] != 9)) {
			g.missing = true;
			SetStatus(std::format("unsupported nvngx_dlssnr.dll {} (need 310.8.x or 310.9.x)", g.version));
			return false;
		}

		g.module = LoadLibraryExW(g.path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (!g.module) {
			SetStatus(std::format("nvngx_dlssnr.dll {} failed to load (error {})", g.version, GetLastError()));
			g.path.clear();
			return false;
		}
		for (const char* name : { "NVSDK_NGX_D3D12_Init_Ext", "NVSDK_NGX_D3D12_CreateFeature", "NVSDK_NGX_D3D12_EvaluateFeature",
				 "NVSDK_NGX_D3D12_ReleaseFeature", "NVSDK_NGX_D3D12_Shutdown1" }) {
			if (!GetProcAddress(g.module, name)) {
				const std::string text = std::format("nvngx_dlssnr.dll {} is missing export {}", g.version, name);
				ShutdownAll();
				SetStatus(text);
				return false;
			}
		}
		auto getAppId = reinterpret_cast<GetUnsignedValue>(GetProcAddress(g.module, "NVSDK_NGX_GetApplicationId"));
		auto getApi = reinterpret_cast<GetUnsignedValue>(GetProcAddress(g.module, "NVSDK_NGX_GetAPIVersion"));
		if (!getAppId || !getApi) {
			ShutdownAll();
			SetStatus("nvngx_dlssnr.dll identity exports missing");
			return false;
		}
		g.appId = getAppId();
		g.apiVersion = getApi();
		const std::string version = g.version;

		wchar_t temp[MAX_PATH]{};
		GetTempPathW(MAX_PATH, temp);
		const auto dataPath = std::filesystem::path(temp) / L"FSR4Standalone-NGX";
		std::error_code ec;
		std::filesystem::create_directories(dataPath, ec);

		{
			PathScope scope(g.module, g.path.parent_path() / L"nvngx.dll");
			if (!scope.Installed()) {
				ShutdownAll();
				SetStatus("failed to install the signed-runtime path proxy");
				return false;
			}
			auto init = reinterpret_cast<InitD3D12Fn>(GetProcAddress(g.module, "NVSDK_NGX_D3D12_Init_Ext"));
			const auto r = init(g.appId, dataPath.c_str(), a_device, static_cast<NVSDK_NGX_Version>(g.apiVersion), nullptr);
			if (r != NVSDK_NGX_Result_Success) {
				ShutdownAll();
				SetStatus(std::format("NGX init failed 0x{:08X} (no NVIDIA NGX / DLSS layer on this GPU?)", static_cast<std::uint32_t>(r)));
				return false;
			}
		}
		g.device = a_device;
		g.device->AddRef();

		HMODULE core = FindNgxCoreModule();
		auto allocate = core ? reinterpret_cast<AllocateParametersFn>(GetProcAddress(core, "NVSDK_NGX_D3D12_AllocateParameters")) : nullptr;
		NVSDK_NGX_Parameter* params = nullptr;
		if (!allocate || allocate(&params) != NVSDK_NGX_Result_Success || !params) {
			ShutdownAll();
			SetStatus("NGX parameter allocation failed");
			return false;
		}
		g.params = params;

		if (!BuildShaders(a_device)) {
			ShutdownAll();
			SetStatus("shader setup failed");
			return false;
		}
		g.version = version;
		g.ready = true;
		SetStatus(std::format("ready ({})", g.version));
		logger::info("[NR] nvngx_dlssnr.dll {} appId=0x{:08X} api=0x{:X}", g.version, g.appId, g.apiVersion);
		return true;
	}

	bool Available() { return g.ready && !g.failed; }

	std::string StatusText() { return g.status; }

	bool Apply(const Backends::UpscaleParams& a_p, ID3D12Resource* a_color, const Tuning& a_tuning)
	{
		if (!Available() || !a_p.list || !a_color || !a_p.depth || !a_p.motion || !a_p.renderWidth || !a_p.renderHeight ||
			!a_p.displayWidth || !a_p.displayHeight)
			return false;
		const float intensity = std::clamp(a_tuning.intensity, 0.0f, 1.0f);
		if (intensity <= 0.0f)
			return true;  // nothing to blend in

		++g.frame;
		while (!g.retired.empty() && g.frame - g.retired.front().frame > kRetireFrames)
			g.retired.pop_front();

		const auto colorDesc = a_color->GetDesc();
		const DXGI_FORMAT colorFormat = ViewFormat(colorDesc.Format);
		const DXGI_FORMAT motionFormat = ViewFormat(a_p.motion->GetDesc().Format);
		if (!EnsureScratch(a_p, colorFormat, motionFormat)) {
			g.failed = true;
			SetStatus("failed: scratch texture creation");
			return false;
		}
		auto& s = g.scratch;
		auto* list = a_p.list;

		const std::uint32_t renderW = a_p.renderWidth, renderH = a_p.renderHeight;
		const std::uint32_t dispW = a_p.displayWidth, dispH = a_p.displayHeight;

		PathScope scope(g.module, g.path.parent_path() / L"nvngx.dll");
		if (!scope.Installed())
			return false;

		// ---- feature (re)creation for this render/display size ----
		bool reset = a_p.reset;
		if (g.feature && (g.featRenderW != renderW || g.featRenderH != renderH || g.featDisplayW != dispW || g.featDisplayH != dispH))
			ReleaseFeature_();
		if (!g.feature) {
			auto create = reinterpret_cast<CreateFeatureFn>(GetProcAddress(g.module, "NVSDK_NGX_D3D12_CreateFeature"));
			auto* p = g.params;
			p->Reset();
			// Width/Height = colour (output) extent, Scale = output/input: the values the reference uses with
			// low-resolution depth/motion guides and a full-size colour.
			const float scale = static_cast<float>(dispW) / static_cast<float>(renderW);
			p->Set("Width", dispW);
			p->Set("Height", dispH);
			p->Set("OutWidth", dispW);
			p->Set("OutHeight", dispH);
			p->Set("DLSSNR.Width", dispW);
			p->Set("DLSSNR.Height", dispH);
			p->Set("DLSSNR.InputWidth", renderW);
			p->Set("DLSSNR.InputHeight", renderH);
			p->Set("DLSSNR.OutputWidth", dispW);
			p->Set("DLSSNR.OutputHeight", dispH);
			p->Set("DLSSNR.Output.Width", dispW);
			p->Set("DLSSNR.Output.Height", dispH);
			p->Set("DLSSNR.Scale", scale);
			p->Set("DLSSNR.Upscaling", 1u);
			p->Set("DLSSNR.ScalingRatio", scale);
			p->Set("DLSSNR.Hint.Render.Preset", 0u);
			NVSDK_NGX_Handle* handle = nullptr;
			const auto r = create(list, kFeatureDlssNr, p, &handle);
			if (r != NVSDK_NGX_Result_Success || !handle) {
				g.failed = true;
				SetStatus(std::format("failed: feature 18 create 0x{:08X}", static_cast<std::uint32_t>(r)));
				logger::error("[NR] {}", g.status);
				return false;
			}
			g.feature = handle;
			g.featRenderW = renderW;
			g.featRenderH = renderH;
			g.featDisplayW = dispW;
			g.featDisplayH = dispH;
			reset = true;
			logger::info("[NR] Feature 18 created: guides {}x{}, colour/output {}x{}, scale {:.3f}", renderW, renderH, dispW, dispH, scale);
		}

		constexpr auto UAV = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
		constexpr auto SRV = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

		Recorder rec{ list, static_cast<std::uint32_t>(g.frame % kFramesInFlight) * kDispatchesPerFrame * kDescriptorsPerDispatch };

		// ---- 1. gather inputs ----
		// colour is in UAV state: read it as an SRV for the copy. depth/motion are already NON_PIXEL_SHADER_RESOURCE.
		Barrier(list, { { a_color, { UAV, SRV } }, { s.colorIn.get(), { SRV, UAV } }, { s.depth.get(), { SRV, UAV } }, { s.motion.get(), { SRV, UAV } } });
		rec.Bind();
		rec.Dispatch(0, a_color, nullptr, s.colorIn.get(), dispW, dispH, 0.0f);
		rec.Dispatch(0, a_p.depth, nullptr, s.depth.get(), renderW, renderH, 0.0f);
		rec.Dispatch(0, a_p.motion, nullptr, s.motion.get(), renderW, renderH, 0.0f);
		Barrier(list, { { s.colorIn.get(), { UAV, SRV } }, { s.depth.get(), { UAV, SRV } }, { s.motion.get(), { UAV, SRV } } });

		// ---- 2. NGX evaluate (nrOut already UAV) ----
		auto* p = g.params;
		p->Reset();
		p->Set("DLSSNR.Color", s.colorIn.get());
		p->Set("DLSSNR.Depth", s.depth.get());
		p->Set("DLSSNR.MVec", s.motion.get());
		p->Set("DLSSNR.Output", s.nrOut.get());
		p->Set("DLSSNR.ColorSubrectBaseX", 0u);
		p->Set("DLSSNR.ColorSubrectBaseY", 0u);
		p->Set("DLSSNR.ColorSubrectWidth", dispW);
		p->Set("DLSSNR.ColorSubrectHeight", dispH);
		p->Set("DLSSNR.DepthSubrectBaseX", 0u);
		p->Set("DLSSNR.DepthSubrectBaseY", 0u);
		p->Set("DLSSNR.DepthSubrectWidth", renderW);
		p->Set("DLSSNR.DepthSubrectHeight", renderH);
		p->Set("DLSSNR.MVecSubrectBaseX", 0u);
		p->Set("DLSSNR.MVecSubrectBaseY", 0u);
		p->Set("DLSSNR.MVecSubrectWidth", renderW);
		p->Set("DLSSNR.MVecSubrectHeight", renderH);
		p->Set("DLSSNR.OutputSubrectBaseX", 0u);
		p->Set("DLSSNR.OutputSubrectBaseY", 0u);
		p->Set("DLSSNR.OutputSubrectWidth", dispW);
		p->Set("DLSSNR.OutputSubrectHeight", dispH);
		// Motion vectors are UV-space (fraction of the render extent); NGX wants pixels of the guide extent.
		p->Set("DLSSNR.MVecScaleX", static_cast<float>(renderW));
		p->Set("DLSSNR.MVecScaleY", static_cast<float>(renderH));
		p->Set("DLSSNR.DepthInverted", 0u);  // depth is standard-Z
		p->Set("DLSSNR.Enabled", 1u);
		p->Set("DLSSNR.Reset", reset ? 1u : 0u);
		// The intensity slider is applied by our own blend, so NGX always renders at full strength. The remaining
		// NGX knobs use the reference defaults.
		p->Set("DLSSNR.Intensity", 1.0f);
		p->Set("DLSSNR.LocalToneStrength", 0.75f);
		p->Set("DLSSNR.LocalStructureStrength", 0.9f);
		p->Set("DLSSNR.SkinStructureStrength", 0.9f);
		p->Set("DLSSNR.UseAutoMask", 1u);
		p->Set("DLSSNR.Style", 3u);
		p->Set("DLSSNR.UICorrection", 0u);

		auto evaluate = reinterpret_cast<EvaluateFeatureFn>(GetProcAddress(g.module, "NVSDK_NGX_D3D12_EvaluateFeature"));
		const auto r = evaluate(list, g.feature, p, nullptr);
		if (r != NVSDK_NGX_Result_Success) {
			// colour was never written; hand it back in UAV state and stop trying.
			Barrier(list, { { a_color, { SRV, UAV } } });
			g.failed = true;
			SetStatus(std::format("failed: feature 18 evaluate 0x{:08X}", static_cast<std::uint32_t>(r)));
			logger::error("[NR] {}", g.status);
			return false;
		}

		// ---- 3. blend back into colour ----
		Barrier(list, { { a_color, { SRV, UAV } }, { s.nrOut.get(), { UAV, SRV } } });
		rec.Bind();  // NGX may have changed the bound pipeline/heaps
		rec.Dispatch(1, s.nrOut.get(), s.colorIn.get(), a_color, dispW, dispH, intensity);
		Barrier(list, { { s.nrOut.get(), { SRV, UAV } } });
		return true;
	}

	void Shutdown()
	{
		ShutdownAll();
	}
}
