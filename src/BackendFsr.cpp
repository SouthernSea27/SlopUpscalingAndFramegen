// AMD FidelityFX backends: FSR upscaling (FSR 4.x where the GPU/driver allows, FSR 3.1 otherwise)
// and FSR frame generation. Runtime: amd_fidelityfx_*_dx12.dll (FidelityFX SDK 2.4), see Ffx.h.

#include "Backends.h"
#include "Config.h"
#include "Ffx.h"
#include "OptiScalerBridge.h"
#include "antilag2/ffx_antilag2_dx12.h"

namespace Backends
{
	namespace
	{
		class FsrUpscaler final : public IUpscaler
		{
		public:
			explicit FsrUpscaler(bool a_ldr = false) : ldr(a_ldr) {}
			const bool ldr;

			bool Create(ID3D12Device* a_device, std::uint32_t a_width, std::uint32_t a_height) override
			{
				Destroy();

				ffxCreateContextDescUpscale create{};
				create.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
				// kMAIN is linear HDR radiance before the tone map.
				// The finished (ENB) frame at present is gamma-encoded sRGB, not linear: tell FSR, or its colour
				// heuristics and FSR 4's model work on the wrong values (as Theo's Render Pipeline does).
				create.flags = ldr ? static_cast<uint32_t>(FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE) :
				                     static_cast<uint32_t>(FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_AUTO_EXPOSURE);
				create.maxRenderSize = { a_width, a_height };
				create.maxUpscaleSize = { a_width, a_height };

				ffxCreateContextDescUpscaleVersion apiVersion{};
				apiVersion.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
				apiVersion.version = FFX_UPSCALER_VERSION;

				ffxCreateBackendDX12Desc backend{};
				backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
				backend.device = a_device;

				ffxOverrideVersion override{};
				override.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
				override.versionId = OptiScalerBridge::IsActive() ? 0u : Ffx::FindUpscalerVersionId(a_device, Config::EffectiveUpscalerVersion());

				create.header.pNext = &apiVersion.header;
				apiVersion.header.pNext = &backend.header;
				backend.header.pNext = override.versionId ? &override.header : nullptr;

				const auto rc = ffxCreateContext(&context, &create.header, nullptr);
				if (rc != FFX_API_RETURN_OK) {
					logger::error("[FSR] Upscaler context failed: {}", Ffx::ReturnCodeName(static_cast<ffx::ReturnCode>(rc)));
					context = nullptr;
					return false;
				}
				provider = "FSR " + Ffx::ProviderName(context);
				{
					auto& status = Config::GetStatus();
					std::scoped_lock lock(status.mutex);
					status.upscalerVersions = Ffx::QueryUpscalerVersions(a_device);
				}
				logger::info("[FSR] Upscaler created {}x{}: {}", a_width, a_height, provider);
				return true;
			}

			void Destroy() override
			{
				if (context) {
					ffx::DestroyContext(context);
					context = nullptr;
				}
			}

			bool Dispatch(const UpscaleParams& p) override
			{
				ffx::DispatchDescUpscale d{};
				d.commandList = p.list;
				d.color = ffxApiGetResourceDX12(p.color, FFX_API_RESOURCE_STATE_COMPUTE_READ);
				d.depth = ffxApiGetResourceDX12(p.depth, FFX_API_RESOURCE_STATE_COMPUTE_READ);
				d.motionVectors = ffxApiGetResourceDX12(p.motion, FFX_API_RESOURCE_STATE_COMPUTE_READ);
				d.reactive = ffxApiGetResourceDX12(p.reactive, FFX_API_RESOURCE_STATE_COMPUTE_READ);
				d.exposure = FfxApiResource{};
				d.transparencyAndComposition = FfxApiResource{};
				d.output = ffxApiGetResourceDX12(p.output, FFX_API_RESOURCE_STATE_UNORDERED_ACCESS, FFX_API_RESOURCE_USAGE_UAV);
				d.jitterOffset = { p.jitterX, p.jitterY };
				d.motionVectorScale = { p.MotionScaleX(), p.MotionScaleY() };
				d.renderSize = { p.renderWidth, p.renderHeight };
				d.upscaleSize = { p.displayWidth, p.displayHeight };
				d.enableSharpening = p.sharpness > 0.0f;
				d.sharpness = p.sharpness;
				d.frameTimeDelta = p.frameTimeMs;
				d.preExposure = 1.0f;
				d.reset = p.reset;
				d.cameraNear = p.camera.nearPlane;
				d.cameraFar = p.camera.farPlane;
				d.cameraFovAngleVertical = p.camera.fovVerticalRad;
				d.viewSpaceToMetersFactor = 0.01428222656f;  // Skyrim units -> metres
				d.flags = ldr ? static_cast<uint32_t>(FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB) : 0u;
				const auto rc = ffx::Dispatch(context, d);
				if (rc != ffx::ReturnCode::Ok) {
					logger::warn("[FSR] Dispatch failed: {}", Ffx::ReturnCodeName(rc));
					return false;
				}
				return true;
			}

			std::string ProviderName() const override { return provider; }

			float QueryUpscaleRatio(std::uint32_t a_quality) override
			{
				if (!context)
					return 0.0f;
				ffxQueryDescUpscaleGetUpscaleRatioFromQualityMode q{};
				q.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETUPSCALERATIOFROMQUALITYMODE;
				q.qualityMode = std::min<std::uint32_t>(a_quality, 4u);
				float ratio = 0.0f;
				q.pOutUpscaleRatio = &ratio;
				if (ffxQuery(&context, &q.header) == FFX_API_RETURN_OK && ratio >= 1.0f)
					return ratio;
				return 0.0f;
			}

			~FsrUpscaler() override { Destroy(); }

		private:
			ffx::Context context = nullptr;
			std::string provider = "FSR";
		};

		D3D12_RESOURCE_STATES FfxStateToD3D12(std::uint32_t a_state)
		{
			switch (a_state) {
			case FFX_API_RESOURCE_STATE_UNORDERED_ACCESS: return D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
			case FFX_API_RESOURCE_STATE_COMPUTE_READ: return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
			case FFX_API_RESOURCE_STATE_PIXEL_READ: return D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
			case FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ: return D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
			case FFX_API_RESOURCE_STATE_COPY_SRC: return D3D12_RESOURCE_STATE_COPY_SOURCE;
			case FFX_API_RESOURCE_STATE_COPY_DEST: return D3D12_RESOURCE_STATE_COPY_DEST;
			case FFX_API_RESOURCE_STATE_GENERIC_READ: return D3D12_RESOURCE_STATE_GENERIC_READ;
			case FFX_API_RESOURCE_STATE_INDIRECT_ARGUMENT: return D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
			case FFX_API_RESOURCE_STATE_RENDER_TARGET: return D3D12_RESOURCE_STATE_RENDER_TARGET;
			case FFX_API_RESOURCE_STATE_DEPTH_ATTACHMENT: return D3D12_RESOURCE_STATE_DEPTH_WRITE;
			case FFX_API_RESOURCE_STATE_PRESENT:
			case FFX_API_RESOURCE_STATE_COMMON:
			default: return D3D12_RESOURCE_STATE_COMMON;
			}
		}

		class FsrFrameGen final : public IFrameGen
		{
		public:
			~FsrFrameGen() override
			{
				if (antiLag2Ready) {
					AMD::AntiLag2DX12::DeInitialize(&antiLag2);
					antiLag2Ready = false;
					auto& st = Config::GetStatus();
					std::scoped_lock lock(st.mutex);
					st.antiLag2Available = false;
				}
				if (context) {
					ffx::DestroyContext(context);
					context = nullptr;
				}
				if (swapChainContext) {
					ffx::DestroyContext(swapChainContext);
					swapChainContext = nullptr;
				}
			}

			IDXGISwapChain4* CreateSwapChain(IDXGIFactory4* a_factory, ID3D12CommandQueue* a_queue, HWND a_window, const DXGI_SWAP_CHAIN_DESC1& a_desc) override
			{
				desc = a_desc;
				ffx::CreateContextDescFrameGenerationSwapChainForHwndDX12 create{};
				create.desc = &desc;
				create.dxgiFactory = a_factory;
				create.fullscreenDesc = nullptr;
				create.gameQueue = a_queue;
				create.hwnd = a_window;
				IDXGISwapChain4* swapChain = nullptr;
				create.swapchain = &swapChain;

				const auto rc = ffx::CreateContext(swapChainContext, nullptr, create);
				if (rc != ffx::ReturnCode::Ok || !swapChain) {
					logger::error("[FSR FG] Swap chain failed: {}", Ffx::ReturnCodeName(rc));
					swapChainContext = nullptr;
					return nullptr;
				}
				createdSwapChain = swapChain;
				createdFactory = a_factory;
				presentCount = 0;
				a_queue->GetDevice(IID_PPV_ARGS(device.put()));
				if (OptiScalerBridge::IsActive()) {
					logger::info("[Anti-Lag 2] Skipped while OptiScaler is active (latency handled by OptiScaler)");
				} else if (device && SUCCEEDED(AMD::AntiLag2DX12::Initialize(&antiLag2, device.get()))) {
					antiLag2Ready = true;
					{
						auto& st = Config::GetStatus();
						std::scoped_lock lock(st.mutex);
						st.antiLag2Available = true;
					}
					logger::info("[Anti-Lag 2] AMD Radeon Anti-Lag 2 initialized");
				}
				if (!CreateContext()) {
					if (swapChain)
						swapChain->Release();
					createdSwapChain = nullptr;
					if (swapChainContext) {
						ffx::DestroyContext(swapChainContext);
						swapChainContext = nullptr;
					}
					return nullptr;
				}
				return swapChain;
			}

			void OnResize(const DXGI_SWAP_CHAIN_DESC1& a_desc) override
			{
				const bool changed = a_desc.Width != desc.Width || a_desc.Height != desc.Height;
				desc = a_desc;
				if (changed)
					CreateContext();
			}

			void BeforePresent(const FrameGenParams& p) override
			{
				if (OptiScalerBridge::IsActive() && ++presentCount == 60 && createdSwapChain)
					OptiScalerBridge::VerifyHooked(createdSwapChain, nullptr);
				if (!context)
					return;

				ffx::ConfigureDescFrameGeneration config{};
				config.swapChain = swapChain();
				config.frameGenerationEnabled = p.generate;
				config.allowAsyncWorkloads = OptiScalerBridge::IsActive() ? false : Config::Get().frameGenerationAsync.load(std::memory_order_relaxed);
				config.onlyPresentGenerated = false;
				config.flags = 0;
				config.frameID = p.frameID;
				config.generationRect = { 0, 0, static_cast<int32_t>(desc.Width), static_cast<int32_t>(desc.Height) };
				config.HUDLessColor = (p.generate && p.hudLess) ? ffxApiGetResourceDX12(p.hudLess) : FfxApiResource{};  // null in menus: whole frame interpolated
				if (p.generate) {
					config.frameGenerationCallback = [](ffxDispatchDescFrameGeneration* a_params, void* a_ctx) -> ffxReturnCode_t {
						a_params->backbufferTransferFunction = FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
						return ffxDispatch(reinterpret_cast<ffxContext*>(a_ctx), &a_params->header);
					};
					config.frameGenerationCallbackUserContext = &context;
					if (antiLag2Ready && Config::Get().reflexMode.load() != 0) {
						config.presentCallback = [](ffxCallbackDescFrameGenerationPresent* a_params, void* a_ctx) -> ffxReturnCode_t {
							auto* self = static_cast<FsrFrameGen*>(a_ctx);
							if (self && self->antiLag2Ready)
								AMD::AntiLag2DX12::SetFrameGenFrameType(&self->antiLag2, a_params->isGeneratedFrame);
							auto* list = static_cast<ID3D12GraphicsCommandList*>(a_params->commandList);
							auto* src = static_cast<ID3D12Resource*>(a_params->currentBackBuffer.resource);
							auto* dst = static_cast<ID3D12Resource*>(a_params->outputSwapChainBuffer.resource);
							if (list && src && dst && src != dst) {
								const auto srcState = FfxStateToD3D12(a_params->currentBackBuffer.state);
								const auto dstState = FfxStateToD3D12(a_params->outputSwapChainBuffer.state);
								if (srcState != D3D12_RESOURCE_STATE_COPY_SOURCE)
									Interop::Transition(list, src, srcState, D3D12_RESOURCE_STATE_COPY_SOURCE);
								if (dstState != D3D12_RESOURCE_STATE_COPY_DEST)
									Interop::Transition(list, dst, dstState, D3D12_RESOURCE_STATE_COPY_DEST);
								list->CopyResource(dst, src);
								if (srcState != D3D12_RESOURCE_STATE_COPY_SOURCE)
									Interop::Transition(list, src, D3D12_RESOURCE_STATE_COPY_SOURCE, srcState);
								if (dstState != D3D12_RESOURCE_STATE_COPY_DEST)
									Interop::Transition(list, dst, D3D12_RESOURCE_STATE_COPY_DEST, dstState);
							}
							return FFX_API_RETURN_OK;
						};
						config.presentCallbackUserContext = this;
					}
				}
				if (const auto rc = ffx::Configure(context, config); rc != ffx::ReturnCode::Ok)
					logger::warn("[FSR FG] Configure failed: {}", Ffx::ReturnCodeName(rc));

				if (!p.generate)
					return;

				ffx::DispatchDescFrameGenerationPrepareV2 prepare{};
				prepare.commandList = p.list;
				prepare.frameID = p.frameID;
				prepare.flags = 0;
				prepare.renderSize = { p.renderWidth, p.renderHeight };
				prepare.motionVectorScale = { static_cast<float>(p.renderWidth), static_cast<float>(p.renderHeight) };
				prepare.jitterOffset = { p.jitterX, p.jitterY };
				prepare.frameTimeDelta = p.frameTimeMs;
				prepare.reset = p.reset;
				prepare.cameraNear = p.camera.nearPlane;
				prepare.cameraFar = p.camera.farPlane;
				prepare.cameraFovAngleVertical = p.camera.fovVerticalRad;
				prepare.viewSpaceToMetersFactor = 0.01428222656f;
				prepare.depth = ffxApiGetResourceDX12(p.depth);
				prepare.motionVectors = ffxApiGetResourceDX12(p.motion);
				std::copy_n(p.camera.position, 3, prepare.cameraPosition);
				std::copy_n(p.camera.up, 3, prepare.cameraUp);
				std::copy_n(p.camera.right, 3, prepare.cameraRight);
				std::copy_n(p.camera.forward, 3, prepare.cameraForward);
				if (const auto rc = ffx::Dispatch(context, prepare); rc != ffx::ReturnCode::Ok)
					logger::warn("[FSR FG] Prepare failed: {}", Ffx::ReturnCodeName(rc));
			}

			void OnSimulationStart(std::uint64_t) override
			{
				if (!antiLag2Ready)
					return;
				const bool enable = Config::Get().reflexMode.load() != 0;
				AMD::AntiLag2DX12::Update(&antiLag2, enable, 0);
			}

			void OnCommandListExecuted() override
			{
				if (antiLag2Ready && Config::Get().reflexMode.load() != 0)
					AMD::AntiLag2DX12::MarkEndOfFrameRendering(&antiLag2);
			}

			std::string ProviderName() const override { return provider; }

		private:
			bool CreateContext()
			{
				if (context) {
					ffx::DestroyContext(context);
					context = nullptr;
				}
				ffx::CreateContextDescFrameGeneration create{};
				create.displaySize = { desc.Width, desc.Height };
				create.maxRenderSize = create.displaySize;
				create.flags = FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT;
				create.backBufferFormat = ffxApiGetSurfaceFormatDX12(desc.Format);
				ffx::CreateBackendDX12Desc backend{};
				backend.device = device.get();
				const auto rc = ffx::CreateContext(context, nullptr, create, backend);
				if (rc != ffx::ReturnCode::Ok) {
					logger::error("[FSR FG] Context failed: {}", Ffx::ReturnCodeName(rc));
					context = nullptr;
					return false;
				}
				provider = "FSR FG " + Ffx::ProviderName(context);
				logger::info("[FSR FG] Context created {}x{}: {}", desc.Width, desc.Height, provider);
				return true;
			}

			// The FFX swap chain the proxy presents on (owned by the proxy once returned).
			IDXGISwapChain4* swapChain() const { return createdSwapChain; }

			winrt::com_ptr<ID3D12Device> device;
			DXGI_SWAP_CHAIN_DESC1 desc{};
			ffx::Context swapChainContext = nullptr;
			ffx::Context context = nullptr;
			IDXGISwapChain4* createdSwapChain = nullptr;
			IDXGIFactory2* createdFactory = nullptr;
			std::uint32_t presentCount = 0;
			AMD::AntiLag2DX12::Context antiLag2{};
			bool antiLag2Ready = false;
			std::string provider = "FSR FG";
		};
	}

	std::unique_ptr<IUpscaler> CreateFsrUpscaler(bool a_ldr)
	{
		if (!Ffx::IsLoaded())
			return nullptr;
		return std::make_unique<FsrUpscaler>(a_ldr);
	}

	std::unique_ptr<IFrameGen> CreateFsrFrameGen()
	{
		if (!Ffx::HasFrameGeneration())
			return nullptr;
		return std::make_unique<FsrFrameGen>();
	}
}
