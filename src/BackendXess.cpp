// Intel backends: XeSS-SR upscaling (libxess.dll) and XeSS-FG frame generation (libxess_fg.dll)
// with the mandatory XeLL latency library (libxell.dll). All three DLLs live in
// Data\SKSE\Plugins\FSR4Standalone\xess\ .
//
// Linking strategy: NO import libraries. The SDK headers are used for types/prototypes only; every
// entry point is resolved with GetProcAddress after the DLLs were loaded by full path
// (LoadLibraryExW + LOAD_WITH_ALTERED_SEARCH_PATH). Reasons: no /DELAYLOAD list to keep in sync,
// no loader failure at plugin load when the DLLs are absent (the factories just return null), and
// libxess_fg.dll's own dependencies resolve next to it. extern/xess/lib/*.lib are therefore not needed.
//
// Headers are included without dllimport side effects: xess.h / xefg_swapchain.h define their API
// macros empty (XESS_SHARED_LIB is not defined), xell.h marks its functions dllimport, but we only
// ever take decltype(&fn) of them, never reference the symbols, so nothing is imported by the linker.

#include "Backends.h"
#include "Config.h"
#include "Interop.h"

#include "xess/xess_d3d12.h"
#include "xess_fg/xefg_swapchain_d3d12.h"
#include "xell/xell_d3d12.h"

namespace Backends
{
	namespace
	{
		inline constexpr auto kXessDir = L"Data\\SKSE\\Plugins\\FSR4Standalone\\xess\\";

		HMODULE LoadXessModule(const wchar_t* a_name)
		{
			const std::wstring path = std::wstring(kXessDir) + a_name;
			HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (!module)
				logger::warn("[XeSS] Could not load {} (error {})", stl::utf16_to_utf8(path).value_or("?"), GetLastError());
			return module;
		}

		template <class F>
		bool Resolve(HMODULE a_module, const char* a_name, F& a_out)
		{
			a_out = reinterpret_cast<F>(GetProcAddress(a_module, a_name));
			if (!a_out)
				logger::warn("[XeSS] Missing export {}", a_name);
			return a_out != nullptr;
		}

#define XE_RESOLVE(module, member, fn) ok &= Resolve(module, #fn, member.fn)
#define XE_FN(fn) decltype(&fn) fn = nullptr

		// ------------------------------------------------------------------------------------
		// XeSS-SR entry points
		// ------------------------------------------------------------------------------------
		struct SrApi
		{
			XE_FN(xessGetVersion);
			XE_FN(xessD3D12CreateContext);
			XE_FN(xessD3D12Init);
			XE_FN(xessD3D12Execute);
			XE_FN(xessDestroyContext);
			XE_FN(xessGetOptimalInputResolution);
			XE_FN(xessSetJitterScale);
			XE_FN(xessSetVelocityScale);
			XE_FN(xessSetExposureMultiplier);
			XE_FN(xessSetLoggingCallback);
			XE_FN(xessIsOptimalDriver);
		};

		SrApi& Sr()
		{
			static SrApi api;
			return api;
		}

		bool LoadSr()
		{
			static int state = 0;  // 0 untried, 1 ok, -1 failed
			if (state != 0)
				return state > 0;
			state = -1;
			const HMODULE module = LoadXessModule(L"libxess.dll");
			if (!module)
				return false;
			auto& a = Sr();
			bool ok = true;
			XE_RESOLVE(module, a, xessGetVersion);
			XE_RESOLVE(module, a, xessD3D12CreateContext);
			XE_RESOLVE(module, a, xessD3D12Init);
			XE_RESOLVE(module, a, xessD3D12Execute);
			XE_RESOLVE(module, a, xessDestroyContext);
			XE_RESOLVE(module, a, xessGetOptimalInputResolution);
			XE_RESOLVE(module, a, xessSetJitterScale);
			XE_RESOLVE(module, a, xessSetVelocityScale);
			XE_RESOLVE(module, a, xessSetExposureMultiplier);
			XE_RESOLVE(module, a, xessSetLoggingCallback);
			XE_RESOLVE(module, a, xessIsOptimalDriver);
			if (ok)
				state = 1;
			return ok;
		}

		void XessLog(const char* a_message, xess_logging_level_t a_level)
		{
			switch (a_level) {
			case XESS_LOGGING_LEVEL_ERROR: logger::error("[XeSS] {}", a_message); break;
			case XESS_LOGGING_LEVEL_WARNING: logger::warn("[XeSS] {}", a_message); break;
			default: logger::info("[XeSS] {}", a_message); break;
			}
		}

		// ------------------------------------------------------------------------------------
		// XeSS-SR upscaler
		//
		// Conventions (see Backends.h for ours):
		//  * Jitter. Backends.h: FSR convention, jitterOffset in render pixels, which the core applies as
		//        proj[2][0] += 2*jx/renderW;  proj[2][1] -= 2*jy/renderH      (row-vector, row-major)
		//    XeSS-SR guide, "Jitter": exactly the same shear
		//        ProjectionMatrix[2][0] += Jx * 2.0f / InputWidth;  ProjectionMatrix[2][1] -= Jy * 2.0f / InputHeight;
		//    so (Jx, Jy) = (jitterX, jitterY) unchanged, jitter scale 1. The kJitterSign constants exist only as
		//    the single place to flip an axis if in-game testing shows a sub-pixel shimmer on a static scene
		//    (the guide's own suggested debugging step: +1/-1 jitter scale).
		//  * Motion vectors. Ours: UV space of the render-size image, pointing from the current pixel to
		//    its previous position (previous = current + mv), same as FSR. XeSS (no NDC flag, low-res MVs):
		//    pixels of the input image, "motion from the current frame to the previous frame", unjittered.
		//    pixels = uv * renderSize, so velocity scale = (renderW, renderH), re-set whenever the render
		//    size changes. kMotionSign* likewise only for axis debugging.
		//  * Depth is R32_FLOAT, standard (not inverted) -> no XESS_INIT_FLAG_INVERTED_DEPTH. Low-res MVs +
		//    depth are used (no HIGH_RES_MV): XeSS dilates/upsamples the MVs itself.
		//  * Colour is linear HDR (not LDR) -> no LDR flag. We have no exposure value, so, like the FSR
		//    backend, auto-exposure is enabled (XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE); exposureScale is 1.
		//  * Dynamic resolution: the context is created once per display size with the widest preset,
		//    ULTRA_PERFORMANCE (guide: dynamic range 1.0x - 3.0x), and the actual render size is passed in
		//    inputWidth/inputHeight on every execute. Our Quality presets (render size per preset) are
		//    all inside that range as long as the ratio is <= 3x. All inputs are read from the top-left
		//    corner of the display-size textures (bases (0,0)), which is exactly where the core puts them.
		//  * The responsive pixel mask (UpscaleParams::reactive) is not used (documented as optional).
		//  * Sharpness: XeSS has none built in, so when p.sharpness > 0 we run a lightweight 5-tap RCAS
		//    compute pass from an internal scratch texture into p.output (HDR- and LDR-safe).
		//  * XeSS records its own SetDescriptorHeaps / root signatures into the command list: bound
		//    descriptor heaps of the list are NOT preserved across the call.
		// ------------------------------------------------------------------------------------
		constexpr float kJitterSignX = 1.0f;
		constexpr float kJitterSignY = 1.0f;
		constexpr float kMotionSignX = 1.0f;
		constexpr float kMotionSignY = 1.0f;
		constexpr UINT kSharpenRing = 8;

		constexpr std::string_view kRcasShader = R"(
cbuffer Params : register(b0)
{
	uint width;
	uint height;
	float sharpness;
	uint isLdr;
};
Texture2D<float4> srcTex : register(t0);
RWTexture2D<float4> dstTex : register(u0);

[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID)
{
	if (dtid.x >= width || dtid.y >= height)
		return;
	int2 p = int2(dtid.xy);
	int2 lim = int2(width - 1, height - 1);
	float4 c4 = srcTex.Load(int3(p, 0));
	float3 e = c4.rgb;
	float3 b = srcTex.Load(int3(clamp(p + int2(0, -1), int2(0, 0), lim), 0)).rgb;
	float3 d = srcTex.Load(int3(clamp(p + int2(-1, 0), int2(0, 0), lim), 0)).rgb;
	float3 f = srcTex.Load(int3(clamp(p + int2(1, 0), int2(0, 0), lim), 0)).rgb;
	float3 h = srcTex.Load(int3(clamp(p + int2(0, 1), int2(0, 0), lim), 0)).rgb;

	float3 eb = isLdr ? saturate(e) : (max(e, 0.0) / (1.0 + max(e, 0.0)));
	float3 bb = isLdr ? saturate(b) : (max(b, 0.0) / (1.0 + max(b, 0.0)));
	float3 db = isLdr ? saturate(d) : (max(d, 0.0) / (1.0 + max(d, 0.0)));
	float3 fb = isLdr ? saturate(f) : (max(f, 0.0) / (1.0 + max(f, 0.0)));
	float3 hb = isLdr ? saturate(h) : (max(h, 0.0) / (1.0 + max(h, 0.0)));

	float bL = dot(bb, float3(0.25, 0.5, 0.25));
	float dL = dot(db, float3(0.25, 0.5, 0.25));
	float eL = dot(eb, float3(0.25, 0.5, 0.25));
	float fL = dot(fb, float3(0.25, 0.5, 0.25));
	float hL = dot(hb, float3(0.25, 0.5, 0.25));

	float3 mn4 = min(min(bb, db), min(fb, hb));
	float3 mx4 = max(max(bb, db), max(fb, hb));

	float3 hitMin = min(mn4, eb) / max(4.0 * mx4, 1e-5);
	float3 hitMax = (1.0 - max(mx4, eb)) / min(4.0 * mn4 - 4.0, -1e-5);
	float3 lobeRGB = max(-hitMin, hitMax);
	float lobe = max(-0.1875, min(max(lobeRGB.r, max(lobeRGB.g, lobeRGB.b)), 0.0)) * saturate(sharpness);

	float nz = 0.25 * (bL + dL + fL + hL) - eL;
	float range = max(max(bL, dL), max(eL, max(fL, hL))) - min(min(bL, dL), min(eL, min(fL, hL)));
	nz = saturate(abs(nz) / max(range, 1e-5));
	nz = -0.5 * nz + 1.0;
	lobe *= nz;

	float rcpL = rcp(4.0 * lobe + 1.0);
	float3 outRgb = (lobe * (b + d + f + h) + e) * rcpL;
	outRgb = isLdr ? saturate(outRgb) : max(outRgb, 0.0);
	dstTex[p] = float4(outRgb, c4.a);
}
)";

		class XessUpscaler final : public IUpscaler
		{
		public:
			explicit XessUpscaler(bool a_ldr = false) : ldr(a_ldr)
			{
				xess_version_t v{};
				if (Sr().xessGetVersion(&v) == XESS_RESULT_SUCCESS)
					provider = std::format("XeSS {}.{}.{}", v.major, v.minor, v.patch);
			}
			const bool ldr;
			~XessUpscaler() override { Destroy(); }

			bool Create(ID3D12Device* a_device, std::uint32_t a_width, std::uint32_t a_height) override
			{
				Destroy();
				auto& api = Sr();
				if (!a_device || !a_width || !a_height)
					return false;

				if (const auto r = api.xessD3D12CreateContext(a_device, &context); r != XESS_RESULT_SUCCESS || !context) {
					logger::error("[XeSS] xessD3D12CreateContext failed ({}){}", static_cast<int>(r),
						r == XESS_RESULT_ERROR_UNSUPPORTED_DEVICE ? " - GPU needs Shader Model 6.4 / DP4a" : "");
					context = nullptr;
					return false;
				}
				api.xessSetLoggingCallback(context, XESS_LOGGING_LEVEL_WARNING, XessLog);
				if (api.xessIsOptimalDriver(context) == XESS_RESULT_WARNING_OLD_DRIVER)
					logger::warn("[XeSS] The installed Intel graphics driver is older than recommended; quality/performance may suffer");

				xess_2d_t output{ a_width, a_height };
				xess_2d_t optimal{}, minimum{}, maximum{};
				if (const auto r = api.xessGetOptimalInputResolution(context, &output, XESS_QUALITY_SETTING_ULTRA_PERFORMANCE, &optimal, &minimum, &maximum); r != XESS_RESULT_SUCCESS) {
					logger::warn("[XeSS] xessGetOptimalInputResolution failed ({})", static_cast<int>(r));
				} else {
					logger::info("[XeSS] Output {}x{}: input range {}x{} .. {}x{}", a_width, a_height, minimum.x, minimum.y, maximum.x, maximum.y);
				}

				xess_d3d12_init_params_t init{};
				init.outputResolution = output;
				init.qualitySetting = XESS_QUALITY_SETTING_ULTRA_PERFORMANCE;  // widest dynamic range
				init.initFlags = (ldr ? XESS_INIT_FLAG_LDR_INPUT_COLOR : XESS_INIT_FLAG_ENABLE_AUTOEXPOSURE) |
				                 XESS_INIT_FLAG_RESPONSIVE_PIXEL_MASK;
				if (const auto r = api.xessD3D12Init(context, &init); r != XESS_RESULT_SUCCESS) {
					logger::error("[XeSS] xessD3D12Init failed ({})", static_cast<int>(r));
					api.xessDestroyContext(context);
					context = nullptr;
					return false;
				}

				api.xessSetJitterScale(context, 1.0f, 1.0f);
				api.xessSetExposureMultiplier(context, 1.0f);
				api.xessSetVelocityScale(context, 1.0f, 1.0f);
				scaleW = scaleH = 0.0f;
				device.copy_from(a_device);

				xess_version_t v{};
				api.xessGetVersion(&v);
				provider = std::format("XeSS {}.{}.{}", v.major, v.minor, v.patch);
				logger::info("[XeSS] Context created for {}x{}: {}", a_width, a_height, provider);
				lastFailure = {};
				return true;
			}

			void Destroy() override
			{
				// The caller guarantees the GPU is done with every list that used this context.
				if (context) {
					Sr().xessDestroyContext(context);
					context = nullptr;
				}
				sharpenScratch = nullptr;
				sharpenHeap = nullptr;
				sharpenPso = nullptr;
				sharpenRootSig = nullptr;
				device = nullptr;
				sharpenW = sharpenH = 0;
				sharpenFormat = DXGI_FORMAT_UNKNOWN;
				sharpenFailed = false;
			}

			bool Dispatch(const UpscaleParams& p) override
			{
				if (!context || !p.list || !p.color || !p.depth || !p.motion || !p.reactive || !p.output || !p.renderWidth || !p.renderHeight)
					return false;
				auto& api = Sr();

				if (p.MotionScaleX() != scaleW || p.MotionScaleY() != scaleH) {
					api.xessSetVelocityScale(context, kMotionSignX * p.MotionScaleX(), kMotionSignY * p.MotionScaleY());
					scaleW = p.MotionScaleX();
					scaleH = p.MotionScaleY();
				}

				bool useSharpen = false;
				if (p.sharpness > 0.001f && !sharpenFailed) {
					const auto outDesc = p.output->GetDesc();
					useSharpen = EnsureSharpen(outDesc.Format, p.displayWidth, p.displayHeight);
				}

				xess_d3d12_execute_params_t e{};
				e.pColorTexture = p.color;
				e.pVelocityTexture = p.motion;
				e.pDepthTexture = p.depth;
				e.pResponsivePixelMaskTexture = p.reactive;
				e.pOutputTexture = useSharpen ? sharpenScratch.get() : p.output;
				e.jitterOffsetX = kJitterSignX * p.jitterX;
				e.jitterOffsetY = kJitterSignY * p.jitterY;
				e.exposureScale = 1.0f;
				e.resetHistory = p.reset ? 1u : 0u;
				e.inputWidth = p.renderWidth;
				e.inputHeight = p.renderHeight;
				// All bases stay {0,0}: render-size data is in the top-left corner of the textures.

				const auto r = api.xessD3D12Execute(context, p.list, &e);
				if (r != XESS_RESULT_SUCCESS) {
					// Log once per (result, render size) so a bad preset does not flood the log.
					const std::uint64_t key = (static_cast<std::uint64_t>(static_cast<std::uint32_t>(r)) << 40) ^ (static_cast<std::uint64_t>(p.renderWidth) << 20) ^ p.renderHeight;
					if (key != lastFailure) {
						lastFailure = key;
						logger::error("[XeSS] Execute failed ({}) at render {}x{} -> {}x{}", static_cast<int>(r), p.renderWidth, p.renderHeight, p.displayWidth, p.displayHeight);
					}
					return false;
				}
				if (useSharpen)
					DispatchSharpen(p);
				return true;
			}

			std::string ProviderName() const override { return provider; }

		private:
			bool EnsureSharpen(DXGI_FORMAT a_format, std::uint32_t a_w, std::uint32_t a_h)
			{
				if (!device || !a_w || !a_h)
					return false;
				if (!sharpenPso) {
					D3D12_DESCRIPTOR_RANGE ranges[2]{};
					ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
					ranges[0].NumDescriptors = 1;
					ranges[0].BaseShaderRegister = 0;
					ranges[0].OffsetInDescriptorsFromTableStart = 0;
					ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
					ranges[1].NumDescriptors = 1;
					ranges[1].BaseShaderRegister = 0;
					ranges[1].OffsetInDescriptorsFromTableStart = 1;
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
					if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1_0, rsBlob.put(), rsErr.put())) ||
						FAILED(device->CreateRootSignature(0, rsBlob->GetBufferPointer(), rsBlob->GetBufferSize(), IID_PPV_ARGS(sharpenRootSig.put())))) {
						logger::error("[XeSS] RCAS root signature creation failed; sharpening disabled");
						sharpenFailed = true;
						return false;
					}
					auto cs = Interop::Compile(kRcasShader, "main", "cs_5_0", "XessRcas");
					if (!cs) {
						sharpenFailed = true;
						return false;
					}
					D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
					pd.pRootSignature = sharpenRootSig.get();
					pd.CS = { cs->GetBufferPointer(), cs->GetBufferSize() };
					if (FAILED(device->CreateComputePipelineState(&pd, IID_PPV_ARGS(sharpenPso.put())))) {
						logger::error("[XeSS] RCAS PSO creation failed; sharpening disabled");
						sharpenFailed = true;
						return false;
					}
					D3D12_DESCRIPTOR_HEAP_DESC hd{};
					hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
					hd.NumDescriptors = kSharpenRing * 2;
					hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
					if (FAILED(device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(sharpenHeap.put())))) {
						logger::error("[XeSS] RCAS descriptor heap creation failed; sharpening disabled");
						sharpenFailed = true;
						return false;
					}
					sharpenDescSize = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
				}
				if (!sharpenScratch || sharpenW != a_w || sharpenH != a_h || sharpenFormat != a_format) {
					sharpenScratch = nullptr;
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
					if (FAILED(device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr, IID_PPV_ARGS(sharpenScratch.put())))) {
						logger::error("[XeSS] RCAS scratch texture creation failed ({}x{}, fmt {}); sharpening disabled", a_w, a_h, static_cast<int>(a_format));
						sharpenFailed = true;
						return false;
					}
					sharpenScratch->SetName(L"XessRcasScratch");
					sharpenW = a_w;
					sharpenH = a_h;
					sharpenFormat = a_format;
				}
				return true;
			}

			void DispatchSharpen(const UpscaleParams& p)
			{
				Interop::Transition(p.list, sharpenScratch.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

				const UINT slot = (sharpenFrame++ % kSharpenRing) * 2;
				D3D12_CPU_DESCRIPTOR_HANDLE cpu = sharpenHeap->GetCPUDescriptorHandleForHeapStart();
				cpu.ptr += static_cast<SIZE_T>(slot) * sharpenDescSize;
				device->CreateShaderResourceView(sharpenScratch.get(), nullptr, cpu);
				cpu.ptr += sharpenDescSize;
				device->CreateUnorderedAccessView(p.output, nullptr, nullptr, cpu);

				D3D12_GPU_DESCRIPTOR_HANDLE gpu = sharpenHeap->GetGPUDescriptorHandleForHeapStart();
				gpu.ptr += static_cast<UINT64>(slot) * sharpenDescSize;

				ID3D12DescriptorHeap* heaps[] = { sharpenHeap.get() };
				p.list->SetDescriptorHeaps(1, heaps);
				p.list->SetComputeRootSignature(sharpenRootSig.get());
				p.list->SetPipelineState(sharpenPso.get());
				struct
				{
					std::uint32_t width;
					std::uint32_t height;
					float sharpness;
					std::uint32_t isLdr;
				} cb{ p.displayWidth, p.displayHeight, p.sharpness, ldr ? 1u : 0u };
				p.list->SetComputeRoot32BitConstants(0, 4, &cb, 0);
				p.list->SetComputeRootDescriptorTable(1, gpu);
				p.list->Dispatch((p.displayWidth + 7) / 8, (p.displayHeight + 7) / 8, 1);

				Interop::Transition(p.list, sharpenScratch.get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			}

			xess_context_handle_t context = nullptr;
			winrt::com_ptr<ID3D12Device> device;
			winrt::com_ptr<ID3D12RootSignature> sharpenRootSig;
			winrt::com_ptr<ID3D12PipelineState> sharpenPso;
			winrt::com_ptr<ID3D12DescriptorHeap> sharpenHeap;
			winrt::com_ptr<ID3D12Resource> sharpenScratch;
			UINT sharpenDescSize = 0;
			std::uint32_t sharpenW = 0, sharpenH = 0;
			DXGI_FORMAT sharpenFormat = DXGI_FORMAT_UNKNOWN;
			UINT sharpenFrame = 0;
			bool sharpenFailed = false;
			std::string provider = "XeSS";
			float scaleW = 0.0f, scaleH = 0.0f;
			std::uint64_t lastFailure = 0;
		};

		// ------------------------------------------------------------------------------------
		// XeSS-FG / XeLL entry points
		// ------------------------------------------------------------------------------------
		struct FgApi
		{
			XE_FN(xefgSwapChainGetVersion);
			XE_FN(xefgSwapChainGetProperties);
			XE_FN(xefgSwapChainD3D12CreateContext);
			XE_FN(xefgSwapChainD3D12InitFromSwapChainDesc);
			XE_FN(xefgSwapChainD3D12GetSwapChainPtr);
			XE_FN(xefgSwapChainD3D12TagFrameResource);
			XE_FN(xefgSwapChainTagFrameConstants);
			XE_FN(xefgSwapChainSetEnabled);
			XE_FN(xefgSwapChainSetPresentId);
			XE_FN(xefgSwapChainSetLatencyReduction);
			XE_FN(xefgSwapChainSetNumInterpolatedFrames);
			XE_FN(xefgSwapChainGetLastPresentStatus);
			XE_FN(xefgSwapChainSetLoggingCallback);
			XE_FN(xefgSwapChainDestroy);
		};

		struct LlApi
		{
			XE_FN(xellD3D12CreateContext);
			XE_FN(xellDestroyContext);
			XE_FN(xellSetSleepMode);
			XE_FN(xellSleep);
			XE_FN(xellAddMarkerData);
			XE_FN(xellGetVersion);
			XE_FN(xellSetLoggingCallback);
		};

		FgApi& Fg()
		{
			static FgApi api;
			return api;
		}

		LlApi& Ll()
		{
			static LlApi api;
			return api;
		}

		bool LoadFg()
		{
			static int state = 0;
			if (state != 0)
				return state > 0;
			state = -1;
			// XeLL first so libxess_fg.dll binds to this copy if it loads it by name.
			const HMODULE xell = LoadXessModule(L"libxell.dll");
			const HMODULE xefg = LoadXessModule(L"libxess_fg.dll");
			if (!xell || !xefg)
				return false;

			bool ok = true;
			auto& l = Ll();
			XE_RESOLVE(xell, l, xellD3D12CreateContext);
			XE_RESOLVE(xell, l, xellDestroyContext);
			XE_RESOLVE(xell, l, xellSetSleepMode);
			XE_RESOLVE(xell, l, xellSleep);
			XE_RESOLVE(xell, l, xellAddMarkerData);
			XE_RESOLVE(xell, l, xellGetVersion);
			XE_RESOLVE(xell, l, xellSetLoggingCallback);

			auto& f = Fg();
			XE_RESOLVE(xefg, f, xefgSwapChainGetVersion);
			XE_RESOLVE(xefg, f, xefgSwapChainGetProperties);
			XE_RESOLVE(xefg, f, xefgSwapChainD3D12CreateContext);
			XE_RESOLVE(xefg, f, xefgSwapChainD3D12InitFromSwapChainDesc);
			XE_RESOLVE(xefg, f, xefgSwapChainD3D12GetSwapChainPtr);
			XE_RESOLVE(xefg, f, xefgSwapChainD3D12TagFrameResource);
			XE_RESOLVE(xefg, f, xefgSwapChainTagFrameConstants);
			XE_RESOLVE(xefg, f, xefgSwapChainSetEnabled);
			XE_RESOLVE(xefg, f, xefgSwapChainSetPresentId);
			XE_RESOLVE(xefg, f, xefgSwapChainSetLatencyReduction);
			XE_RESOLVE(xefg, f, xefgSwapChainSetNumInterpolatedFrames);
			XE_RESOLVE(xefg, f, xefgSwapChainGetLastPresentStatus);
			XE_RESOLVE(xefg, f, xefgSwapChainSetLoggingCallback);
			XE_RESOLVE(xefg, f, xefgSwapChainDestroy);
			if (ok)
				state = 1;
			return ok;
		}

		void XefgLog(const char* a_message, xefg_swapchain_logging_level_t a_level, void*)
		{
			switch (a_level) {
			case XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR: logger::error("[XeFG] {}", a_message); break;
			case XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING: logger::warn("[XeFG] {}", a_message); break;
			default: logger::info("[XeFG] {}", a_message); break;
			}
		}

		void XellLog(const char* a_message, xell_logging_level_t a_level)
		{
			switch (a_level) {
			case XELL_LOGGING_LEVEL_ERROR: logger::error("[XeLL] {}", a_message); break;
			case XELL_LOGGING_LEVEL_WARNING: logger::warn("[XeLL] {}", a_message); break;
			default: logger::info("[XeLL] {}", a_message); break;
			}
		}

		// XeFG: warnings are positive, errors negative.
		bool Ok(xefg_swapchain_result_t a_result) { return static_cast<int>(a_result) >= 0; }

		// ------------------------------------------------------------------------------------
		// XeSS-FG frame generator (proxy swap chain) + XeLL
		//
		// Flow (guide order): XeLL context -> XeFG context -> SetLatencyReduction -> proxy swap chain from
		// the game's DXGI_SWAP_CHAIN_DESC1 (InitFromSwapChainDesc: XeFG creates the swap chain for the HWND
		// itself, so the caller must not have another swap chain on that window) -> GetSwapChainPtr.
		// The returned pointer carries one reference that now belongs to the caller (same contract as the
		// FSR backend). xefgSwapChainDestroy fails while any reference is outstanding, so the caller
		// must release the swap chain (and its back buffers) before destroying this object.
		//
		// Frame IDs: params.frameID (truncated to 32 bits) is used for XeLL markers, xellSleep, the XeFG
		// present id, resource tags and frame constants, as the guide requires one id for all of them.
		//
		// Resources are tagged XEFG_SWAPCHAIN_RV_ONLY_NOW: XeFG records a copy into params.list, so the
		// shared textures (which the D3D11 side overwrites next frame) are free right after that list is
		// submitted. incomingState is D3D12_RESOURCE_STATE_COMMON because that is the state Backends.h
		// hands us; XeFG adds the COMMON -> COPY_SOURCE -> COMMON barriers itself. (The guide's
		// recommended COPY_SOURCE would only save those barriers.)
		//   depth, motion vectors: base (0,0), size = render size (identical for both, as required)
		//   HUD-less colour:       base (0,0), size = display size (the swap chain size)
		// The back buffer is not tagged: the proxy already owns it (tagging is only for letterboxing).
		// No UI texture is available, UI composition stays at its default (disabled, UI is interpolated);
		// the HUD-less image is still tagged so XeFG can use it.
		//
		// Matrices: Backends.h cameras are DirectX row-vector convention (clip = v * M) stored row-major,
		// i.e. the memory layout of DirectX::XMFLOAT4X4. The XeFG guide's frame-constants example fills
		// viewMatrix/projectionMatrix by memcpy of an XMFLOAT4X4 and documents "row-major". The layouts
		// match, so the 16 floats are copied verbatim with NO transpose. XeFG wants matrices WITHOUT jitter:
		// camera.projectionUnjittered is used (the jitter goes separately in jitterOffsetX/Y). View is the
		// camera-relative view of Backends.h. Untested assumption: camera-relative translation is fine
		// for XeFG (it only needs matrices of one frame to relate depth/MVs).
		//
		// Motion vectors: same convention and scale as the XeSS-SR path (UV -> pixels, scale = render size);
		// jitter is passed as in the SR path. The XEFG JITTERED_MV flag is not set (the core is expected to
		// provide unjittered MVs as for XeSS-SR / FSR). Depth is standard -> no INVERTED_DEPTH flag.
		//
		// Enable/disable: params.generate drives xefgSwapChainSetEnabled (only calling on changes). Note
		// the guide: disabling drops XeFG's history, so the first frame after enabling presents real only.
		// reset -> frame constants resetHistory (skips interpolation for that frame, keeps history).
		//
		// XeLL: always initialised (XeFG refuses to run without it). Low-latency mode is on when
		// Config reflexMode != 0, or when frame generation is wanted: the guide says XeLL "must be enabled
		// before enabling frame generation", so reflexMode 0 can only take effect while generation is off.
		// xellSetSleepMode requires an idle GPU, so mode changes wait on a fence on the present queue.
		// Markers: OnSimulationStart -> xellSleep + SIMULATION_START. There is no simulation-end hook, so
		// SIMULATION_END is emitted right before RENDERSUBMIT_START (the render-submit hook) and
		// RENDERSUBMIT_END right before PRESENT_START; PRESENT_END in OnPresentEnd.
		// ------------------------------------------------------------------------------------
		class XefgFrameGen final : public IFrameGen
		{
		public:
			~XefgFrameGen() override { Shutdown(); }

			IDXGISwapChain4* CreateSwapChain(IDXGIFactory4* a_factory, ID3D12CommandQueue* a_queue, HWND a_window, const DXGI_SWAP_CHAIN_DESC1& a_desc) override
			{
				Shutdown();
				auto& fg = Fg();
				auto& ll = Ll();
				if (!a_factory || !a_queue || !a_window)
					return nullptr;

				queue.copy_from(a_queue);
				if (FAILED(a_queue->GetDevice(IID_PPV_ARGS(device.put())))) {
					logger::error("[XeFG] Could not get the D3D12 device from the queue");
					return nullptr;
				}
				desc = a_desc;

				// 1. XeLL (created first, destroyed last).
				if (const auto r = ll.xellD3D12CreateContext(device.get(), &xell); r != XELL_RESULT_SUCCESS || !xell) {
					logger::error("[XeLL] xellD3D12CreateContext failed ({}); XeFG needs XeLL, frame generation unavailable", static_cast<int>(r));
					xell = nullptr;
					Shutdown();
					return nullptr;
				}
				ll.xellSetLoggingCallback(xell, XELL_LOGGING_LEVEL_WARNING, XellLog);

				// 2. XeFG context (also the device support check).
				if (const auto r = fg.xefgSwapChainD3D12CreateContext(device.get(), &xefg); !Ok(r) || !xefg) {
					logger::error("[XeFG] xefgSwapChainD3D12CreateContext failed ({}); GPU/driver does not support XeSS-FG", static_cast<int>(r));
					xefg = nullptr;
					Shutdown();
					return nullptr;
				}
				fg.xefgSwapChainSetLoggingCallback(xefg, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, XefgLog, nullptr);

				xefg_swapchain_properties_t props{};
				if (Ok(fg.xefgSwapChainGetProperties(xefg, &props)) && props.maxSupportedInterpolations > 0)
					maxGenerated = props.maxSupportedInterpolations;

				// 3. Connect, and make XeLL active before any frame generation can be enabled.
				if (const auto r = fg.xefgSwapChainSetLatencyReduction(xefg, xell); !Ok(r)) {
					logger::error("[XeFG] xefgSwapChainSetLatencyReduction failed ({})", static_cast<int>(r));
					Shutdown();
					return nullptr;
				}
				SetSleepMode(WantLowLatency(Config::Get().frameGeneration.load()));

				// 4. Proxy swap chain for the window.
				xefg_swapchain_d3d12_init_params_t init{};
				init.pApplicationSwapChain = nullptr;  // unused with InitFromSwapChainDesc
				init.initFlags = XEFG_SWAPCHAIN_INIT_FLAG_NONE;
				init.maxInterpolatedFrames = XEFG_SWAPCHAIN_USE_MAX_SUPPORTED_INTERPOLATED_FRAMES;
				init.uiMode = XEFG_SWAPCHAIN_UI_MODE_AUTO;  // only matters if UI composition is enabled (it is not)
				if (const auto r = fg.xefgSwapChainD3D12InitFromSwapChainDesc(xefg, a_window, &desc, nullptr, a_queue, a_factory, &init); !Ok(r)) {
					logger::error("[XeFG] xefgSwapChainD3D12InitFromSwapChainDesc failed ({})", static_cast<int>(r));
					Shutdown();
					return nullptr;
				}
				initialised = true;

				IDXGISwapChain4* swapChain = nullptr;
				if (const auto r = fg.xefgSwapChainD3D12GetSwapChainPtr(xefg, IID_PPV_ARGS(&swapChain)); !Ok(r) || !swapChain) {
					logger::error("[XeFG] xefgSwapChainD3D12GetSwapChainPtr failed ({})", static_cast<int>(r));
					Shutdown();
					return nullptr;
				}

				xefg_swapchain_version_t v{};
				fg.xefgSwapChainGetVersion(&v);
				xell_version_t lv{};
				ll.xellGetVersion(&lv);
				provider = std::format("XeFG {}.{}.{}", v.major, v.minor, v.patch);
				logger::info("[XeFG] Proxy swap chain {}x{} ready: {} (XeLL {}.{}.{}), up to {} generated frame(s)",
					desc.Width, desc.Height, provider, lv.major, lv.minor, lv.patch, maxGenerated);
				return swapChain;
			}

			void OnResize(const DXGI_SWAP_CHAIN_DESC1& a_desc) override
			{
				// The proxy handles ResizeBuffers itself (no external heaps are used). Nothing to rebuild;
				// the caller must have waited for the lists that tagged resources before resizing.
				desc = a_desc;
			}

			void BeforePresent(const FrameGenParams& p) override
			{
				if (!initialised)
					return;
				auto& fg = Fg();
				const auto id = static_cast<std::uint32_t>(p.frameID);

				if (p.generate) {
					// Frame generation requires XeLL to be on.
					if (!lowLatency)
						SetSleepMode(true);
					ApplyGeneratedFrameCount();
				}

				if (p.generate != enabled) {
					if (const auto r = fg.xefgSwapChainSetEnabled(xefg, p.generate ? 1u : 0u); Ok(r))
						enabled = p.generate;
					else
						logger::warn("[XeFG] SetEnabled({}) failed ({})", p.generate, static_cast<int>(r));
				}

				if (p.generate && p.list && p.depth && p.motion) {
					Tag(p, XEFG_SWAPCHAIN_RES_DEPTH, p.depth, p.renderWidth, p.renderHeight);
					Tag(p, XEFG_SWAPCHAIN_RES_MOTION_VECTOR, p.motion, p.renderWidth, p.renderHeight);
					if (p.hudLess)
						Tag(p, XEFG_SWAPCHAIN_RES_HUDLESS_COLOR, p.hudLess, p.displayWidth, p.displayHeight);

					xefg_swapchain_frame_constant_data_t c{};
					static_assert(sizeof(c.viewMatrix) == sizeof(p.camera.view));
					std::memcpy(c.viewMatrix, p.camera.view, sizeof(c.viewMatrix));                         // row-major, row-vector: no transpose
					std::memcpy(c.projectionMatrix, p.camera.projectionUnjittered, sizeof(c.projectionMatrix));  // XeFG wants no jitter in here
					c.jitterOffsetX = kJitterSignX * p.jitterX;
					c.jitterOffsetY = kJitterSignY * p.jitterY;
					c.motionVectorScaleX = kMotionSignX * static_cast<float>(p.renderWidth);  // uv -> render pixels
					c.motionVectorScaleY = kMotionSignY * static_cast<float>(p.renderHeight);
					c.resetHistory = p.reset ? 1u : 0u;
					c.frameRenderTime = p.frameTimeMs;
					if (const auto r = fg.xefgSwapChainTagFrameConstants(xefg, id, &c); !Ok(r))
						logger::warn("[XeFG] TagFrameConstants failed ({})", static_cast<int>(r));
				}

				fg.xefgSwapChainSetPresentId(xefg, id);
			}

			void OnSimulationStart(std::uint64_t a_frameID) override
			{
				if (!xell)
					return;
				// Re-evaluate the latency mode at the top of the frame (cheap compare; the GPU idle only
				// happens when the wanted mode actually changed).
				const bool want = WantLowLatency(Config::Get().frameGeneration.load());
				if (want != lowLatency)
					SetSleepMode(want);
				const auto id = static_cast<std::uint32_t>(a_frameID);
				auto& ll = Ll();
				ll.xellSleep(xell, id);  // first XeLL call of a new frame id
				ll.xellAddMarkerData(xell, id, XELL_SIMULATION_START);
			}

			void OnRenderSubmitStart(std::uint64_t a_frameID) override
			{
				if (!xell)
					return;
				auto& ll = Ll();
				const auto id = static_cast<std::uint32_t>(a_frameID);
				ll.xellAddMarkerData(xell, id, XELL_SIMULATION_END);
				ll.xellAddMarkerData(xell, id, XELL_RENDERSUBMIT_START);
			}

			void OnPresentStart(std::uint64_t a_frameID) override
			{
				if (!xell)
					return;
				auto& ll = Ll();
				const auto id = static_cast<std::uint32_t>(a_frameID);
				ll.xellAddMarkerData(xell, id, XELL_RENDERSUBMIT_END);
				ll.xellAddMarkerData(xell, id, XELL_PRESENT_START);
				if (initialised)
					Fg().xefgSwapChainSetPresentId(xefg, id);  // idempotent; also covers frames without BeforePresent
			}

			void OnPresentEnd(std::uint64_t a_frameID) override
			{
				if (!xell)
					return;
				Ll().xellAddMarkerData(xell, static_cast<std::uint32_t>(a_frameID), XELL_PRESENT_END);

				if (initialised && enabled) {
					xefg_swapchain_present_status_t status{};
					if (Ok(Fg().xefgSwapChainGetLastPresentStatus(xefg, &status))) {
						lastPresentGenerated = (Ok(status.frameGenResult) && status.framesPresented > 1);
						if (Ok(status.frameGenResult) && status.framesPresented > 1)
							lastFramesPresented = status.framesPresented;
						if (status.frameGenResult != lastResult) {
							// Warnings right after resets / resizes are expected; errors are not.
							if (static_cast<int>(status.frameGenResult) < 0)
								logger::warn("[XeFG] Interpolation result {} (frames presented: {})", static_cast<int>(status.frameGenResult), status.framesPresented);
							lastResult = status.frameGenResult;
						}
					}
				} else {
					lastPresentGenerated = false;
					lastFramesPresented = 0;
				}
			}

			std::string ProviderName() const override { return provider; }
			std::uint32_t MaxGeneratedFrames() const override { return maxGenerated; }
			bool LastPresentGenerated() const override { return lastPresentGenerated; }
			std::uint32_t LastFramesPresented() const override { return lastFramesPresented; }

			// XeLL paces the simulation itself (lower latency than sleeping at Present). It only runs while
			// low latency mode is on, which XeFG requires whenever it generates.
			bool ApplyFrameCap(double a_realFps) override
			{
				if (!xell || !lowLatency)
					return false;
				const std::uint32_t us = a_realFps > 0.0 ? static_cast<std::uint32_t>(1'000'000.0 / a_realFps) : 0u;
				if (us != capIntervalUs) {
					capIntervalUs = us;
					SetSleepMode(lowLatency);
					logger::info("[XeLL] FPS cap {}", us ? std::format("{:.1f} real fps", a_realFps) : std::string("off"));
				}
				return true;
			}

		private:
			bool WantLowLatency(bool a_frameGenerationWanted) const
			{
				return Config::Get().reflexMode.load() != 0 || a_frameGenerationWanted;
			}

			void WaitIdle()
			{
				if (!queue || !device)
					return;
				winrt::com_ptr<ID3D12Fence> fence;
				if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(fence.put()))))
					return;
				const HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
				if (!event)
					return;
				if (SUCCEEDED(queue->Signal(fence.get(), 1)) && SUCCEEDED(fence->SetEventOnCompletion(1, event)))
					WaitForSingleObject(event, 2000);
				CloseHandle(event);
			}

			void SetSleepMode(bool a_lowLatency)
			{
				if (!xell)
					return;
				// "Application must ensure any GPU activity is finished before xellSetSleepMode".
				if (initialised)
					WaitIdle();
				xell_sleep_params_t params{};
				params.minimumIntervalUs = capIntervalUs;  // FPS cap (real frames), 0 = none
				params.bLowLatencyMode = a_lowLatency ? 1 : 0;
				params.bLowLatencyBoost = 0;
				if (const auto r = Ll().xellSetSleepMode(xell, &params); r != XELL_RESULT_SUCCESS) {
					logger::warn("[XeLL] xellSetSleepMode({}) failed ({})", a_lowLatency, static_cast<int>(r));
					return;
				}
				lowLatency = a_lowLatency;
				logger::info("[XeLL] Low latency mode {}", a_lowLatency ? "on" : "off");
			}

			// Generated frames per real frame: the existing dlssgGenerated setting (1 = 2x ...) clamped to
			// what this GPU supports; applied only when it changes (the call can be expensive).
			void ApplyGeneratedFrameCount()
			{
				const std::uint32_t limit = std::max<std::uint32_t>(maxGenerated, 1);
				const std::uint32_t want = std::clamp<std::uint32_t>(Config::Get().dlssgGenerated.load(), 1, limit);
				if (want == appliedGenerated)
					return;
				lastFramesPresented = 0;
				if (const auto r = Fg().xefgSwapChainSetNumInterpolatedFrames(xefg, want); Ok(r)) {
					appliedGenerated = want;
				} else {
					logger::warn("[XeFG] SetNumInterpolatedFrames({}) failed ({})", want, static_cast<int>(r));
					appliedGenerated = want;  // do not retry every frame
				}
			}

			void Tag(const FrameGenParams& p, xefg_swapchain_resource_type_t a_type, ID3D12Resource* a_res, std::uint32_t a_w, std::uint32_t a_h)
			{
				xefg_swapchain_d3d12_resource_data_t d{};
				d.type = a_type;
				d.validity = XEFG_SWAPCHAIN_RV_ONLY_NOW;  // XeFG copies into p.list
				d.resourceBase = { 0, 0 };
				d.resourceSize = { a_w, a_h };
				d.pResource = a_res;
				d.incomingState = D3D12_RESOURCE_STATE_COMMON;
				if (const auto r = Fg().xefgSwapChainD3D12TagFrameResource(xefg, p.list, static_cast<std::uint32_t>(p.frameID), &d); !Ok(r))
					logger::warn("[XeFG] TagFrameResource(type {}) failed ({})", static_cast<int>(a_type), static_cast<int>(r));
			}

			void Shutdown()
			{
				bool fgDestroyed = true;
				if (xefg) {
					WaitIdle();
					if (initialised && enabled)
						Fg().xefgSwapChainSetEnabled(xefg, 0);
					// Fails while the caller still holds the proxy swap chain / its back buffers.
					if (const auto r = Fg().xefgSwapChainDestroy(xefg); !Ok(r)) {
						logger::error("[XeFG] xefgSwapChainDestroy failed ({}): proxy swap chain still referenced", static_cast<int>(r));
						fgDestroyed = false;
					}
					xefg = nullptr;
				}
				if (xell) {
					// XeLL must outlive XeFG; if XeFG could not be destroyed, leak XeLL rather than crash.
					if (fgDestroyed)
						Ll().xellDestroyContext(xell);
					xell = nullptr;
				}
				initialised = false;
				enabled = false;
				lowLatency = false;
				appliedGenerated = 0;
				lastPresentGenerated = false;
				lastFramesPresented = 0;
				lastResult = XEFG_SWAPCHAIN_RESULT_SUCCESS;
				queue = nullptr;
				device = nullptr;
			}

			winrt::com_ptr<ID3D12Device> device;
			winrt::com_ptr<ID3D12CommandQueue> queue;
			DXGI_SWAP_CHAIN_DESC1 desc{};
			xefg_swapchain_handle_t xefg = nullptr;
			xell_context_handle_t xell = nullptr;
			bool initialised = false;
			bool enabled = false;
			bool lowLatency = false;
			std::uint32_t maxGenerated = 1;
			std::uint32_t appliedGenerated = 0;
			std::uint32_t capIntervalUs = 0;
			bool lastPresentGenerated = false;
			std::uint32_t lastFramesPresented = 0;
			xefg_swapchain_result_t lastResult = XEFG_SWAPCHAIN_RESULT_SUCCESS;
			std::string provider = "XeFG";
		};
	}

	std::unique_ptr<IUpscaler> CreateXessUpscaler(bool a_ldr)
	{
		if (!LoadSr()) {
			logger::warn("[XeSS] libxess.dll unavailable; XeSS upscaling disabled");
			return nullptr;
		}
		return std::make_unique<XessUpscaler>(a_ldr);
	}

	std::unique_ptr<IFrameGen> CreateXefgFrameGen()
	{
		if (!LoadFg()) {
			logger::warn("[XeFG] libxess_fg.dll / libxell.dll unavailable; XeSS frame generation disabled");
			return nullptr;
		}
		return std::make_unique<XefgFrameGen>();
	}
}
