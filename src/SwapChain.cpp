#include "FSR4Probe.h"
#include "SwapChain.h"

#include "Config.h"
#include "Diagnostics.h"
#include "Ffx.h"
#include "Game.h"
#include "OptiScalerBridge.h"

#include <d3dx12/d3dx12.h>
#include <unordered_map>

namespace SwapChain
{
	namespace
	{
		winrt::com_ptr<IDXGIFactory4> dxgiFactory;
		winrt::com_ptr<IDXGISwapChain4> swapChain;  // the frame generator's swap chain
		DXGI_SWAP_CHAIN_DESC1 desc{};
		HWND window = nullptr;
		std::array<winrt::com_ptr<ID3D12Resource>, 2> buffers;

		Interop::SharedTexture backBuffer;  // what the game renders into (GetBuffer(0))
		Interop::SharedTexture hudLess;     // scene before UI

		std::unique_ptr<Backends::IFrameGen> frameGen;

		FrameInputs inputs;
		std::uint64_t frameID = 0;
		bool active = false;
		bool hudLessValid = false;
		bool wasGenerating = false;
		bool wasMenuFallback = false;
		bool simStartedThisFrame = false;
		bool renderSubmitStartedThisFrame = false;
		std::uint32_t activeKind = 0;  // generator that actually runs: 0 FSR FG, 1 XeFG, 2 DLSS-G
		std::uint32_t failedFgMask = 0;
		std::uint32_t lastRequestedFg = UINT32_MAX;

		// Present scaling (ENB "render smaller"): game-facing buffers at the render size.
		struct
		{
			bool on = false;
			std::uint32_t displayWidth = 0, displayHeight = 0, renderWidth = 0, renderHeight = 0;
		} scale;
		std::uint32_t gameWidth = 0, gameHeight = 0;  // size of the buffers the game renders into
		std::unique_ptr<Backends::IUpscaler> presentUpscaler;
		std::uint32_t presentUpscalerKind = ~0u;
		bool presentUpscalerFailed = false;
		bool presentHistoryValid = false;
		Interop::SharedTexture uiMask;                 // render size, R8: where the UI is (FSR reactive mask)
		winrt::com_ptr<ID3D12Resource> scaled;         // display size, FSR output (UAV), copied to the real buffer
		winrt::com_ptr<ID3D12Resource> presentDepth, presentMotion;  // render size zeros, when the world was not rendered
		winrt::com_ptr<ID3D11ComputeShader> uiMaskCS;

		// Sharp UI (ENB, render smaller): scene enlarged before the UI, UI drawn at full size.
		Interop::SharedTexture full;       // display size: upscaled scene, then the UI on top
		Interop::SharedTexture fullScene;  // display size: upscaled scene without UI (frame generation's HUD-less)
		winrt::com_ptr<ID3D11RenderTargetView1> fullRtv1;
		winrt::com_ptr<ID3D11ShaderResourceView1> fullSrv1;
		winrt::com_ptr<ID3D11ComputeShader> compositeCS;
		winrt::com_ptr<ID3D11SamplerState> linearSampler;
		winrt::com_ptr<ID3D11Buffer> compositeCB;
		bool preUiDone = false;
		std::uint32_t uiStartsThisFrame = 0;
		bool loggedUiStarts = false;

		// FSR4Diag probe (optional diagnostics plugin).
		std::atomic<FSR4Probe::Callback> probe{ nullptr };
		Interop::SharedTexture probeFinal;  // whole-frame FSR output, kept for the probe (display size)
		bool probeFinalValid = false;
		std::uint64_t probeIndex = 0;

		void RunProbe(bool a_sharpUi)
		{
			auto cb = probe.load();
			if (!cb)
				return;
			if (scale.on && !a_sharpUi && !probeFinal)
				probeFinal.Create(desc.Width, desc.Height, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, "FSR4 probe final");
			const bool previous = !a_sharpUi && probeFinalValid && probeFinal;
			if (previous)
				Interop::D3D12ToD3D11();  // the previous frame's D3D12 copy must be finished
			FSR4Probe::Frame f{};
			f.version = FSR4Probe::kVersion;
			f.context = Interop::Context11();
			f.smallFrame = backBuffer.tex11.get();
			f.smallPreUi = hudLessValid ? hudLess.tex11.get() : nullptr;
			f.scenePreUi = a_sharpUi ? fullScene.tex11.get() : nullptr;
			f.final = a_sharpUi ? full.tex11.get() : previous ? probeFinal.tex11.get() : nullptr;
			f.gameWidth = gameWidth;
			f.gameHeight = gameHeight;
			f.displayWidth = desc.Width;
			f.displayHeight = desc.Height;
			if (auto* state = RE::BSGraphics::State::GetSingleton()) {
				f.stateWidth = state->screenWidth;
				f.stateHeight = state->screenHeight;
				f.viewportWidth = state->frameBufferViewport[0];
				f.viewportHeight = state->frameBufferViewport[1];
			}
			f.jitterX = inputs.jitterX;
			f.jitterY = inputs.jitterY;
			f.presentScaling = scale.on ? 1u : 0u;
			f.sharpUi = a_sharpUi ? 1u : 0u;
			f.worldValid = inputs.valid ? 1u : 0u;
			f.finalIsPrevious = previous ? 1u : 0u;
			f.presentIndex = probeIndex++;
			cb(&f);
		}
		// Scaleform keeps a pixel viewport per menu movie, set for the small size at startup; for the
		// full-size UI pass each one is scaled up, then put back.
		std::vector<std::pair<RE::GPtr<RE::GFxMovieView>, RE::GViewport>> savedViewports;
		struct
		{
			bool swapped = false;
			ID3D11Texture2D* texture = nullptr;
			ID3D11RenderTargetView* rtv = nullptr;
			ID3D11ShaderResourceView* srv = nullptr;
			ID3D11UnorderedAccessView* uav = nullptr;
			REX::W32::ID3D11RenderTargetView1* windowRtv = nullptr;
			REX::W32::ID3D11ShaderResourceView1* windowSrv = nullptr;
			std::uint32_t screenW = 0, screenH = 0, viewW = 0, viewH = 0;
		} savedFb;

		// Things drawn into the small back buffer after the UI pass (ENB's window, SKSE Menu Framework) are
		// laid over the full-size frame: wherever the small buffer differs from its HUD-less copy.
		constexpr const char* kCompositeHLSL = R"(
cbuffer CB : register(b0) { float2 InvFull; float2 Pad; };
Texture2D<float4> Small : register(t0);
Texture2D<float4> SmallScene : register(t1);
SamplerState Linear : register(s0);
RWTexture2D<float4> Full : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	float2 uv = (id.xy + 0.5) * InvFull;
	float4 a = Small.SampleLevel(Linear, uv, 0);
	float4 b = SmallScene.SampleLevel(Linear, uv, 0);
	float3 d = abs(a.rgb - b.rgb);
	float w = saturate((max(d.r, max(d.g, d.b)) - 0.01) * 25.0);
	if (w > 0.0)
		Full[id.xy] = lerp(Full[id.xy], a, w);
}
)";

		bool EnsureSharpUiResources()
		{
			if (full && fullScene && compositeCS)
				return true;
			constexpr UINT bind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
			if (!full.Create(desc.Width, desc.Height, DXGI_FORMAT_R8G8B8A8_UNORM, bind, "FSR4 full-size frame") ||
				!fullScene.Create(desc.Width, desc.Height, DXGI_FORMAT_R8G8B8A8_UNORM, bind, "FSR4 full-size scene"))
				return false;
			fullRtv1 = full.rtv.try_as<ID3D11RenderTargetView1>();
			fullSrv1 = full.srv.try_as<ID3D11ShaderResourceView1>();
			auto* device = Interop::Device11();
			if (auto blob = Interop::Compile(kCompositeHLSL, "main", "cs_5_0", "late composite"))
				device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, compositeCS.put());
			D3D11_SAMPLER_DESC sd{};
			sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			sd.MaxLOD = D3D11_FLOAT32_MAX;
			device->CreateSamplerState(&sd, linearSampler.put());
			D3D11_BUFFER_DESC bd{ 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
			device->CreateBuffer(&bd, nullptr, compositeCB.put());
			return compositeCS && linearSampler && compositeCB;
		}

		void ScaleMovieViewports(float a_sx, float a_sy)
		{
			savedViewports.clear();
			auto* ui = RE::UI::GetSingleton();
			if (!ui)
				return;
			for (auto& menu : ui->menuStack) {
				if (!menu || !menu->uiMovie)
					continue;
				RE::GViewport vp;
				menu->uiMovie->GetViewport(&vp);
				if (vp.bufferWidth <= 0 || static_cast<std::uint32_t>(vp.bufferWidth) >= desc.Width)
					continue;  // already full size (or not a screen movie)
				savedViewports.emplace_back(menu->uiMovie, vp);
				RE::GViewport big = vp;
				auto sx = [&](std::int32_t v) { return static_cast<std::int32_t>(std::lround(static_cast<float>(v) * a_sx)); };
				auto sy = [&](std::int32_t v) { return static_cast<std::int32_t>(std::lround(static_cast<float>(v) * a_sy)); };
				big.bufferWidth = static_cast<std::int32_t>(desc.Width);
				big.bufferHeight = static_cast<std::int32_t>(desc.Height);
				big.left = sx(vp.left);
				big.top = sy(vp.top);
				big.width = sx(vp.width);
				big.height = sy(vp.height);
				big.scissorLeft = sx(vp.scissorLeft);
				big.scissorTop = sy(vp.scissorTop);
				big.scissorWidth = sx(vp.scissorWidth);
				big.scissorHeight = sy(vp.scissorHeight);
				menu->uiMovie->SetViewport(big);
			}
		}

		void RestoreMovieViewports()
		{
			for (auto& [movie, vp] : savedViewports) {
				if (movie)
					movie->SetViewport(vp);
			}
			savedViewports.clear();
		}

		void RestoreFramebuffer()
		{
			RestoreMovieViewports();
			if (!savedFb.swapped)
				return;
			auto& fb = Game::RT(RE::RENDER_TARGETS::kFRAMEBUFFER);
			fb.texture = savedFb.texture;
			fb.RTV = savedFb.rtv;
			fb.SRV = savedFb.srv;
			fb.UAV = savedFb.uav;
			auto& window = Game::Renderer()->renderWindows[0];
			window.renderView = savedFb.windowRtv;
			window.resourceView = savedFb.windowSrv;
			auto* state = RE::BSGraphics::State::GetSingleton();
			state->screenWidth = savedFb.screenW;
			state->screenHeight = savedFb.screenH;
			state->frameBufferViewport[0] = savedFb.viewW;
			state->frameBufferViewport[1] = savedFb.viewH;
			savedFb.swapped = false;
			// The viewport was widened for the UI pass; the next frame's scene must render at the small size again.
			if (auto* renderer = RE::BSGraphics::Renderer::GetSingleton())
				renderer->UpdateViewPort(0, 0, true);
		}

		void CompositeLate()
		{
			auto* ctx = Interop::Context11();
			Interop::StateBackup backup(ctx);
			const float cb[4]{ 1.0f / static_cast<float>(desc.Width), 1.0f / static_cast<float>(desc.Height), 0.0f, 0.0f };
			ctx->UpdateSubresource(compositeCB.get(), 0, nullptr, cb, 0, 0);
			ID3D11ShaderResourceView* srvs[] = { backBuffer.srv.get(), hudLess.srv.get() };
			ID3D11UnorderedAccessView* uavs[] = { full.uav.get() };
			ID3D11Buffer* cbs[] = { compositeCB.get() };
			ID3D11SamplerState* samplers[] = { linearSampler.get() };
			ctx->OMSetRenderTargets(0, nullptr, nullptr);
			ctx->CSSetShader(compositeCS.get(), nullptr, 0);
			ctx->CSSetConstantBuffers(0, 1, cbs);
			ctx->CSSetShaderResources(0, 2, srvs);
			ctx->CSSetSamplers(0, 1, samplers);
			ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
			ctx->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);
			ID3D11ShaderResourceView* nullSrv[2]{};
			ID3D11UnorderedAccessView* nullUav[1]{};
			ctx->CSSetShaderResources(0, 2, nullSrv);
			ctx->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
		}

		bool EnsurePresentUpscaler()
		{
			const bool optiActive = OptiScalerBridge::IsActive();
			const std::uint32_t wanted = optiActive ? 0u : std::min<std::uint32_t>(Config::Get().enbUpscalerBackend.load(), 1u);
			const bool versionChanged = !optiActive && Config::upscalerVersionDirty.exchange(false);
			if (wanted != presentUpscalerKind || (versionChanged && wanted == 0u)) {
				if (presentUpscaler) {
					Interop::WaitIdle();
					presentUpscaler.reset();
				}
				presentUpscalerFailed = false;
				presentHistoryValid = false;
			}
			if (!presentUpscaler && !presentUpscalerFailed) {
				presentUpscaler = (wanted == 1u) ? Backends::CreateXessUpscaler(true) : Backends::CreateFsrUpscaler(true);
				if (!presentUpscaler || !presentUpscaler->Create(Interop::Device12(), desc.Width, desc.Height)) {
					presentUpscaler.reset();
					if (wanted == 1u) {
						logger::warn("[Scale] Intel XeSS unavailable for ENB upscale; falling back to AMD FSR");
						presentUpscaler = Backends::CreateFsrUpscaler(true);
						if (presentUpscaler && !presentUpscaler->Create(Interop::Device12(), desc.Width, desc.Height))
							presentUpscaler.reset();
					}
				}
				presentUpscalerKind = wanted;
				if (!presentUpscaler) {
					presentUpscalerFailed = true;
					logger::error("[Scale] Upscaler could not be created for the ENB upscale; falling back to stretched presentation");
					auto& status = Config::GetStatus();
					std::scoped_lock lock(status.mutex);
					status.lastError = "Render smaller: upscaler unavailable (stretching frame; see log)";
				} else {
					auto& status = Config::GetStatus();
					std::scoped_lock lock(status.mutex);
					status.upscalerProvider = presentUpscaler->ProviderName();
				}
			}
			return presentUpscaler != nullptr;
		}

		// FSR: small frame (render size) -> a_output (display size), recorded into a_list.
		bool RecordPresentUpscale(ID3D12GraphicsCommandList* a_list, ID3D12Resource* a_output, bool a_withUiMask)
		{
			const bool world = inputs.valid;
			auto* color = backBuffer.res12.get();
			auto* depth = world ? inputs.depth : presentDepth.get();
			auto* motion = world ? inputs.motion : presentMotion.get();
			ID3D12Resource* reads[] = { color, uiMask.res12.get(), depth, motion };
			for (auto* r : reads)
				Interop::Transition(a_list, r, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			Interop::Transition(a_list, a_output, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bool ok = false;
			if (presentUpscaler) {
				Backends::UpscaleParams up;
				up.list = a_list;
				up.color = color;
				up.depth = depth;
				up.motion = motion;
				up.reactive = uiMask.res12.get();  // cleared when there is no UI in the image
				up.output = a_output;
				up.renderWidth = gameWidth;
				up.renderHeight = gameHeight;
				up.displayWidth = desc.Width;
				up.displayHeight = desc.Height;
				up.jitterX = world ? inputs.jitterX : 0.0f;
				up.jitterY = world ? inputs.jitterY : 0.0f;
				up.sharpness = OptiScalerBridge::IsActive() ? 0.0f : Config::Get().enbSharpness.load();
				up.frameTimeMs = Game::DeltaTime() * 1000.0f;
				up.reset = !world || inputs.reset || !presentHistoryValid;  // no world: plain spatial upscale
				up.camera = inputs.camera;
				ok = presentUpscaler->Dispatch(up);
				presentHistoryValid = ok && world;
			}
			(void)a_withUiMask;
			for (auto* r : reads)
				Interop::Transition(a_list, r, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
			Interop::Transition(a_list, a_output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
			return ok;
		}

		constexpr const char* kUiMaskHLSL = R"(
Texture2D<float4> Final : register(t0);
Texture2D<float4> Scene : register(t1);
RWTexture2D<float> Mask : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	float3 d = abs(Final[id.xy].rgb - Scene[id.xy].rgb);
	Mask[id.xy] = max(d.r, max(d.g, d.b)) > 0.004 ? 0.9 : 0.0;
}
)";

		winrt::com_ptr<ID3D12Resource> MakeTexture12(std::uint32_t a_w, std::uint32_t a_h, DXGI_FORMAT a_format, D3D12_RESOURCE_FLAGS a_flags, const wchar_t* a_name)
		{
			winrt::com_ptr<ID3D12Resource> res;
			const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);  // zero-initialised
			const auto rd = CD3DX12_RESOURCE_DESC::Tex2D(a_format, a_w, a_h, 1, 1, 1, 0, a_flags);
			if (SUCCEEDED(Interop::Device12()->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(res.put()))))
				res->SetName(a_name);
			return res;
		}

		// ---- Native-resolution UI under ENB (render smaller) ----------------------------------------------------
		// ENB sends the game's UI into its own texture ("HDR::UiTexture") and lays it over the frame at present.
		// While rendering smaller, that texture's bindings are sent on to a display-size layer of ours: the UI
		// rasterises at full resolution, FSR upscales the UI-free ENB frame, and the layer is composited on top.
		// (Same approach as PureDark's Skyrim-Upscaler and Theo's Render Pipeline.) The hooks sit on the real
		// D3D11 context, below ENB, and only act while that texture is bound.
		using OMSetRenderTargets_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView* const*, ID3D11DepthStencilView*);
		using OMSetBlendState_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11BlendState*, const FLOAT[4], UINT);
		using RSSetViewports_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_VIEWPORT*);
		using RSSetScissorRects_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, const D3D11_RECT*);
		using ClearDepthStencilView_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
		using OMGetRenderTargets_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, ID3D11RenderTargetView**, ID3D11DepthStencilView**);
		using OMGetBlendState_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11BlendState**, FLOAT[4], UINT*);
		using RSGetViewports_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT*, D3D11_VIEWPORT*);
		using RSGetScissorRects_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT*, D3D11_RECT*);

		struct NativeUi
		{
			bool hooked = false;
			ID3D11DeviceContext* context = nullptr;
			OMSetRenderTargets_t omSetRenderTargets = nullptr;
			OMSetBlendState_t omSetBlendState = nullptr;
			RSSetViewports_t rsSetViewports = nullptr;
			RSSetScissorRects_t rsSetScissorRects = nullptr;
			ClearDepthStencilView_t clearDepthStencilView = nullptr;
			// The game's own context is ENB's wrapper, which sends some calls (draws, depth/stencil clears) to the
			// GPU past the hooks above. Scaleform clears the stencil before every mask through it.
			ID3D11DeviceContext* gameContext = nullptr;
			ClearDepthStencilView_t gameClearDepthStencilView = nullptr;
			bool gameHookTried = false;
			OMGetRenderTargets_t omGetRenderTargets = nullptr;
			OMGetBlendState_t omGetBlendState = nullptr;
			RSGetViewports_t rsGetViewports = nullptr;
			RSGetScissorRects_t rsGetScissorRects = nullptr;
			winrt::com_ptr<ID3D11RenderTargetView> gameRtv;  // what the UI pass bound (we report it back)

			winrt::com_ptr<ID3D11Resource> enbUi;  // ENB's UI texture (held so the pointer stays unique)
			winrt::com_ptr<ID3D11Resource> source; // what the UI pass draws into: ENB's UI texture or the back buffer
			bool uiWindow = false;                 // between the UI start and present: probe bindings by name
			bool loggedFound = false;

			winrt::com_ptr<ID3D11Texture2D> layer;  // display size, transparent each frame
			winrt::com_ptr<ID3D11RenderTargetView> layerRtv;
			winrt::com_ptr<ID3D11ShaderResourceView> layerSrv;
			winrt::com_ptr<ID3D11Texture2D> depth;  // display-size depth-stencil for UI masks
			winrt::com_ptr<ID3D11DepthStencilView> depthDsv;
			winrt::com_ptr<ID3D11ComputeShader> composeCS;
			bool failed = false;

			bool bound = false;                    // our layer is the bound target
			bool drawn = false;                    // the UI drew into the layer this frame
			bool preUpscaled = false;              // back-buffer UI: the scene was upscaled into 'full' first, the UI draws onto it
			bool inside = false;                   // our own D3D11 calls: hooks pass straight through
			bool displaySpace = false;             // the bound viewport is already display-sized (an ImGui overlay): don't scale it
			ID3D11RenderTargetView* target = nullptr;  // what the redirect binds (layer or 'full')
			winrt::com_ptr<ID3D11ComputeShader> stretchCS;
			// The game's scene depth, copied into the display-size substitute at the start of the UI pass.
			winrt::com_ptr<ID3D11Texture2D> depthCopy;
			winrt::com_ptr<ID3D11ShaderResourceView> depthCopySrv;
			winrt::com_ptr<ID3D11VertexShader> depthVS;
			winrt::com_ptr<ID3D11PixelShader> depthPS;
			winrt::com_ptr<ID3D11DepthStencilState> depthWrite;
			winrt::com_ptr<ID3D11RasterizerState> depthRaster;
			bool depthCopyFailed = false;
			ID3D11DepthStencilView* gameDsv = nullptr;
			float sx = 1.0f, sy = 1.0f;

			// What the game last asked for (unscaled); applied scaled while the layer is bound.
			std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
			UINT viewportCount = 0;
			std::array<D3D11_RECT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> scissors{};
			UINT scissorCount = 0;
			ID3D11BlendState* blend = nullptr;  // not owned: the game keeps its blend states
			FLOAT blendFactor[4]{ 1.0f, 1.0f, 1.0f, 1.0f };
			UINT sampleMask = 0xFFFFFFFF;
			std::unordered_map<ID3D11BlendState*, winrt::com_ptr<ID3D11BlendState>> coverage;
		} nui;

		struct
		{
			RE::BSGraphics::ScreenSize saved{};
			bool active = false;
			bool logged = false;
		} uiScreenSize;

		RE::BSGraphics::ScreenSize* ScreenSizeGlobal()
		{
			static REL::Relocation<RE::BSGraphics::ScreenSize*> size{ RELOCATION_ID(525002, 411483) };
			return size.get();
		}

		void RestoreUiScreenSize()
		{
			if (!uiScreenSize.active)
				return;
			if (auto* size = ScreenSizeGlobal())
				*size = uiScreenSize.saved;
			uiScreenSize.active = false;
		}

		constexpr const char* kComposeUiHLSL = R"(
Texture2D<float4> Ui : register(t0);
RWTexture2D<float4> Full : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	float4 u = Ui[id.xy];
	if (u.a <= 0.0 && max(u.r, max(u.g, u.b)) <= 0.0)
		return;
	float4 s = Full[id.xy];
	Full[id.xy] = float4(u.rgb + s.rgb * (1.0 - saturate(u.a)), 1.0);
}
)";

		bool NativeUiWanted() { return scale.on && Config::Get().enbSharpUI.load(); }

		bool IsEnbUiTexture(ID3D11Resource* a_res)
		{
			if (!a_res)
				return false;
			if (nui.enbUi && a_res == nui.enbUi.get())
				return true;
			if (!nui.uiWindow)
				return false;
			std::array<char, 64> name{};
			UINT length = static_cast<UINT>(name.size());
			if (FAILED(a_res->GetPrivateData(WKPDID_D3DDebugObjectName, &length, name.data())) || length > name.size())
				length = 0;
			std::string_view actual(name.data(), length);
			if (!actual.empty() && actual.back() == '\0')
				actual.remove_suffix(1);
			if (actual != "HDR::UiTexture")
				return false;
			nui.enbUi.copy_from(a_res);
			nui.layer = nullptr;  // (re)create for this texture's format
			if (!nui.loggedFound) {
				nui.loggedFound = true;
				logger::info("[Scale] ENB UI texture found: HUD and menus are drawn at {}x{} and laid over the upscaled frame", desc.Width, desc.Height);
			}
			return true;
		}

		// Main menu / loading screens: no motion vectors or depth to accumulate, so temporal FSR/XeSS
		// is skipped. Apply Catmull-Rom resampling with luma-guided FXAA edge smoothing on high-contrast
		// silhouettes so 720p/50% loading-screen 3D models look anti-aliased instead of jagged.
		constexpr const char* kStretchHLSL = R"(
cbuffer CB : register(b0) { float2 InvFull; float2 SrcSize; };
Texture2D<float4> Src : register(t0);
SamplerState Linear : register(s0);
RWTexture2D<float4> Full : register(u0);
float4 S(float2 uv) { return Src.SampleLevel(Linear, uv, 0); }
float Luma(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
	float2 uv = (id.xy + 0.5) * InvFull;
	float2 rcpSrc = 1.0 / SrcSize;

	// Crisp 9-tap Catmull-Rom resample.
	float2 pos = uv * SrcSize;
	float2 tc = floor(pos - 0.5) + 0.5;
	float2 f = pos - tc;
	float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
	float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
	float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
	float2 w3 = f * f * (-0.5 + 0.5 * f);
	float2 w12 = w1 + w2;
	float2 t0 = (tc - 1.0) * rcpSrc;
	float2 t3 = (tc + 2.0) * rcpSrc;
	float2 t12 = (tc + w2 / w12) * rcpSrc;
	float3 cr = (S(float2(t0.x, t0.y)) * w0.x * w0.y + S(float2(t12.x, t0.y)) * w12.x * w0.y + S(float2(t3.x, t0.y)) * w3.x * w0.y
	           + S(float2(t0.x, t12.y)) * w0.x * w12.y + S(float2(t12.x, t12.y)) * w12.x * w12.y + S(float2(t3.x, t12.y)) * w3.x * w12.y
	           + S(float2(t0.x, t3.y)) * w0.x * w3.y + S(float2(t12.x, t3.y)) * w12.x * w3.y + S(float2(t3.x, t3.y)) * w3.x * w3.y).rgb;

	// Fast luma-guided FXAA along high-contrast source edges to smooth jagged loading-screen silhouettes.
	float lNW = Luma(S(uv + float2(-1.0, -1.0) * rcpSrc).rgb);
	float lNE = Luma(S(uv + float2( 1.0, -1.0) * rcpSrc).rgb);
	float lSW = Luma(S(uv + float2(-1.0,  1.0) * rcpSrc).rgb);
	float lSE = Luma(S(uv + float2( 1.0,  1.0) * rcpSrc).rgb);
	float lM  = Luma(cr);
	float lMin = min(lM, min(min(lNW, lNE), min(lSW, lSE)));
	float lMax = max(lM, max(max(lNW, lNE), max(lSW, lSE)));
	float lRange = lMax - lMin;

	float3 outCol = cr;
	if (lRange > max(0.04, lMax * 0.125)) {
		float2 dir = float2(-((lNW + lNE) - (lSW + lSE)), (lNW + lSW) - (lNE + lSE));
		float dirReduce = max((lNW + lNE + lSW + lSE) * 0.03125, 1.0 / 128.0);
		float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
		dir = clamp(dir * rcpDirMin, float2(-4.0, -4.0), float2(4.0, 4.0)) * rcpSrc;
		float3 rgbA = 0.5 * (S(uv + dir * (1.0 / 3.0 - 0.5)).rgb + S(uv + dir * (2.0 / 3.0 - 0.5)).rgb);
		float3 rgbB = 0.5 * rgbA + 0.25 * (S(uv + dir * -0.5).rgb + S(uv + dir * 0.5).rgb);
		float lB = Luma(rgbB);
		outCol = (lB < lMin || lB > lMax) ? rgbA : rgbB;
	}
	Full[id.xy] = float4(saturate(outCol), 1.0);
}
)";

		bool StretchToFull(ID3D11DeviceContext* a_ctx)
		{
			if (!nui.stretchCS) {
				if (auto blob = Interop::Compile(kStretchHLSL, "main", "cs_5_0", "menu stretch"))
					Interop::Device11()->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, nui.stretchCS.put());
				if (!nui.stretchCS)
					return false;
			}
			if (!backBuffer.srv)
				return false;
			const float cb[4]{ 1.0f / static_cast<float>(desc.Width), 1.0f / static_cast<float>(desc.Height),
				static_cast<float>(gameWidth), static_cast<float>(gameHeight) };
			a_ctx->UpdateSubresource(compositeCB.get(), 0, nullptr, cb, 0, 0);
			ID3D11ShaderResourceView* srvs[] = { backBuffer.srv.get() };
			ID3D11UnorderedAccessView* uavs[] = { full.uav.get() };
			ID3D11Buffer* cbs[] = { compositeCB.get() };
			ID3D11SamplerState* samplers[] = { linearSampler.get() };
			a_ctx->CSSetShader(nui.stretchCS.get(), nullptr, 0);
			a_ctx->CSSetConstantBuffers(0, 1, cbs);
			a_ctx->CSSetShaderResources(0, 1, srvs);
			a_ctx->CSSetSamplers(0, 1, samplers);
			a_ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
			a_ctx->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);
			ID3D11ShaderResourceView* nullSrv[1]{};
			ID3D11UnorderedAccessView* nullUav[1]{};
			a_ctx->CSSetShaderResources(0, 1, nullSrv);
			a_ctx->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
			return true;
		}

		// Back-buffer UI: before the first UI draw, upscale the finished scene into 'full' (FSR, or a plain
		// resample in menus), keep a UI-free copy for frame generation, then let the UI draw straight onto
		// it. The UI then blends against the real scene, so every Scaleform blend mode behaves as without scaling.
		bool PreUpscaleForUi(ID3D11DeviceContext* a_ctx)
		{
			if (!EnsurePresentUpscaler() || !EnsureSharpUiResources())
				return false;
			nui.inside = true;
			bool ok = false;
			{
				Interop::StateBackup backup(a_ctx);
				a_ctx->OMSetRenderTargets(0, nullptr, nullptr);
				if (!inputs.valid || Game::MenuScene()) {
					ok = StretchToFull(a_ctx);
					presentHistoryValid = false;
				} else {
					const float zero[4]{};
					a_ctx->ClearUnorderedAccessViewFloat(uiMask.uav.get(), zero);  // no UI in the image: nothing reactive
					Interop::D3D11ToD3D12();
					auto* list = Interop::BeginCommandList(Interop::kScopeUpscale);
					ok = RecordPresentUpscale(list, full.res12.get(), false);
					Interop::ExecuteCommandList();
					Interop::D3D12ToD3D11();
				}
				if (ok)
					a_ctx->CopyResource(fullScene.tex11.get(), full.tex11.get());
			}
			nui.inside = false;
			FSR4_TRACE_ONCE("[Scale] Native UI: scene upscaled before the UI pass; the UI draws onto it at display size");
			return ok;
		}

		void ScaleViewports(std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE>& a_vps)
		{
			if (nui.displaySpace)
				return;
			for (UINT i = 0; i < nui.viewportCount; ++i) {
				a_vps[i].TopLeftX *= nui.sx;
				a_vps[i].TopLeftY *= nui.sy;
				a_vps[i].Width *= nui.sx;
				a_vps[i].Height *= nui.sy;
			}
		}

		void ScaleScissors(std::array<D3D11_RECT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE>& a_rects)
		{
			if (nui.displaySpace)
				return;
			for (UINT i = 0; i < nui.scissorCount; ++i) {
				a_rects[i].left = static_cast<LONG>(std::floor(static_cast<float>(a_rects[i].left) * nui.sx));
				a_rects[i].top = static_cast<LONG>(std::floor(static_cast<float>(a_rects[i].top) * nui.sy));
				a_rects[i].right = static_cast<LONG>(std::ceil(static_cast<float>(a_rects[i].right) * nui.sx));
				a_rects[i].bottom = static_cast<LONG>(std::ceil(static_cast<float>(a_rects[i].bottom) * nui.sy));
			}
		}

		// A viewport larger than the render size can only be meant for the display (ImGui overlays such as
		// SKSE Menu Framework size themselves from the window). Scaling it again would zoom them.
		void UpdateDisplaySpace()
		{
			nui.displaySpace = false;
			for (UINT i = 0; i < nui.viewportCount; ++i) {
				const auto& v = nui.viewports[i];
				if (v.TopLeftX + v.Width > static_cast<float>(gameWidth) + 0.5f || v.TopLeftY + v.Height > static_cast<float>(gameHeight) + 0.5f)
					nui.displaySpace = true;
			}
		}

		bool EnsureNativeUiLayer(ID3D11RenderTargetView* a_gameRtv)
		{
			if (nui.layer)
				return true;
			if (nui.failed)
				return false;
			auto* device = Interop::Device11();
			D3D11_TEXTURE2D_DESC enbDesc{};
			nui.source.as<ID3D11Texture2D>()->GetDesc(&enbDesc);
			D3D11_RENDER_TARGET_VIEW_DESC rtvDesc{};
			a_gameRtv->GetDesc(&rtvDesc);
			D3D11_TEXTURE2D_DESC d{};
			d.Width = desc.Width;
			d.Height = desc.Height;
			d.MipLevels = d.ArraySize = 1;
			d.Format = enbDesc.Format;
			d.SampleDesc = { 1, 0 };
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
			D3D11_RENDER_TARGET_VIEW_DESC rd{};
			rd.Format = rtvDesc.Format;
			rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
			D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
			sd.Format = rtvDesc.Format;
			sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
			sd.Texture2D.MipLevels = 1;
			D3D11_TEXTURE2D_DESC dd = d;
			dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
			dd.BindFlags = D3D11_BIND_DEPTH_STENCIL;
			bool ok = SUCCEEDED(device->CreateTexture2D(&d, nullptr, nui.layer.put())) &&
			          SUCCEEDED(device->CreateRenderTargetView(nui.layer.get(), &rd, nui.layerRtv.put())) &&
			          SUCCEEDED(device->CreateShaderResourceView(nui.layer.get(), &sd, nui.layerSrv.put())) &&
			          SUCCEEDED(device->CreateTexture2D(&dd, nullptr, nui.depth.put())) &&
			          SUCCEEDED(device->CreateDepthStencilView(nui.depth.get(), nullptr, nui.depthDsv.put()));
			if (ok && !nui.composeCS) {
				if (auto blob = Interop::Compile(kComposeUiHLSL, "main", "cs_5_0", "native UI compose"))
					device->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, nui.composeCS.put());
				ok = static_cast<bool>(nui.composeCS);
			}
			if (!ok) {
				nui.layer = nullptr;
				nui.failed = true;
				logger::error("[Scale] Native-resolution UI layer could not be created (format {}); the UI stays in the frame", static_cast<int>(rtvDesc.Format));
				return false;
			}
			nui.sx = static_cast<float>(desc.Width) / static_cast<float>(enbDesc.Width ? enbDesc.Width : gameWidth);
			nui.sy = static_cast<float>(desc.Height) / static_cast<float>(enbDesc.Height ? enbDesc.Height : gameHeight);
			logger::info("[Scale] Native UI layer {}x{} (format {}), UI scale {:.3f}x{:.3f}", desc.Width, desc.Height, static_cast<int>(rtvDesc.Format), nui.sx, nui.sy);
			return true;
		}

		// UI layer alpha must be coverage for compositing: keep the colour blend, make alpha "over".
		ID3D11BlendState* CoverageBlend(ID3D11BlendState* a_state)
		{
			if (!a_state)
				return nullptr;
			// Cached: the modified copy, or null for "use the game's state unchanged". Returning that null
			// bound the default blend state (colour on, full write mask) from the second use of every
			// unmodified state on, including the colour-off state of Scaleform's mask draws: the mask
			// shapes were painted as solid boxes (magenta on the bars, cyan behind the compass).
			if (auto it = nui.coverage.find(a_state); it != nui.coverage.end())
				return it->second ? it->second.get() : a_state;
			D3D11_BLEND_DESC bd{};
			a_state->GetDesc(&bd);
			bool changed = false;
			for (auto& rt : bd.RenderTarget) {
				// Mask/stencil draws (no colour written) must not gain alpha: they became boxes.
				const bool noColour = (rt.RenderTargetWriteMask & 0x7) == 0 || (rt.SrcBlend == D3D11_BLEND_ZERO && rt.DestBlend == D3D11_BLEND_ONE);
				if (rt.BlendEnable && !noColour) {
					rt.SrcBlendAlpha = D3D11_BLEND_ONE;
					rt.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
					rt.BlendOpAlpha = D3D11_BLEND_OP_ADD;
					changed = true;
				}
			}
			winrt::com_ptr<ID3D11BlendState> fixedState;
			if (changed)
				Interop::Device11()->CreateBlendState(&bd, fixedState.put());
			auto* result = fixedState ? fixedState.get() : a_state;
			nui.coverage[a_state] = fixedState;
			return result;
		}

		void ApplyScaledState(ID3D11DeviceContext* a_ctx)
		{
			if (nui.viewportCount) {
				auto scaled = nui.viewports;
				ScaleViewports(scaled);
				nui.rsSetViewports(a_ctx, nui.viewportCount, scaled.data());
			}
			if (nui.scissorCount) {
				auto scaled = nui.scissors;
				ScaleScissors(scaled);
				nui.rsSetScissorRects(a_ctx, nui.scissorCount, scaled.data());
			}
			const auto* cov = CoverageBlend(nui.blend);
			nui.omSetBlendState(a_ctx, const_cast<ID3D11BlendState*>(cov), nui.blendFactor, nui.sampleMask);
		}

		// The UI pass draws either into ENB's UI texture (newer ENB) or straight into the game's back buffer
		// (ENB has already finished the frame by then, so after the UI starts only the UI writes to it).
		bool IsUiTarget(ID3D11Resource* a_res)
		{
			if (!a_res)
				return false;
			if (nui.uiWindow && backBuffer.tex11 && a_res == backBuffer.tex11.get()) {
				if (!nui.source || nui.source.get() != a_res) {
					nui.source.copy_from(a_res);
					nui.layer = nullptr;
					if (!nui.loggedFound) {
						nui.loggedFound = true;
						logger::info("[Scale] UI draws into the back buffer: HUD and menus are drawn at {}x{} and laid over the upscaled frame", desc.Width, desc.Height);
					}
				}
				return true;
			}
			if (IsEnbUiTexture(a_res)) {
				if (nui.source.get() != nui.enbUi.get()) {
					nui.source = nui.enbUi;
					nui.layer = nullptr;
				}
				return true;
			}
			return false;
		}

		constexpr const char* kDepthCopyHLSL = R"(
cbuffer CB : register(b0) { float2 Scale; float2 Pad; };
Texture2D<float> Depth : register(t0);
float4 VS(uint id : SV_VertexID) : SV_Position
{
	float2 uv = float2((id << 1) & 2, id & 2);
	return float4(uv * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);
}
float PS(float4 pos : SV_Position) : SV_Depth
{
	return Depth.Load(int3(int2(pos.xy * Scale), 0));
}
)";

		// The UI pass tests some draws against the scene depth (its first draws use LESS_EQUAL with depth
		// writes). The substitute started at depth 1.0 everywhere, so those draws passed where the game's
		// depth hides them. Copy the game's depth into it (nearest, render size -> display size).
		void CopyGameDepth(ID3D11DeviceContext* a_ctx, ID3D11DepthStencilView* a_gameDsv)
		{
			if (!a_gameDsv || !nui.depthDsv || nui.depthCopyFailed)
				return;
			auto* device = Interop::Device11();
			winrt::com_ptr<ID3D11Resource> res;
			a_gameDsv->GetResource(res.put());
			auto tex = res.try_as<ID3D11Texture2D>();
			if (!tex)
				return;
			D3D11_TEXTURE2D_DESC gd{};
			tex->GetDesc(&gd);
			if (gd.SampleDesc.Count != 1 || (gd.Format != DXGI_FORMAT_R24G8_TYPELESS && gd.Format != DXGI_FORMAT_D24_UNORM_S8_UINT)) {
				nui.depthCopyFailed = true;
				logger::warn("[Scale] Native UI: game depth format {} ms{} can't be copied; UI depth tests use an empty depth", static_cast<int>(gd.Format), gd.SampleDesc.Count);
				return;
			}
			D3D11_TEXTURE2D_DESC cd{};
			if (nui.depthCopy)
				nui.depthCopy->GetDesc(&cd);
			if (!nui.depthCopy || cd.Width != gd.Width || cd.Height != gd.Height) {
				nui.depthCopy = nullptr;
				nui.depthCopySrv = nullptr;
				D3D11_TEXTURE2D_DESC d{};
				d.Width = gd.Width;
				d.Height = gd.Height;
				d.MipLevels = d.ArraySize = 1;
				d.Format = DXGI_FORMAT_R24G8_TYPELESS;
				d.SampleDesc = { 1, 0 };
				d.Usage = D3D11_USAGE_DEFAULT;
				d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
				D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
				sd.Format = DXGI_FORMAT_R24_UNORM_X8_TYPELESS;
				sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
				sd.Texture2D.MipLevels = 1;
				if (FAILED(device->CreateTexture2D(&d, nullptr, nui.depthCopy.put())) ||
					FAILED(device->CreateShaderResourceView(nui.depthCopy.get(), &sd, nui.depthCopySrv.put()))) {
					nui.depthCopy = nullptr;
					nui.depthCopyFailed = true;
					logger::warn("[Scale] Native UI: depth copy texture could not be created");
					return;
				}
			}
			if (!nui.depthVS) {
				auto vsb = Interop::Compile(kDepthCopyHLSL, "VS", "vs_5_0", "UI depth copy VS");
				auto psb = Interop::Compile(kDepthCopyHLSL, "PS", "ps_5_0", "UI depth copy PS");
				if (vsb)
					device->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, nui.depthVS.put());
				if (psb)
					device->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, nui.depthPS.put());
				D3D11_DEPTH_STENCIL_DESC dsd{};
				dsd.DepthEnable = TRUE;
				dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
				dsd.DepthFunc = D3D11_COMPARISON_ALWAYS;
				device->CreateDepthStencilState(&dsd, nui.depthWrite.put());
				D3D11_RASTERIZER_DESC rd{};
				rd.FillMode = D3D11_FILL_SOLID;
				rd.CullMode = D3D11_CULL_NONE;
				rd.DepthClipEnable = TRUE;
				device->CreateRasterizerState(&rd, nui.depthRaster.put());
				if (!nui.depthVS || !nui.depthPS || !nui.depthWrite || !nui.depthRaster || !compositeCB) {
					nui.depthCopyFailed = true;
					logger::warn("[Scale] Native UI: depth copy shaders could not be created");
					return;
				}
			}
			const bool wasInside = nui.inside;
			nui.inside = true;
			{
				Interop::StateBackup backup(a_ctx);
				winrt::com_ptr<ID3D11GeometryShader> gs;
				a_ctx->GSGetShader(gs.put(), nullptr, nullptr);
				a_ctx->CopyResource(nui.depthCopy.get(), tex.get());
				const float cb[4]{ static_cast<float>(gd.Width) / static_cast<float>(desc.Width), static_cast<float>(gd.Height) / static_cast<float>(desc.Height), 0.0f, 0.0f };
				a_ctx->UpdateSubresource(compositeCB.get(), 0, nullptr, cb, 0, 0);
				a_ctx->OMSetRenderTargets(0, nullptr, nui.depthDsv.get());
				const D3D11_VIEWPORT vp{ 0.0f, 0.0f, static_cast<float>(desc.Width), static_cast<float>(desc.Height), 0.0f, 1.0f };
				a_ctx->RSSetViewports(1, &vp);
				a_ctx->RSSetState(nui.depthRaster.get());
				a_ctx->OMSetDepthStencilState(nui.depthWrite.get(), 0);
				a_ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
				a_ctx->IASetInputLayout(nullptr);
				a_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
				a_ctx->VSSetShader(nui.depthVS.get(), nullptr, 0);
				a_ctx->GSSetShader(nullptr, nullptr, 0);
				a_ctx->PSSetShader(nui.depthPS.get(), nullptr, 0);
				ID3D11Buffer* cbs[] = { compositeCB.get() };
				a_ctx->PSSetConstantBuffers(0, 1, cbs);
				ID3D11ShaderResourceView* srvs[] = { nui.depthCopySrv.get() };
				a_ctx->PSSetShaderResources(0, 1, srvs);
				a_ctx->Draw(3, 0);
				ID3D11ShaderResourceView* nullSrv[1]{};
				a_ctx->PSSetShaderResources(0, 1, nullSrv);
				a_ctx->GSSetShader(gs.get(), nullptr, 0);
			}
			nui.inside = wasInside;
			FSR4_TRACE_ONCE("[Scale] Native UI: scene depth copied into the display-size UI depth buffer");
		}

		void STDMETHODCALLTYPE HookOMSetRenderTargets(ID3D11DeviceContext* a_ctx, UINT a_count, ID3D11RenderTargetView* const* a_rtvs, ID3D11DepthStencilView* a_dsv)
		{
			if (nui.inside) {
				nui.omSetRenderTargets(a_ctx, a_count, a_rtvs, a_dsv);
				return;
			}
			if (a_ctx == nui.context && NativeUiWanted() && a_count >= 1 && a_rtvs && a_rtvs[0]) {
				winrt::com_ptr<ID3D11Resource> res;
				a_rtvs[0]->GetResource(res.put());
				if (nui.uiWindow && nui.target && a_rtvs[0] == nui.target) {
					// Someone re-bound what they read back while the layer was bound: keep the redirect.
					nui.omSetRenderTargets(a_ctx, 1, &a_rtvs[0], a_dsv);
					nui.bound = true;
					ApplyScaledState(a_ctx);
					return;
				}
				if (IsUiTarget(res.get()) && EnsureNativeUiLayer(a_rtvs[0])) {
					nui.gameRtv.copy_from(a_rtvs[0]);
					if (!nui.drawn) {
						nui.preUpscaled = backBuffer.tex11 && nui.source.get() == backBuffer.tex11.get() && full.rtv && PreUpscaleForUi(a_ctx);
						nui.target = nui.preUpscaled ? full.rtv.get() : nui.layerRtv.get();
						if (!nui.preUpscaled) {
							const FLOAT clear[4]{};
							a_ctx->ClearRenderTargetView(nui.layerRtv.get(), clear);
						}
						a_ctx->ClearDepthStencilView(nui.depthDsv.get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1.0f, 0);
						if (a_dsv)
							CopyGameDepth(a_ctx, a_dsv);
						nui.drawn = true;
					}
					ID3D11RenderTargetView* target = nui.target;
					nui.omSetRenderTargets(a_ctx, 1, &target, a_dsv ? nui.depthDsv.get() : nullptr);
					if (a_dsv)
						nui.gameDsv = a_dsv;  // keep the last real one: a bind without depth must not lose it
					nui.bound = true;
					ApplyScaledState(a_ctx);
					return;
				}
			}
			if (nui.bound) {
				nui.bound = false;
				if (nui.viewportCount)
					nui.rsSetViewports(a_ctx, nui.viewportCount, nui.viewports.data());
				if (nui.scissorCount)
					nui.rsSetScissorRects(a_ctx, nui.scissorCount, nui.scissors.data());
				nui.omSetBlendState(a_ctx, nui.blend, nui.blendFactor, nui.sampleMask);
			}
			nui.omSetRenderTargets(a_ctx, a_count, a_rtvs, a_dsv);
		}

		void STDMETHODCALLTYPE HookRSSetViewports(ID3D11DeviceContext* a_ctx, UINT a_count, const D3D11_VIEWPORT* a_viewports)
		{
			if (a_ctx == nui.context && !nui.inside) {
				nui.viewportCount = std::min<UINT>(a_count, static_cast<UINT>(nui.viewports.size()));
				if (a_viewports)
					std::copy_n(a_viewports, nui.viewportCount, nui.viewports.begin());
				UpdateDisplaySpace();
				if (nui.bound && a_viewports) {
					auto scaled = nui.viewports;
					ScaleViewports(scaled);
					nui.rsSetViewports(a_ctx, nui.viewportCount, scaled.data());
					return;
				}
			}
			nui.rsSetViewports(a_ctx, a_count, a_viewports);
		}

		void STDMETHODCALLTYPE HookRSSetScissorRects(ID3D11DeviceContext* a_ctx, UINT a_count, const D3D11_RECT* a_rects)
		{
			if (a_ctx == nui.context && !nui.inside) {
				nui.scissorCount = std::min<UINT>(a_count, static_cast<UINT>(nui.scissors.size()));
				if (a_rects)
					std::copy_n(a_rects, nui.scissorCount, nui.scissors.begin());
				if (nui.bound && a_rects) {
					auto scaled = nui.scissors;
					ScaleScissors(scaled);
					nui.rsSetScissorRects(a_ctx, nui.scissorCount, scaled.data());
					return;
				}
			}
			nui.rsSetScissorRects(a_ctx, a_count, a_rects);
		}

		void STDMETHODCALLTYPE HookOMSetBlendState(ID3D11DeviceContext* a_ctx, ID3D11BlendState* a_state, const FLOAT a_factor[4], UINT a_mask)
		{
			if (a_ctx == nui.context && !nui.inside) {
				nui.blend = a_state;
				if (a_factor)
					std::copy_n(a_factor, 4, nui.blendFactor);
				else
					std::fill_n(nui.blendFactor, 4, 1.0f);
				nui.sampleMask = a_mask;
				if (nui.bound) {
					nui.omSetBlendState(a_ctx, CoverageBlend(a_state), a_factor, a_mask);
					return;
				}
			}
			nui.omSetBlendState(a_ctx, a_state, a_factor, a_mask);
		}

		// Clears the game sends through ENB's wrapper never reach the real context's hooks. Without them the
		// substitute stencil keeps every earlier mask, masked HUD art draws inside all of them and the mask
		// shapes' fill shows as solid boxes (magenta on the bars, cyan behind the compass).
		void STDMETHODCALLTYPE HookGameClearDepthStencilView(ID3D11DeviceContext* a_ctx, ID3D11DepthStencilView* a_dsv, UINT a_flags, FLOAT a_depth, UINT8 a_stencil)
		{
			if (nui.uiWindow && nui.drawn && a_dsv && nui.depthDsv && NativeUiWanted())
				nui.clearDepthStencilView(nui.context, nui.depthDsv.get(), a_flags, a_depth, a_stencil);
			nui.gameClearDepthStencilView(a_ctx, a_dsv, a_flags, a_depth, a_stencil);
		}

		void STDMETHODCALLTYPE HookClearDepthStencilView(ID3D11DeviceContext* a_ctx, ID3D11DepthStencilView* a_dsv, UINT a_flags, FLOAT a_depth, UINT8 a_stencil)
		{
			// Scaleform clears the stencil before each mask. Every depth/stencil clear during the UI pass goes to
			// the substitute too: before, a UI bind without depth reset 'gameDsv' to null, later stencil clears
			// were not mirrored, stale stencil broke the masks and the shapes they normally hide showed up
			// (solid magenta and cyan boxes on the bars and the compass).
			if (a_ctx == nui.context && !nui.inside && nui.drawn && a_dsv && nui.depthDsv && (a_dsv == nui.gameDsv || nui.uiWindow))
				nui.clearDepthStencilView(a_ctx, nui.depthDsv.get(), a_flags, a_depth, a_stencil);
			nui.clearDepthStencilView(a_ctx, a_dsv, a_flags, a_depth, a_stencil);
		}

		// Reads while the layer is bound report the game's own state, so a save/restore round trip by the
		// game, ENB or an overlay doesn't lock in the layer, the scaled viewport or the coverage blend.
		void STDMETHODCALLTYPE HookOMGetRenderTargets(ID3D11DeviceContext* a_ctx, UINT a_count, ID3D11RenderTargetView** a_rtvs, ID3D11DepthStencilView** a_dsv)
		{
			nui.omGetRenderTargets(a_ctx, a_count, a_rtvs, a_dsv);
			if (a_ctx != nui.context || !nui.bound || nui.inside)
				return;
			if (a_rtvs && a_count >= 1 && a_rtvs[0] && a_rtvs[0] == nui.target && nui.gameRtv) {
				a_rtvs[0]->Release();
				a_rtvs[0] = nui.gameRtv.get();
				a_rtvs[0]->AddRef();
			}
			if (a_dsv && *a_dsv && *a_dsv == nui.depthDsv.get()) {
				(*a_dsv)->Release();
				*a_dsv = nui.gameDsv;
				if (*a_dsv)
					(*a_dsv)->AddRef();
			}
		}

		void STDMETHODCALLTYPE HookOMGetBlendState(ID3D11DeviceContext* a_ctx, ID3D11BlendState** a_state, FLOAT a_factor[4], UINT* a_mask)
		{
			nui.omGetBlendState(a_ctx, a_state, a_factor, a_mask);
			if (a_ctx != nui.context || !nui.bound || nui.inside || !a_state)
				return;
			if (*a_state)
				(*a_state)->Release();
			*a_state = nui.blend;
			if (*a_state)
				(*a_state)->AddRef();
		}

		void STDMETHODCALLTYPE HookRSGetViewports(ID3D11DeviceContext* a_ctx, UINT* a_count, D3D11_VIEWPORT* a_viewports)
		{
			if (a_ctx != nui.context || !nui.bound || nui.inside || !a_count) {
				nui.rsGetViewports(a_ctx, a_count, a_viewports);
				return;
			}
			if (!a_viewports) {
				*a_count = nui.viewportCount;
				return;
			}
			const UINT n = std::min(*a_count, nui.viewportCount);
			std::copy_n(nui.viewports.begin(), n, a_viewports);
			*a_count = n;
		}

		void STDMETHODCALLTYPE HookRSGetScissorRects(ID3D11DeviceContext* a_ctx, UINT* a_count, D3D11_RECT* a_rects)
		{
			if (a_ctx != nui.context || !nui.bound || nui.inside || !a_count) {
				nui.rsGetScissorRects(a_ctx, a_count, a_rects);
				return;
			}
			if (!a_rects) {
				*a_count = nui.scissorCount;
				return;
			}
			const UINT n = std::min(*a_count, nui.scissorCount);
			std::copy_n(nui.scissors.begin(), n, a_rects);
			*a_count = n;
		}

		template <class T>
		void PatchVtable(void** a_vtable, std::size_t a_index, void* a_hook, T& a_original)
		{
			DWORD old = 0;
			if (!VirtualProtect(&a_vtable[a_index], sizeof(void*), PAGE_EXECUTE_READWRITE, &old))
				return;
			a_original = reinterpret_cast<T>(a_vtable[a_index]);
			a_vtable[a_index] = a_hook;
			VirtualProtect(&a_vtable[a_index], sizeof(void*), old, &old);
		}

		void InstallGameContextHook()
		{
			if (nui.gameHookTried || !nui.hooked)
				return;
			auto* data = Game::Renderer();
			auto* game = data ? reinterpret_cast<ID3D11DeviceContext*>(data->context) : nullptr;
			if (!game)
				return;
			nui.gameHookTried = true;
			if (game == nui.context) {
				logger::info("[Scale] Game context is the real context: no wrapper clears to mirror");
				return;
			}
			nui.gameContext = game;
			PatchVtable(*reinterpret_cast<void***>(game), 53, reinterpret_cast<void*>(&HookGameClearDepthStencilView), nui.gameClearDepthStencilView);
			logger::info("[Scale] Native UI: depth/stencil clears on the game's (ENB) context {}", nui.gameClearDepthStencilView ? "mirrored to the UI stencil" : "could NOT be hooked");
		}

		void InstallNativeUiHooks()
		{
			if (nui.hooked)
				return;
			auto* ctx = Interop::Context11();
			if (!ctx)
				return;
			nui.context = ctx;
			// Start from the context's current state so restores are exact.
			nui.viewportCount = static_cast<UINT>(nui.viewports.size());
			ctx->RSGetViewports(&nui.viewportCount, nui.viewports.data());
			nui.scissorCount = static_cast<UINT>(nui.scissors.size());
			ctx->RSGetScissorRects(&nui.scissorCount, nui.scissors.data());
			{
				winrt::com_ptr<ID3D11BlendState> current;
				ctx->OMGetBlendState(current.put(), nui.blendFactor, &nui.sampleMask);
				nui.blend = current.get();  // the context keeps its own reference
			}
			auto** vtable = *reinterpret_cast<void***>(ctx);
			PatchVtable(vtable, 33, reinterpret_cast<void*>(&HookOMSetRenderTargets), nui.omSetRenderTargets);
			PatchVtable(vtable, 35, reinterpret_cast<void*>(&HookOMSetBlendState), nui.omSetBlendState);
			PatchVtable(vtable, 44, reinterpret_cast<void*>(&HookRSSetViewports), nui.rsSetViewports);
			PatchVtable(vtable, 45, reinterpret_cast<void*>(&HookRSSetScissorRects), nui.rsSetScissorRects);
			PatchVtable(vtable, 53, reinterpret_cast<void*>(&HookClearDepthStencilView), nui.clearDepthStencilView);
			PatchVtable(vtable, 89, reinterpret_cast<void*>(&HookOMGetRenderTargets), nui.omGetRenderTargets);
			PatchVtable(vtable, 91, reinterpret_cast<void*>(&HookOMGetBlendState), nui.omGetBlendState);
			PatchVtable(vtable, 95, reinterpret_cast<void*>(&HookRSGetViewports), nui.rsGetViewports);
			PatchVtable(vtable, 96, reinterpret_cast<void*>(&HookRSGetScissorRects), nui.rsGetScissorRects);
			nui.hooked = nui.omSetRenderTargets && nui.omSetBlendState && nui.rsSetViewports && nui.rsSetScissorRects && nui.clearDepthStencilView &&
			             nui.omGetRenderTargets && nui.omGetBlendState && nui.rsGetViewports && nui.rsGetScissorRects;
			logger::info("[Scale] Native-resolution UI hooks {}", nui.hooked ? "installed (waiting for ENB's UI texture)" : "FAILED");
		}

		bool StretchFallbackToFull(ID3D11DeviceContext* a_ctx)
		{
			if (!EnsureSharpUiResources())
				return false;
			const bool wasInside = nui.inside;
			nui.inside = true;
			bool ok = false;
			{
				Interop::StateBackup backup(a_ctx);
				a_ctx->OMSetRenderTargets(0, nullptr, nullptr);
				ok = StretchToFull(a_ctx);
				if (ok)
					a_ctx->CopyResource(fullScene.tex11.get(), full.tex11.get());
			}
			nui.inside = wasInside;
			presentHistoryValid = false;
			return ok;
		}

		void CompositeNativeUiLayer(ID3D11DeviceContext* a_ctx)
		{
			const bool wasInside = nui.inside;
			nui.inside = true;
			{
				Interop::StateBackup backup(a_ctx);
				ID3D11ShaderResourceView* srvs[] = { nui.layerSrv.get() };
				ID3D11UnorderedAccessView* uavs[] = { full.uav.get() };
				a_ctx->OMSetRenderTargets(0, nullptr, nullptr);
				a_ctx->CSSetShader(nui.composeCS.get(), nullptr, 0);
				a_ctx->CSSetShaderResources(0, 1, srvs);
				a_ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
				a_ctx->Dispatch((desc.Width + 7) / 8, (desc.Height + 7) / 8, 1);
				ID3D11ShaderResourceView* nullSrv[1]{};
				ID3D11UnorderedAccessView* nullUav[1]{};
				a_ctx->CSSetShaderResources(0, 1, nullSrv);
				a_ctx->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
			}
			nui.inside = wasInside;
		}

		// Present: FSR upscales the UI-free frame into 'full', 'fullScene' keeps it for frame generation,
		// then the UI layer goes on top. Falls back to stretching the scene if the upscaler is unavailable
		// or fails to dispatch so the native-res UI layer is still composited on top.
		bool PresentNativeUi()
		{
			if (nui.drawn && nui.preUpscaled) {
				if (hudLessValid)
					CompositeLate();  // lay anything drawn into backBuffer after CloseUiWindow (ENB's editor) over 'full'
				return true;  // 'full' holds scene + UI, 'fullScene' the UI-free scene
			}
			if (!nui.drawn || !nui.layer || !EnsureSharpUiResources())
				return false;
			auto* ctx = Interop::Context11();
			bool ok = false;
			if (EnsurePresentUpscaler()) {
				const float zero[4]{};
				ctx->ClearUnorderedAccessViewFloat(uiMask.uav.get(), zero);  // no UI in the frame: nothing reactive

				Interop::D3D11ToD3D12();
				auto* list = Interop::BeginCommandList(Interop::kScopeUpscale);
				ok = RecordPresentUpscale(list, full.res12.get(), false);
				Interop::ExecuteCommandList();
				Interop::D3D12ToD3D11();
				if (ok)
					ctx->CopyResource(fullScene.tex11.get(), full.tex11.get());
			}
			if (!ok && !StretchFallbackToFull(ctx))
				return false;
			CompositeNativeUiLayer(ctx);
			FSR4_TRACE_ONCE("[Scale] Native UI: UI-free frame upscaled, UI layer composited at display size");
			return true;
		}

		bool CreatePresentScaleResources()
		{
			presentHistoryValid = false;
			if (!scale.on)
				return true;
			if (!uiMask.Create(gameWidth, gameHeight, DXGI_FORMAT_R8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, "FSR4 UI mask"))
				return false;
			scaled = MakeTexture12(desc.Width, desc.Height, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, L"FSR4 present upscale output");
			presentDepth = MakeTexture12(gameWidth, gameHeight, DXGI_FORMAT_R32_FLOAT, D3D12_RESOURCE_FLAG_NONE, L"FSR4 present depth (zero)");
			presentMotion = MakeTexture12(gameWidth, gameHeight, DXGI_FORMAT_R16G16_FLOAT, D3D12_RESOURCE_FLAG_NONE, L"FSR4 present motion (zero)");
			if (!scaled || !presentDepth || !presentMotion)
				return false;
			if (!uiMaskCS) {
				if (auto blob = Interop::Compile(kUiMaskHLSL, "main", "cs_5_0", "UI mask"))
					Interop::Device11()->CreateComputeShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, uiMaskCS.put());
			}
			return true;
		}

		// Marks where the UI is: everything that differs from the HUD-less copy of the scene.
		void BuildUiMask(bool a_hudLessValid)
		{
			auto* ctx = Interop::Context11();
			if (!a_hudLessValid || !uiMaskCS) {
				const float zero[4]{};
				ctx->ClearUnorderedAccessViewFloat(uiMask.uav.get(), zero);
				return;
			}
			Interop::StateBackup backup(ctx);
			ID3D11ShaderResourceView* srvs[] = { backBuffer.srv.get(), hudLess.srv.get() };
			ID3D11UnorderedAccessView* uavs[] = { uiMask.uav.get() };
			ctx->OMSetRenderTargets(0, nullptr, nullptr);
			ctx->CSSetShader(uiMaskCS.get(), nullptr, 0);
			ctx->CSSetShaderResources(0, 2, srvs);
			ctx->CSSetUnorderedAccessViews(0, 1, uavs, nullptr);
			ctx->Dispatch((gameWidth + 7) / 8, (gameHeight + 7) / 8, 1);
			ID3D11ShaderResourceView* nullSrv[2]{};
			ID3D11UnorderedAccessView* nullUav[1]{};
			ctx->CSSetShaderResources(0, 2, nullSrv);
			ctx->CSSetUnorderedAccessViews(0, 1, nullUav, nullptr);
		}

		// Zeroed depth / motion vectors (display size) for menus that stop the 3D scene: frame
		// generation then interpolates the UI without motion vectors instead of pausing.
		winrt::com_ptr<ID3D12Resource> menuDepth, menuMotion;

		bool CreateMenuInputs(std::uint32_t a_width, std::uint32_t a_height)
		{
			menuDepth = nullptr;
			menuMotion = nullptr;
			auto* device = Interop::Device12();
			if (!device)
				return false;
			const CD3DX12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE_DEFAULT);  // default heaps are zero-initialised
			const auto depthDesc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R32_FLOAT, a_width, a_height, 1, 1);
			const auto motionDesc = CD3DX12_RESOURCE_DESC::Tex2D(DXGI_FORMAT_R16G16_FLOAT, a_width, a_height, 1, 1);
			if (FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &depthDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(menuDepth.put()))) ||
				FAILED(device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &motionDesc, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(menuMotion.put())))) {
				logger::warn("[FG] Menu fallback inputs could not be created; frame generation pauses in menus");
				menuDepth = nullptr;
				menuMotion = nullptr;
				return false;
			}
			return true;
		}

		void PublishState(bool a_generating, const std::string& a_state)
		{
			auto& status = Config::GetStatus();
			std::scoped_lock lock(status.mutex);
			status.frameGenerationRunning = a_generating;
			status.frameGenState = a_state;
		}

		// Plain D3D12 swap chain with no internal frame generator attached.
		// Used when OptiScaler owns the swap chain (and as a safe fallback if OptiScaler failed to load
		// on a proxy that skipped Ffx::HasFrameGeneration()).
		class PassthroughFrameGen final : public Backends::IFrameGen
		{
		public:
			explicit PassthroughFrameGen(std::string a_name) : name(std::move(a_name)) {}

			IDXGISwapChain4* CreateSwapChain(IDXGIFactory4* a_factory, ID3D12CommandQueue* a_queue, HWND a_window, const DXGI_SWAP_CHAIN_DESC1& a_desc) override
			{
				if (!a_factory || !a_queue)
					return nullptr;
				winrt::com_ptr<IDXGISwapChain1> sc1;
				const HRESULT hr = a_factory->CreateSwapChainForHwnd(a_queue, a_window, &a_desc, nullptr, nullptr, sc1.put());
				if (FAILED(hr) || !sc1) {
					logger::error("[FG] {} CreateSwapChainForHwnd failed (hr {:#x})", name, static_cast<std::uint32_t>(hr));
					return nullptr;
				}
				winrt::com_ptr<IDXGISwapChain4> sc4;
				if (FAILED(sc1->QueryInterface(IID_PPV_ARGS(sc4.put()))) || !sc4) {
					logger::error("[FG] {} IDXGISwapChain4 query failed", name);
					return nullptr;
				}
				sc = sc4.get();
				fac = a_factory;
				presents = 0;
				return sc4.detach();
			}

			void OnResize(const DXGI_SWAP_CHAIN_DESC1&) override {}
			void BeforePresent(const Backends::FrameGenParams&) override
			{
				if (++presents == 60 && sc)
					OptiScalerBridge::VerifyHooked(sc, fac);
			}
			std::string ProviderName() const override { return name; }
			std::uint32_t MaxGeneratedFrames() const override { return 1; }
			bool LastPresentGenerated() const override { return false; }
			bool IsPassthrough() const override { return true; }

		private:
			std::string name;
			IDXGISwapChain* sc = nullptr;
			IDXGIFactory2* fac = nullptr;
			std::uint32_t presents = 0;
		};

		winrt::com_ptr<IDXGIFactory4> GetActiveFactory(IDXGIAdapter* a_adapter)
		{
			if (auto fresh = Interop::FreshFactory())
				return fresh;
			winrt::com_ptr<IDXGIFactory4> factory;
			if (a_adapter && SUCCEEDED(a_adapter->GetParent(IID_PPV_ARGS(factory.put()))))
				return factory;
			return nullptr;
		}

		const char* const kFrameGenNames[] = { "FSR FG", "XeFG", "DLSS-G" };

		std::unique_ptr<Backends::IFrameGen> MakeFrameGen(std::uint32_t a_kind)
		{
			const auto wanted = std::min<std::uint32_t>(a_kind, 2);
			std::unique_ptr<Backends::IFrameGen> result;
			switch (static_cast<Backends::FrameGenKind>(wanted)) {
			case Backends::FrameGenKind::kXeFG: result = Backends::CreateXefgFrameGen(); break;
			case Backends::FrameGenKind::kDLSSG: result = Backends::CreateDlssgFrameGen(); break;
			default: result = Backends::CreateFsrFrameGen(); break;
			}
			if (!result) {
				logger::error("[FG] {} runtime DLLs not found", kFrameGenNames[wanted]);
				auto& status = Config::GetStatus();
				std::scoped_lock lock(status.mutex);
				status.backendNotes += std::string(kFrameGenNames[wanted]) + ": runtime DLLs not found\n";
			}
			return result;
		}

		LARGE_INTEGER qpf{};
		double refreshRate = 60.0;

		bool CreateBackBuffers(std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format)
		{
			constexpr UINT bind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
			return backBuffer.Create(a_width, a_height, a_format, bind, "FSR4 back buffer") &&
			       hudLess.Create(a_width, a_height, a_format, bind, "FSR4 HUD-less");
		}

		bool FetchBuffers()
		{
			for (UINT i = 0; i < 2; ++i) {
				buffers[i] = nullptr;
				if (FAILED(swapChain->GetBuffer(i, IID_PPV_ARGS(buffers[i].put()))))
					return false;
			}
			return true;
		}

		// High-resolution waitable timer for the bulk of the wait, then a short spin for precision.
		void SleepUntil(std::int64_t a_target)
		{
			static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			const std::int64_t spin = qpf.QuadPart / 2000;  // last 0.5 ms
			const std::int64_t remaining = a_target - now.QuadPart - spin;
			if (remaining > 0) {
				if (timer) {
					LARGE_INTEGER due;
					due.QuadPart = -static_cast<LONGLONG>(remaining * 10'000'000 / qpf.QuadPart);  // 100 ns units, relative
					if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0))
						WaitForSingleObject(timer, INFINITE);
				} else if (const auto ms = remaining * 1000 / qpf.QuadPart; ms > 1) {
					Sleep(static_cast<DWORD>(ms - 1));
				}
			}
			do {
				YieldProcessor();
				QueryPerformanceCounter(&now);
			} while (now.QuadPart < a_target);
		}

		void LimitTo(double a_fps)
		{
			static std::int64_t next = 0;
			const std::int64_t interval = static_cast<std::int64_t>(static_cast<double>(qpf.QuadPart) / std::max(1.0, a_fps));
			LARGE_INTEGER now;
			QueryPerformanceCounter(&now);
			if (now.QuadPart < next)
				SleepUntil(next);
			QueryPerformanceCounter(&now);
			// Keep a steady cadence; if we fell behind by more than a frame, restart from now.
			next = (now.QuadPart < next + interval) ? next + interval : now.QuadPart + interval;
		}

		void PublishPacer(const std::string& a_pacer)
		{
			auto& status = Config::GetStatus();
			std::scoped_lock lock(status.mutex);
			if (status.capPacer != a_pacer)
				status.capPacer = a_pacer;
		}

		void SyncGameVsyncSetting(bool a_forceOff)
		{
			auto findSetting = [](const char* a_name) -> RE::Setting* {
				if (auto* prefs = RE::INIPrefSettingCollection::GetSingleton())
					if (auto* s = prefs->GetSetting(a_name))
						return s;
				if (auto* ini = RE::INISettingCollection::GetSingleton())
					return ini->GetSetting(a_name);
				return nullptr;
			};
			static RE::Setting* vsyncSetting = findSetting("iVSyncPresentInterval:Display");
			static RE::Setting* lockSetting = findSetting("bLockFramerate:Display");
			static bool forced = false;
			static std::int32_t originalVsync = 1;
			static bool originalLock = true;
			if (a_forceOff == forced)
				return;
			if (a_forceOff) {
				if (vsyncSetting) {
					originalVsync = vsyncSetting->GetSInt();
					vsyncSetting->data.i = 0;
				}
				if (lockSetting) {
					originalLock = lockSetting->GetBool();
					lockSetting->data.b = false;
				}
				logger::info("[FrameRate] Forced iVSyncPresentInterval=0 (was {}), bLockFramerate=false (was {})", originalVsync, originalLock);
			} else {
				if (vsyncSetting)
					vsyncSetting->data.i = originalVsync;
				if (lockSetting)
					lockSetting->data.b = originalLock;
				logger::info("[FrameRate] Restored iVSyncPresentInterval={}, bLockFramerate={}", originalVsync, originalLock);
			}
			forced = a_forceOff;
		}

		// VSync the frame is presented with: auto turns VSync off while FG generates (so DXGI vblank
		// blocking doesn't halve real FPS), unless the user explicitly forces VSync on.
		UINT EffectiveSync(UINT a_game, bool a_generating = false)
		{
			{
				auto& status = Config::GetStatus();
				std::scoped_lock lock(status.mutex);
				status.gameSyncInterval = static_cast<std::int32_t>(a_game);
			}
			if (OptiScalerBridge::IsActive()) {
				SyncGameVsyncSetting(false);
				if (OptiScalerBridge::HasExplicitForceVsync())
					return a_game;  // leave VSync to OptiScaler
				// Auto: follow game VSync except force off while frames are being generated (or FG pass-through is active).
				const bool fgActive = a_generating || OptiScalerBridge::ShouldFeedFsrFg() || OptiScalerBridge::IsIniFgActive();
				return fgActive ? 0u : a_game;
			}
			auto& s = Config::Get();
			if (s.forceUnlockFramerate.load()) {
				SyncGameVsyncSetting(true);
				return 0;
			}
			SyncGameVsyncSetting(false);
			switch (s.vsyncOverride.load()) {
			case 1:
				return 0;
			case 2:
				return 1;
			default:
				return a_generating ? 0u : a_game;
			}
		}

		// Called once per real frame after it was presented. The FPS cap is on frames shown; with frame
		// generation each real frame becomes (generated + 1) shown ones. The VRR pacer (Frame limiter)
		// holds shown frames at the refresh rate when VSync is off. The lower target wins.
		void Pace(Backends::IFrameGen* a_frameGen, bool a_generating, std::uint32_t a_generatedPerReal, UINT a_sync)
		{
			if (OptiScalerBridge::IsActive()) {
				if (a_frameGen)
					a_frameGen->ApplyFrameCap(0.0);
				PublishPacer("managed by OptiScaler");
				return;
			}
			auto& s = Config::Get();
			if (s.forceUnlockFramerate.load()) {
				if (a_frameGen)
					a_frameGen->ApplyFrameCap(0.0);
				PublishPacer("overridden (VSync & FPS cap unlocked)");
				return;
			}
			// a_generating is already debounced (reportedGen in Present), avoiding XeLL WaitIdle()
			// GPU stalls on transient 1-frame drops while still not halving FPS on genuine fallback.
			const double shownPerReal = a_generating ? static_cast<double>(a_generatedPerReal + 1) : 1.0;
			const auto cap = s.fpsCap.load();
			const double capReal = cap ? static_cast<double>(cap) / shownPerReal : 0.0;
			const bool vrr = s.frameLimiter.load() && a_sync == 0;
			const double vrrReal = vrr ? std::max(30.0, refreshRate - 3.0) / shownPerReal : 0.0;
			const double targetReal = (capReal > 0.0 && vrrReal > 0.0) ? std::min(capReal, vrrReal) : (capReal > 0.0 ? capReal : vrrReal);

			const bool backendCaps = a_frameGen && a_frameGen->ApplyFrameCap(targetReal);
			const double ours = (targetReal > 0.0 && !backendCaps) ? targetReal : 0.0;

			if (targetReal > 0.0 && backendCaps)
				PublishPacer(std::format("{:.1f} shown fps by XeLL ({:.1f} real)", targetReal * shownPerReal, targetReal));
			else if (ours > 0.0)
				PublishPacer(std::format("{:.1f} shown fps by Slop Upscaling ({:.1f} real)", ours * shownPerReal, ours));
			else
				PublishPacer("off");
			if (ours > 0.0)
				LimitTo(ours);
		}

	}

	double QueryRefreshRate(HWND a_window)
	{
		DEVMODEW mode{};
		mode.dmSize = sizeof(mode);
		MONITORINFOEXW info{};
		info.cbSize = sizeof(info);
		if (GetMonitorInfoW(MonitorFromWindow(a_window, MONITOR_DEFAULTTONEAREST), &info) &&
			EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1)
			return static_cast<double>(mode.dmDisplayFrequency);
		return 60.0;
	}

	FrameInputs& Inputs() { return inputs; }

	void SetPresentScale(std::uint32_t a_displayWidth, std::uint32_t a_displayHeight, std::uint32_t a_renderWidth, std::uint32_t a_renderHeight)
	{
		scale.on = a_renderWidth < a_displayWidth || a_renderHeight < a_displayHeight;
		scale.displayWidth = a_displayWidth;
		scale.displayHeight = a_displayHeight;
		scale.renderWidth = a_renderWidth;
		scale.renderHeight = a_renderHeight;
	}

	void ClearPresentScale() { scale.on = false; }

	bool PresentScaling() { return scale.on; }

	void RequestHistoryReset()
	{
		presentHistoryValid = false;
		inputs.reset = true;
	}

	void UpscaleBeforeUI()
	{
		// The UI pass can start more than once per frame: only the first one enlarges the scene. Clearing
		// preUiDone on a later call left the frame buffer swapped for good (Sharp UI then never ran again
		// and the engine kept drawing into the full-size texture).
		if (savedFb.swapped)
			return;
		preUiDone = false;
		if (!active || !scale.on || !Config::Get().enbSharpUI.load() || !inputs.valid)
			return;
		// Native-resolution UI owns the UI pass; the older method would hide ENB's UI texture from it (the UI
		// then draws straight into the enlarged frame), so it only runs if the texture is never found.
		if (nui.hooked && !nui.failed)
			return;
		if (!EnsurePresentUpscaler() || !EnsureSharpUiResources())
			return;

		// No UI in the image yet: nothing for the reactive mask.
		const float zero[4]{};
		Interop::Context11()->ClearUnorderedAccessViewFloat(uiMask.uav.get(), zero);

		Interop::D3D11ToD3D12();
		auto* list = Interop::BeginCommandList(Interop::kScopeUpscale);
		const bool ok = RecordPresentUpscale(list, full.res12.get(), false);
		Interop::ExecuteCommandList();
		Interop::D3D12ToD3D11();
		if (!ok)
			return;
		Interop::Context11()->CopyResource(fullScene.tex11.get(), full.tex11.get());

		// Point the engine's frame buffer at the full-size frame for the UI pass.
		auto& fb = Game::RT(RE::RENDER_TARGETS::kFRAMEBUFFER);
		auto& window = Game::Renderer()->renderWindows[0];
		auto* state = RE::BSGraphics::State::GetSingleton();
		savedFb.texture = fb.texture;
		savedFb.rtv = fb.RTV;
		savedFb.srv = fb.SRV;
		savedFb.uav = fb.UAV;
		savedFb.windowRtv = window.renderView;
		savedFb.windowSrv = window.resourceView;
		savedFb.screenW = state->screenWidth;
		savedFb.screenH = state->screenHeight;
		savedFb.viewW = state->frameBufferViewport[0];
		savedFb.viewH = state->frameBufferViewport[1];
		savedFb.swapped = true;

		fb.texture = full.tex11.get();
		fb.RTV = full.rtv.get();
		fb.SRV = full.srv.get();
		fb.UAV = full.uav.get();
		if (fullRtv1)
			window.renderView = reinterpret_cast<REX::W32::ID3D11RenderTargetView1*>(fullRtv1.get());
		if (fullSrv1)
			window.resourceView = reinterpret_cast<REX::W32::ID3D11ShaderResourceView1*>(fullSrv1.get());
		state->screenWidth = desc.Width;
		state->screenHeight = desc.Height;
		state->frameBufferViewport[0] = desc.Width;
		state->frameBufferViewport[1] = desc.Height;
		if (auto* renderer = RE::BSGraphics::Renderer::GetSingleton())
			renderer->UpdateViewPort(0, 0, true);
		ScaleMovieViewports(static_cast<float>(desc.Width) / static_cast<float>(gameWidth), static_cast<float>(desc.Height) / static_cast<float>(gameHeight));
		ID3D11RenderTargetView* targets[] = { full.rtv.get() };
		Interop::Context11()->OMSetRenderTargets(1, targets, nullptr);
		preUiDone = true;
		FSR4_TRACE_ONCE("[Scale] Sharp UI: scene upscaled before the UI, menu viewports scaled");
	}

	float PresentScaleFactor()
	{
		return (scale.on && scale.renderWidth) ? static_cast<float>(scale.displayWidth) / static_cast<float>(scale.renderWidth) : 1.0f;
	}

	bool Generating() { return active && wasGenerating; }

	std::uint32_t GeneratedPerReal()
	{
		if (!frameGen)
			return 0;
		// Prefer the runtime's actual presented frame count when available.
		if (const auto presented = frameGen->LastFramesPresented(); presented > 1)
			return presented - 1;
		const auto wanted = std::clamp<std::uint32_t>(Config::Get().dlssgGenerated.load(), 1, 9);
		return std::min(wanted, frameGen->MaxGeneratedFrames());
	}

	void SetProbe(FSR4Probe::Callback a_callback)
	{
		probe = a_callback;
		if (!a_callback)
			probeFinalValid = false;
	}

	std::uint64_t PresentCount()
	{
		UINT count = 0;
		if (!active || !swapChain || FAILED(swapChain->GetLastPresentCount(&count)))
			return 0;
		return count;
	}

	void Marker(MarkerKind a_kind)
	{
		if (!frameGen)
			return;
		switch (a_kind) {
		case MarkerKind::kSimulationStart:
			simStartedThisFrame = true;
			renderSubmitStartedThisFrame = false;
			frameGen->OnSimulationStart(frameID);
			break;
		case MarkerKind::kRenderSubmitStart:
			if (!simStartedThisFrame) {
				simStartedThisFrame = true;
				frameGen->OnSimulationStart(frameID);
			}
			renderSubmitStartedThisFrame = true;
			frameGen->OnRenderSubmitStart(frameID);
			break;
		}
	}
	bool IsActive() { return active; }

	// ------------------------------------------------------------------------------------
	// Proxy object handed to the game. Only IDXGISwapChain is implemented (the game never asks
	// for more); anything else is refused so nobody gets a short vtable.
	// ------------------------------------------------------------------------------------
	HRESULT Present(UINT a_syncInterval, UINT a_flags);
	HRESULT ResizeBuffers(UINT a_count, UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT a_flags);

	std::string CallerModule(void* a_address)
	{
		HMODULE module = nullptr;
		wchar_t path[MAX_PATH]{};
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a_address), &module) ||
			!GetModuleFileNameW(module, path, MAX_PATH))
			return "?";
		return std::filesystem::path(path).filename().string();
	}

	struct Proxy final : IDXGISwapChain
	{
		HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override
		{
			if (!ppv)
				return E_POINTER;
			*ppv = nullptr;
			if (riid != __uuidof(IUnknown) && riid != __uuidof(IDXGIObject) && riid != __uuidof(IDXGIDeviceSubObject) && riid != __uuidof(IDXGISwapChain)) {
				static int logged = 0;
				if (logged++ < 20)
					logger::warn("[Trace] Swap chain QueryInterface refused {{{:08X}-{:04X}-{:04X}-{:02X}{:02X}-{:02X}{:02X}{:02X}{:02X}{:02X}{:02X}}} (caller {})",
						riid.Data1, riid.Data2, riid.Data3, riid.Data4[0], riid.Data4[1], riid.Data4[2], riid.Data4[3], riid.Data4[4], riid.Data4[5], riid.Data4[6], riid.Data4[7], CallerModule(_ReturnAddress()));
				return E_NOINTERFACE;
			}
			FSR4_TRACE_ONCE("Swap chain QueryInterface");
			AddRef();
			*ppv = this;
			return S_OK;
		}
		std::atomic<ULONG> refCount{ 1 };
		ULONG STDMETHODCALLTYPE AddRef() override { return ++refCount; }
		ULONG STDMETHODCALLTYPE Release() override { return refCount > 0 ? --refCount : 0; }

		HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID n, UINT s, const void* d) override { return swapChain->SetPrivateData(n, s, d); }
		HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID n, const IUnknown* u) override { return swapChain->SetPrivateDataInterface(n, u); }
		HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID n, UINT* s, void* d) override { return swapChain->GetPrivateData(n, s, d); }
		HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** pp) override { FSR4_TRACE_ONCE("Swap chain GetParent"); return swapChain->GetParent(riid, pp); }

		HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** ppDevice) override
		{
			// The game asks for its D3D11 device here.
			FSR4_TRACE_ONCE("Swap chain GetDevice");
			return Interop::Device11()->QueryInterface(riid, ppDevice);
		}

		HRESULT STDMETHODCALLTYPE Present(UINT a_sync, UINT a_flags) override { FSR4_TRACE_ONCE("Swap chain Present (first call)"); return SwapChain::Present(a_sync, a_flags); }

		HRESULT STDMETHODCALLTYPE GetBuffer(UINT a_buffer, REFIID riid, void** ppSurface) override
		{
			FSR4_TRACE_ONCE("Swap chain GetBuffer");
			if (!ppSurface)
				return E_POINTER;
			*ppSurface = nullptr;
			if (a_buffer != 0 || !backBuffer)
				return DXGI_ERROR_INVALID_CALL;
			return backBuffer.tex11->QueryInterface(riid, ppSurface);  // owned reference, as DXGI does
		}

		HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL f, IDXGIOutput* t) override { FSR4_TRACE_ONCE("Swap chain SetFullscreenState"); return swapChain->SetFullscreenState(f, t); }
		HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* f, IDXGIOutput** t) override { return swapChain->GetFullscreenState(f, t); }
		HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* d) override
		{
			FSR4_TRACE_ONCE("Swap chain GetDesc");
			const HRESULT hr = swapChain->GetDesc(d);
			if (SUCCEEDED(hr) && d && scale.on) {  // the game and ENB see the size they render at
				d->BufferDesc.Width = gameWidth;
				d->BufferDesc.Height = gameHeight;
			}
			return hr;
		}
		HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT c, UINT w, UINT h, DXGI_FORMAT f, UINT fl) override { logger::info("[Trace] Swap chain ResizeBuffers {}x{} count {} flags {:#x}", w, h, c, fl); return SwapChain::ResizeBuffers(c, w, h, f, fl); }
		HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* p) override { FSR4_TRACE_ONCE("Swap chain ResizeTarget"); return swapChain->ResizeTarget(p); }
		HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** o) override { FSR4_TRACE_ONCE("Swap chain GetContainingOutput"); return swapChain->GetContainingOutput(o); }
		HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* s) override { return swapChain->GetFrameStatistics(s); }
		HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* c) override { return swapChain->GetLastPresentCount(c); }
	};

	Proxy proxy;

	IDXGISwapChain* Create(IDXGIAdapter* a_adapter, const DXGI_SWAP_CHAIN_DESC& a_desc)
	{
		QueryPerformanceFrequency(&qpf);
		window = a_desc.OutputWindow;
		refreshRate = QueryRefreshRate(window);

		winrt::com_ptr<IDXGIFactory4> factory = GetActiveFactory(a_adapter);
		if (!factory) {
			logger::error("[FG] No DXGI factory");
			return nullptr;
		}
		dxgiFactory = factory;

		BOOL tearing = FALSE;
		if (auto factory5 = factory.try_as<IDXGIFactory5>())
			factory5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tearing, sizeof(tearing));

		desc = {};
		gameWidth = a_desc.BufferDesc.Width;
		gameHeight = a_desc.BufferDesc.Height;
		if (scale.on && (gameWidth != scale.renderWidth || gameHeight != scale.renderHeight)) {
			logger::warn("[Scale] Swap chain requested at {}x{}, expected {}x{}; using the requested size", gameWidth, gameHeight, scale.renderWidth, scale.renderHeight);
		}
		desc.Width = scale.on ? scale.displayWidth : gameWidth;
		desc.Height = scale.on ? scale.displayHeight : gameHeight;
		scale.on = scale.on && (gameWidth < desc.Width || gameHeight < desc.Height);
		desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;  // the game's back buffer format
		desc.SampleDesc.Count = 1;
		desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
		desc.BufferCount = 2;
		desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		desc.Flags = tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;

		const auto requested = std::min<std::uint32_t>(Config::Get().frameGenBackend.load(), 2);
		lastRequestedFg = requested;
		{
			auto& status = Config::GetStatus();
			std::scoped_lock lock(status.mutex);
			status.frameGenRequested = kFrameGenNames[requested];
		}
		IDXGISwapChain4* created = nullptr;
		const bool optiActive = OptiScalerBridge::IsActive();
		const bool optiFailedNoFfx = OptiScalerBridge::WillActivate() && !optiActive && !Ffx::HasFrameGeneration();
		if (optiActive || optiFailedNoFfx) {
			auto swapQueue = Interop::NativeQueue();
			if (!swapQueue) {
				logger::error("[FG] No D3D12 queue for OptiScaler swap chain");
				return nullptr;
			}
			if (optiActive && OptiScalerBridge::ShouldFeedFsrFg() && Ffx::HasFrameGeneration()) {
				frameGen = Backends::CreateFsrFrameGen();
				if (frameGen) {
					logger::info("[FG] OptiScaler (FSR FG + HUD-less feed): creating FFX FG swap chain");
					created = frameGen->CreateSwapChain(factory.get(), swapQueue.get(), window, desc);
					if (created)
						activeKind = 0;
					else {
						logger::warn("[FG] OptiScaler FSR FG swap chain creation failed; falling back to plain passthrough swap chain");
						frameGen.reset();
					}
				}
			}
			if (!created) {
				if (optiActive && OptiScalerBridge::ShouldFeedFsrFg())
					OptiScalerBridge::SetFeedFsrFg(false);
				frameGen = std::make_unique<PassthroughFrameGen>(optiActive ? "OptiScaler (passthrough)" : "Passthrough (no FG)");
				logger::info("[FG] {}: creating plain D3D12 swap chain", frameGen->ProviderName());
				created = frameGen->CreateSwapChain(factory.get(), swapQueue.get(), window, desc);
				if (!created) {
					frameGen.reset();
					return nullptr;
				}
				activeKind = 0;
			}
		} else {
			// The chosen generator first; if it cannot run on this GPU, fall back to FSR FG.
			for (const std::uint32_t kind : { requested, 0u }) {
				if (created || (kind == 0 && requested == 0 && frameGen))
					break;
				frameGen = MakeFrameGen(kind);
				if (!frameGen)
					continue;
				// DLSS-G builds its swap chain through Streamline and needs the proxy queue; FSR FG and XeFG
				// hand the queue straight to DXGI, which must get the real one.
				winrt::com_ptr<ID3D12CommandQueue> swapQueue;
				if (kind == 2)
					swapQueue.copy_from(Interop::Queue());
				else
					swapQueue = Interop::NativeQueue();
				if (!swapQueue) {
					logger::error("[FG] No D3D12 queue for the swap chain");
					frameGen.reset();
					return nullptr;
				}
				logger::info("[FG] {}: swap chain queue {}", kFrameGenNames[kind], swapQueue.get() == Interop::Queue() ? "direct" : "native (Streamline proxy bypassed)");
				created = frameGen->CreateSwapChain(factory.get(), swapQueue.get(), window, desc);
				if (created)
					activeKind = kind;
				if (!created) {
					frameGen.reset();
					if (kind != 0) {
						logger::warn("[FG] {} is not available on this GPU/system; falling back to FSR FG", kFrameGenNames[kind]);
						auto& status = Config::GetStatus();
						std::scoped_lock lock(status.mutex);
						status.backendNotes += std::string(kFrameGenNames[kind]) + " is not available on this GPU; using FSR FG instead.\n";
					}
				}
				if (kind == 0)
					break;
			}
		}
		if (!created)
			return nullptr;
		if (activeKind != requested)
			failedFgMask |= (1u << requested);
		swapChain.attach(created);
		if (!FetchBuffers() || !CreateBackBuffers(gameWidth, gameHeight, desc.Format) || !CreatePresentScaleResources()) {
			logger::error("[FG] Swap chain resources failed");
			for (auto& b : buffers)
				b = nullptr;
			swapChain = nullptr;
			frameGen.reset();
			scale.on = false;
			return nullptr;
		}

		CreateMenuInputs(desc.Width, desc.Height);
		if (scale.on)
			InstallNativeUiHooks();
		active = true;
		{
			auto& status = Config::GetStatus();
			std::scoped_lock lock(status.mutex);
			status.proxyActive = true;
			status.refreshRate = refreshRate;
			status.frameGenProvider = frameGen->ProviderName();
			status.frameGenMaxGenerated = std::max(1u, frameGen->MaxGeneratedFrames());
			status.frameGenKind = activeKind;
			status.frameGenState = "waiting for the first frame";
		}
		logger::info("[FG] D3D12 swap chain proxy active ({}x{}, {:.0f} Hz, tearing {})", desc.Width, desc.Height, refreshRate, tearing ? "yes" : "no");
		if (scale.on) {
			logger::info("[Scale] Render smaller: game and ENB render at {}x{}, FSR upscales each frame to {}x{} at present", gameWidth, gameHeight, desc.Width, desc.Height);
			auto& status = Config::GetStatus();
			std::scoped_lock lock(status.mutex);
			status.presentUpscaling = true;
		}
		return &proxy;
	}

	// Ends the UI redirect. Called at the game's present call, i.e. after the game's UI and overlay menus
	// (SKSE Menu Framework) but before ENB's present-time work: ENB wraps this swap chain, so its own passes
	// into the back buffer ran while the redirect was still on and were drawn into the UI layer as if they
	// were UI (purple boxes around the UI with Native-resolution UI).
	void CloseUiWindow()
	{
		nui.uiWindow = false;
		RestoreUiScreenSize();
		if (!nui.bound)
			return;
		auto* ctx = Interop::Context11();
		nui.bound = false;
		if (nui.viewportCount)
			nui.rsSetViewports(ctx, nui.viewportCount, nui.viewports.data());
		if (nui.scissorCount)
			nui.rsSetScissorRects(ctx, nui.scissorCount, nui.scissors.data());
		nui.omSetBlendState(ctx, nui.blend, nui.blendFactor, nui.sampleMask);
		ID3D11RenderTargetView* rtv = backBuffer.rtv.get();
		nui.omSetRenderTargets(ctx, 1, &rtv, nullptr);
	}

	void CaptureHUDLess()
	{
		++uiStartsThisFrame;
		if (scale.on)
			InstallGameContextHook();
		nui.uiWindow = true;
		// ImGui overlays (SKSE Menu Framework and its add-ons) size their canvas from the engine's screen-size
		// global, which holds the render size. During the UI pass report the display size so they lay out at
		// full resolution; the scene pass gets the render size back at present.
		if (scale.on && NativeUiWanted() && nui.hooked && !nui.failed && !uiScreenSize.active) {
			auto* size = ScreenSizeGlobal();
			if (size && size->width == gameWidth && size->height == gameHeight) {
				uiScreenSize.saved = *size;
				size->width = desc.Width;
				size->height = desc.Height;
				uiScreenSize.active = true;
				FSR4_TRACE_ONCE("[Scale] UI pass: engine screen size reported as the display size (ImGui overlays at full resolution)");
			} else if (size && !uiScreenSize.logged) {
				uiScreenSize.logged = true;
				logger::info("[Scale] Engine screen size is {}x{} (render {}x{}); left unchanged for the UI pass", size->width, size->height, gameWidth, gameHeight);
			}
		}
		if (!active || !hudLess || hudLessValid)  // first UI start of the frame only: later ones may hold UI
			return;
		Interop::Context11()->CopyResource(hudLess.tex11.get(), backBuffer.tex11.get());
		hudLessValid = true;
	}

	HRESULT ResizeBuffers(UINT a_count, UINT a_width, UINT a_height, DXGI_FORMAT a_format, UINT a_flags)
	{
		// DXGI: 0 keeps the current value. The FFX swap chain stores the count verbatim.
		const UINT count = a_count ? a_count : desc.BufferCount;
		const UINT flags = desc.Flags;  // keep our tearing flag regardless of what the game passes
		RestoreUiScreenSize();
		(void)a_flags;
		(void)a_format;

		RestoreFramebuffer();
		Interop::WaitIdle();  // nothing may still reference the old buffers
		buffers = {};
		full.Reset();
		fullScene.Reset();
		nui.source = nullptr;
		nui.layer = nullptr;
		nui.layerRtv = nullptr;
		nui.layerSrv = nullptr;
		nui.depth = nullptr;
		nui.depthDsv = nullptr;
		nui.failed = false;
		nui.drawn = false;
		nui.preUpscaled = false;
		nui.target = nullptr;
		probeFinal.Reset();
		probeFinalValid = false;
		fullRtv1 = nullptr;
		fullSrv1 = nullptr;
		// Render smaller: the real swap chain stays at the display size; the game's size is what it asks for.
		const UINT newGameW = a_width ? a_width : gameWidth;
		const UINT newGameH = a_height ? a_height : gameHeight;
		const HRESULT hr = scale.on ? swapChain->ResizeBuffers(count, scale.displayWidth, scale.displayHeight, desc.Format, flags)
		                            : swapChain->ResizeBuffers(count, a_width, a_height, desc.Format, flags);
		if (FAILED(hr))
			return hr;

		DXGI_SWAP_CHAIN_DESC1 resized{};
		swapChain->GetDesc1(&resized);
		const bool sizeChanged = resized.Width != desc.Width || resized.Height != desc.Height;
		desc = resized;
		const bool gameSizeChanged = scale.on ? (newGameW != gameWidth || newGameH != gameHeight) : sizeChanged;
		gameWidth = scale.on ? newGameW : desc.Width;
		gameHeight = scale.on ? newGameH : desc.Height;
		if (!FetchBuffers())
			return E_FAIL;
		if (gameSizeChanged && !CreateBackBuffers(gameWidth, gameHeight, desc.Format))
			return E_FAIL;
		if ((gameSizeChanged || sizeChanged) && !CreatePresentScaleResources())
			return E_FAIL;
		if (sizeChanged)
			CreateMenuInputs(desc.Width, desc.Height);
		frameGen->OnResize(desc);
		return S_OK;
	}

	void EnsureFrameGen()
	{
		if (!dxgiFactory || !window)
			return;
		if (OptiScalerBridge::IsActive() || (OptiScalerBridge::WillActivate() && !OptiScalerBridge::IsActive() && !Ffx::HasFrameGeneration()))
			return;
		const std::uint32_t wanted = std::min<std::uint32_t>(Config::Get().frameGenBackend.load(), 2u);
		if (wanted != lastRequestedFg) {
			failedFgMask &= ~(1u << wanted);
			lastRequestedFg = wanted;
			auto& status = Config::GetStatus();
			std::scoped_lock lock(status.mutex);
			status.frameGenRequested = kFrameGenNames[wanted];
		}
		if (wanted == activeKind && frameGen && swapChain)
			return;
		if (failedFgMask & (1u << wanted))
			return;
		if (wanted == 2u) {
			bool slLoaded = false;
			{
				auto& status = Config::GetStatus();
				std::scoped_lock lock(status.mutex);
				slLoaded = status.streamlineLoaded;
			}
			if (!slLoaded)
				return;  // DLSS-G requires Streamline initialized at startup
		}

		const std::uint32_t prevKind = activeKind;
		logger::info("[FG] Switching frame generator live: {} -> {}", kFrameGenNames[prevKind], kFrameGenNames[wanted]);

		Interop::WaitIdle();
		BOOL wasFullscreen = FALSE;
		if (swapChain) {
			if (SUCCEEDED(swapChain->GetFullscreenState(&wasFullscreen, nullptr)) && wasFullscreen)
				swapChain->SetFullscreenState(FALSE, nullptr);
			else
				wasFullscreen = FALSE;
		}
		buffers = {};
		swapChain = nullptr;
		frameGen.reset();

		IDXGISwapChain4* created = nullptr;
		std::uint32_t chosenKind = prevKind;
		std::vector<std::uint32_t> attempts = { wanted };
		if (prevKind != wanted)
			attempts.push_back(prevKind);
		if (wanted != 0u && prevKind != 0u)
			attempts.push_back(0u);

		for (const std::uint32_t kind : attempts) {
			frameGen = MakeFrameGen(kind);
			if (!frameGen) {
				if (kind == wanted)
					failedFgMask |= (1u << wanted);
				continue;
			}
			winrt::com_ptr<ID3D12CommandQueue> swapQueue;
			if (kind == 2u)
				swapQueue.copy_from(Interop::Queue());
			else
				swapQueue = Interop::NativeQueue();
			if (!swapQueue) {
				frameGen.reset();
				if (kind == wanted)
					failedFgMask |= (1u << wanted);
				continue;
			}
			created = frameGen->CreateSwapChain(dxgiFactory.get(), swapQueue.get(), window, desc);
			if (created) {
				chosenKind = kind;
				break;
			}
			frameGen.reset();
			if (kind == wanted) {
				failedFgMask |= (1u << wanted);
				logger::warn("[FG] Live switch to {} failed; falling back to {}", kFrameGenNames[wanted], kFrameGenNames[prevKind]);
			}
		}

		if (created) {
			swapChain.attach(created);
			if (wasFullscreen) {
				const HRESULT fsHr = swapChain->SetFullscreenState(TRUE, nullptr);
				if (FAILED(fsHr))
					logger::warn("[FG] Could not restore exclusive fullscreen after live switch (hr {:#x})", static_cast<std::uint32_t>(fsHr));
			}
			activeKind = chosenKind;
			FetchBuffers();
			wasGenerating = false;
			wasMenuFallback = false;
			simStartedThisFrame = false;
			renderSubmitStartedThisFrame = false;
			{
				auto& status = Config::GetStatus();
				std::scoped_lock lock(status.mutex);
				status.frameGenProvider = frameGen->ProviderName();
				status.frameGenMaxGenerated = std::max(1u, frameGen->MaxGeneratedFrames());
				status.frameGenKind = activeKind;
			}
			logger::info("[FG] Live frame generator now active: {}", frameGen->ProviderName());
		} else {
			logger::error("[FG] Live switch failed and fallback swap chain could not be recreated");
		}
	}

	HRESULT Present(UINT a_syncInterval, UINT a_flags)
	{
		if (a_flags & DXGI_PRESENT_TEST)
			return swapChain ? swapChain->Present(0, DXGI_PRESENT_TEST) : S_OK;
		EnsureFrameGen();
		if (!swapChain)
			return DXGI_ERROR_DEVICE_REMOVED;
		auto& settings = Config::Get();
		const bool trace = frameID < 3;
		auto step = [&](const char* a_step) {
			if (trace)
				logger::info("[Trace] Present #{}: {}", frameID, a_step);
		};
		step("start");

		// What frame generation does this frame, and why (shown in the menu and the overlay).
		const bool inMenu = Game::InMenu();
		const bool loading = Game::IsLoading();
		bool generate = false;
		bool menuFallback = false;
		std::string state;
		if (!frameGen) {
			state = "unavailable";
		} else if (frameGen->IsPassthrough()) {
			state = OptiScalerBridge::IsActive() ? "handled by OptiScaler" : "unavailable (OptiScaler failed to load)";
		} else if (OptiScalerBridge::IsActive()) {
			// Part 1B.3: FGInput=fsrfg always submits frames when frame data is valid.
			// Ignore Slop's FG on/off, 120 Hz, menu, and loading rules; OptiScaler's own FG toggle decides.
			if (inputs.valid && !loading) {
				generate = true;
				state = "handled by OptiScaler";
			} else if ((inMenu || loading) && menuDepth && menuMotion) {
				generate = true;
				menuFallback = true;
				state = "handled by OptiScaler";
			} else {
				state = "waiting for a rendered game frame";
			}
		} else if (!settings.frameGeneration.load()) {
			state = "off (setting)";
		} else if (refreshRate < 119.0 && !settings.frameGenerationLowRefresh.load()) {
			state = std::format("off: {:.0f} Hz display (enable 'Allow below 120 Hz')", refreshRate);
		} else if (loading && !settings.frameGenerationInLoading.load()) {
			state = "paused: loading screen ('Allow in loading screens' is off)";
		} else if (inMenu && !loading && !settings.frameGenerationInMenus.load()) {
			state = "paused: menu open ('Allow in menus' is off)";
		} else if (inputs.valid && !loading) {
			generate = true;
			state = "generating";
		} else if ((inMenu || loading) && menuDepth && menuMotion) {
			generate = true;
			menuFallback = true;
			state = loading ? "generating (loading screen)" : "generating (menu, no motion vectors)";
		} else {
			state = "waiting for a rendered game frame";
		}
		static std::uint32_t noInterpStreak = 0;
		bool reportedGen = generate;
		if (generate && frameGen) {
			if (frameGen->LastPresentGenerated()) {
				noInterpStreak = 0;
			} else if (++noInterpStreak > 15) {
				reportedGen = false;
				state = "not interpolating (check GPU/driver or log)";
			}
		} else {
			noInterpStreak = 0;
		}
		PublishState(reportedGen, state);

		// Real frame finished: count it and draw the overlay last, over the UI and SKSE Menu Framework.
		// Frame generation treats it like UI (it is not in the HUD-less copy).
		Diagnostics::OnRealFrame(reportedGen, GeneratedPerReal(), PresentCount());

		step("game state read");
		if (frameGen) {
			if (!simStartedThisFrame)
				frameGen->OnSimulationStart(frameID);
			if (!renderSubmitStartedThisFrame)
				frameGen->OnRenderSubmitStart(frameID);
			frameGen->OnPresentStart(frameID);
		}
		step("present-start marker");

		if (uiStartsThisFrame > 1 && !loggedUiStarts) {
			loggedUiStarts = true;
			logger::info("[Scale] The UI pass starts {} times per frame; only the first is used", uiStartsThisFrame);
		}
		uiStartsThisFrame = 0;
		// Native-resolution UI (ENB): the frame arrives without UI; upscale it and lay the UI layer on top.
		bool nativeUi = false;
		CloseUiWindow();  // normally already closed at the game's present call, before ENB's present work
		if (scale.on && nui.drawn && NativeUiWanted()) {
			if (savedFb.swapped)
				RestoreFramebuffer();
			preUiDone = false;
			nativeUi = PresentNativeUi();
			if (!nativeUi) {
				static bool warned = false;
				if (!warned) {
					warned = true;
					logger::warn("[Scale] Native UI composite failed; the UI of this frame is missing");
				}
			}
		}
		const bool sharpUi = !nativeUi && scale.on && preUiDone;
		if (savedFb.swapped && !sharpUi) {
			RestoreFramebuffer();  // safety: never leave the engine pointed at the full-size frame
			static bool warned = false;
			if (!warned) {
				warned = true;
				logger::warn("[Scale] Frame buffer was still enlarged at present without Sharp UI; restored");
			}
		}
		if (sharpUi) {
			RestoreFramebuffer();
			CompositeLate();  // ENB's window / SKSE Menu Framework drawn into the small buffer
		} else if (scale.on && !nativeUi) {
			BuildUiMask(hudLessValid);
		}
		bool fullFrame = sharpUi || nativeUi;  // 'full' holds the finished display-size frame
		// Main menu / loading screens without the native UI pass: no motion vectors, so a clean
		// resample beats FSR reset every frame.
		if (!fullFrame && scale.on && (Game::MenuScene() || !inputs.valid)) {
			fullFrame = StretchFallbackToFull(Interop::Context11());
			FSR4_TRACE_ONCE("[Scale] Menu / loading screen: resampled to display size (no FSR without motion vectors)");
		}
		// Recreate presentUpscaler before D3D11->D3D12 sync; if FSR failed to load in render-smaller mode
		// (e.g. deferred Ffx::Load() failure under OptiScaler), stretch the small frame to display size on D3D11
		// (and composite the native-res UI layer if present) so the image fills the screen instead of sitting in a corner.
		if (!fullFrame && scale.on && !EnsurePresentUpscaler()) {
			auto* ctx = Interop::Context11();
			if (StretchFallbackToFull(ctx)) {
				if (nui.drawn && nui.layer && NativeUiWanted())
					CompositeNativeUiLayer(ctx);
				fullFrame = true;
			}
		}
		// Guard against Native-UI hooks intercepting the overlay's OMSetRenderTargets call.
		const bool wasInside = nui.inside;
		nui.inside = true;
		if (fullFrame && full.rtv)
			Diagnostics::DrawOverlay(full.rtv.get(), desc.Width, desc.Height);
		else if (backBuffer.rtv)
			Diagnostics::DrawOverlay(backBuffer.rtv.get(), gameWidth, gameHeight);
		nui.inside = wasInside;
		RunProbe(fullFrame);

		// D3D11 must finish writing the back buffer / HUD-less / inputs before D3D12 reads them.
		Interop::D3D11ToD3D12();
		step("D3D11 -> D3D12 sync");

		auto* list = Interop::BeginCommandList(Interop::kScopeFrameGen);
		const UINT index = swapChain->GetCurrentBackBufferIndex();
		auto* real = buffers[index].get();
		auto* fake = backBuffer.res12.get();

		if (fullFrame) {
			// Scene already upscaled (or stretched fallback when FSR is unavailable); copy display-size buffer.
			auto* src = full.res12.get();
			Interop::Transition(list, src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
			Interop::Transition(list, real, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
			list->CopyResource(real, src);
			Interop::Transition(list, src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
			Interop::Transition(list, real, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
		} else if (scale.on) {
			// Render smaller: FSR upscales the finished frame (ENB and UI included) to the display size.
			const bool world = inputs.valid;
			auto* depth = world ? inputs.depth : presentDepth.get();
			auto* motion = world ? inputs.motion : presentMotion.get();
			ID3D12Resource* reads[] = { fake, uiMask.res12.get(), depth, motion };
			for (auto* r : reads)
				Interop::Transition(list, r, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			Interop::Transition(list, scaled.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
			bool upscaled = false;
			if (presentUpscaler) {
				Backends::UpscaleParams up;
				up.list = list;
				up.color = fake;
				up.depth = depth;
				up.motion = motion;
				up.reactive = uiMask.res12.get();
				up.output = scaled.get();
				up.renderWidth = gameWidth;
				up.renderHeight = gameHeight;
				up.displayWidth = desc.Width;
				up.displayHeight = desc.Height;
				up.jitterX = world ? inputs.jitterX : 0.0f;
				up.jitterY = world ? inputs.jitterY : 0.0f;
				up.sharpness = OptiScalerBridge::IsActive() ? 0.0f : settings.enbSharpness.load();
				up.frameTimeMs = Game::DeltaTime() * 1000.0f;
				up.reset = !world || inputs.reset || !presentHistoryValid;  // no world: plain spatial upscale
				up.camera = inputs.camera;
				upscaled = presentUpscaler->Dispatch(up);
				presentHistoryValid = upscaled && world;
			}
			for (auto* r : reads)
				Interop::Transition(list, r, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
			probeFinalValid = false;
			if (upscaled) {
				Interop::Transition(list, scaled.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_SOURCE);
				Interop::Transition(list, real, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
				list->CopyResource(real, scaled.get());
				if (probe.load() && probeFinal) {
					auto* pf = probeFinal.res12.get();
					Interop::Transition(list, pf, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
					list->CopyResource(pf, scaled.get());
					Interop::Transition(list, pf, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
					probeFinalValid = true;
				}
				Interop::Transition(list, scaled.get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
				Interop::Transition(list, real, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
			} else {
				// Per-frame FSR dispatch failed: route to the guarded stretch (+ native UI) fallback on D3D11.
				Interop::Transition(list, scaled.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
				Interop::ExecuteCommandList();
				Interop::D3D12ToD3D11();
				auto* ctx = Interop::Context11();
				const bool stretched = StretchFallbackToFull(ctx);
				if (stretched && nui.drawn && nui.layer && NativeUiWanted())
					CompositeNativeUiLayer(ctx);
				Interop::D3D11ToD3D12();
				list = Interop::BeginCommandList(Interop::kScopeFrameGen);
				Interop::Transition(list, real, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
				if (stretched) {
					auto* src = full.res12.get();
					Interop::Transition(list, src, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
					list->CopyResource(real, src);
					Interop::Transition(list, src, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
					fullFrame = true;
				} else {
					D3D12_TEXTURE_COPY_LOCATION dst{ real, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
					D3D12_TEXTURE_COPY_LOCATION src{ fake, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX };
					Interop::Transition(list, fake, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
					list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
					Interop::Transition(list, fake, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
				}
				Interop::Transition(list, real, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
			}
		} else {
			Interop::Transition(list, fake, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
			Interop::Transition(list, real, D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
			list->CopyResource(real, fake);
			Interop::Transition(list, fake, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
			Interop::Transition(list, real, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
		}

		// Real wall-clock frame time (QPC) for frame generation pacing (Game::DeltaTime() is clamped
		// and drops to 0 in menus/loading, which makes XeFG interpolation jitter violently).
		static LARGE_INTEGER lastPresentQpc{};
		LARGE_INTEGER nowQpc{};
		QueryPerformanceCounter(&nowQpc);
		float realFrameTimeMs = 16.67f;
		if (lastPresentQpc.QuadPart != 0 && qpf.QuadPart > 0) {
			const double ms = static_cast<double>(nowQpc.QuadPart - lastPresentQpc.QuadPart) * 1000.0 / static_cast<double>(qpf.QuadPart);
			realFrameTimeMs = static_cast<float>(std::clamp(ms, 1.0, 100.0));
		}
		lastPresentQpc = nowQpc;

		static bool wasLoading = false;
		static std::uint32_t lastFgRenderW = 0, lastFgRenderH = 0;
		const bool fgSizeChanged = !menuFallback && (inputs.renderWidth != lastFgRenderW || inputs.renderHeight != lastFgRenderH);
		if (!menuFallback && inputs.renderWidth && inputs.renderHeight) {
			lastFgRenderW = inputs.renderWidth;
			lastFgRenderH = inputs.renderHeight;
		}
		// History break (FG just turned on, loading transition, render size change, reset requested).
		const bool reset = generate && (!wasGenerating || inputs.reset || menuFallback != wasMenuFallback || loading != wasLoading || fgSizeChanged);
		wasLoading = loading;

		Backends::FrameGenParams p;
		p.list = list;
		p.depth = menuFallback ? menuDepth.get() : inputs.depth;
		p.motion = menuFallback ? menuMotion.get() : inputs.motion;
		// Render smaller: the HUD-less copy is at the render size, the frame is not - leave it out.
		p.hudLess = (hudLessValid && !menuFallback && !scale.on) ? hudLess.res12.get() :
		            (fullFrame && !menuFallback) ? fullScene.res12.get() : nullptr;  // full-size scene without UI
		p.backBuffer = real;
		p.renderWidth = menuFallback ? desc.Width : inputs.renderWidth;
		p.renderHeight = menuFallback ? desc.Height : inputs.renderHeight;
		p.displayWidth = desc.Width;
		p.displayHeight = desc.Height;
		p.jitterX = menuFallback ? 0.0f : inputs.jitterX;
		p.jitterY = menuFallback ? 0.0f : inputs.jitterY;
		p.frameTimeMs = realFrameTimeMs;
		p.generate = generate;
		p.reset = reset;
		p.frameID = frameID;
		p.camera = inputs.camera;
		step("back buffer copied");
		frameGen->BeforePresent(p);
		step("frame generator dispatched");

		Interop::ExecuteCommandList();
		frameGen->OnCommandListExecuted();

		const UINT sync = EffectiveSync(a_syncInterval, generate);
		const UINT flags = (sync == 0 && (desc.Flags & DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING)) ? DXGI_PRESENT_ALLOW_TEARING : 0;
		(void)a_flags;
		step("command list executed");
		const HRESULT hr = swapChain->Present(sync, flags);
		step("presented");
		frameGen->OnPresentEnd(frameID);

		// Next frame's D3D11 writes must wait until D3D12 has consumed this frame's inputs.
		Interop::D3D12ToD3D11();
		if (trace)
			logger::info("[Trace] Present #{}: done, hr {:#x}", frameID, static_cast<std::uint32_t>(hr));

		++frameID;
		simStartedThisFrame = false;
		renderSubmitStartedThisFrame = false;
		wasGenerating = generate;
		wasMenuFallback = menuFallback;
		preUiDone = false;
		nui.drawn = false;
		nui.preUpscaled = false;
		nui.uiWindow = false;
		nui.target = nullptr;
		inputs.valid = false;
		inputs.reset = false;
		hudLessValid = false;

		Pace(frameGen.get(), reportedGen, GeneratedPerReal(), sync);
		return hr;
	}

	// ------------------------------------------------------------------------------------
	// Without the proxy (exclusive fullscreen, another frame generator, proxy failure): hook the
	// game's own swap chain Present for the FPS statistics and the overlay.
	// ------------------------------------------------------------------------------------
	namespace
	{
		using Present_t = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
		Present_t originalPresent = nullptr;

		HRESULT STDMETHODCALLTYPE NativePresent(IDXGISwapChain* a_self, UINT a_sync, UINT a_flags)
		{
			if (a_flags & DXGI_PRESENT_TEST)
				return originalPresent(a_self, a_sync, a_flags);
			Diagnostics::OnRealFrame(false, 0, 0);
			bool drew = false;
			if (a_self && Interop::Device11() && Config::Get().showOverlay.load()) {
				winrt::com_ptr<ID3D11Texture2D> bb;
				if (SUCCEEDED(a_self->GetBuffer(0, IID_PPV_ARGS(bb.put()))) && bb) {
					D3D11_TEXTURE2D_DESC td{};
					bb->GetDesc(&td);
					winrt::com_ptr<ID3D11RenderTargetView> rtv;
					if (SUCCEEDED(Interop::Device11()->CreateRenderTargetView(bb.get(), nullptr, rtv.put())) && rtv) {
						Diagnostics::DrawOverlay(rtv.get(), td.Width, td.Height);
						drew = true;
					}
				}
			}
			if (!drew) {
				auto& fb = Game::RT(RE::RENDER_TARGETS::kFRAMEBUFFER);
				if (fb.RTV && fb.texture) {
					D3D11_TEXTURE2D_DESC td{};
					fb.texture->GetDesc(&td);
					Diagnostics::DrawOverlay(fb.RTV, td.Width, td.Height);
				}
			}
			const UINT sync = EffectiveSync(a_sync);
			// Tearing is only allowed when the swap chain was created for it; drop it when forcing VSync on.
			const UINT flags = sync ? (a_flags & ~DXGI_PRESENT_ALLOW_TEARING) : a_flags;
			const HRESULT hr = originalPresent(a_self, sync, flags);
			Pace(nullptr, false, 0, sync);
			return hr;
		}
	}

	void HookNativePresent(IDXGISwapChain* a_swapChain, const std::string& a_reason)
	{
		PublishState(false, "unavailable: " + a_reason);
		if (!a_swapChain || originalPresent)
			return;
		if (DXGI_SWAP_CHAIN_DESC scd{}; SUCCEEDED(a_swapChain->GetDesc(&scd))) {
			QueryPerformanceFrequency(&qpf);
			refreshRate = QueryRefreshRate(scd.OutputWindow);
			auto& status = Config::GetStatus();
			std::scoped_lock lock(status.mutex);
			status.refreshRate = refreshRate;
		}
		auto** vtable = *reinterpret_cast<void***>(a_swapChain);
		DWORD old = 0;
		if (!VirtualProtect(&vtable[8], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
			logger::warn("[Overlay] Could not hook Present; the overlay is unavailable");
			return;
		}
		originalPresent = reinterpret_cast<Present_t>(vtable[8]);
		vtable[8] = reinterpret_cast<void*>(&NativePresent);
		VirtualProtect(&vtable[8], sizeof(void*), old, &old);
		logger::info("[Overlay] Hooked the game's swap chain Present (no frame generation proxy)");
	}
}

// ---- FSR4Diag probe exports ---------------------------------------------------------------------
extern "C" DLLEXPORT bool FSR4S_SetProbe(std::uint32_t a_version, FSR4Probe::Callback a_callback)
{
	if (a_version != FSR4Probe::kVersion) {
		logger::warn("[Probe] FSR4Diag probe version {} refused (this build: {})", a_version, FSR4Probe::kVersion);
		return false;
	}
	SwapChain::SetProbe(a_callback);
	logger::info("[Probe] FSR4Diag {}", a_callback ? "attached" : "detached");
	return true;
}

extern "C" DLLEXPORT bool FSR4S_GetSharpUi() { return Config::Get().enbSharpUI.load(); }
extern "C" DLLEXPORT void FSR4S_SetSharpUi(bool a_on) { Config::Get().enbSharpUI = a_on; }  // live, not saved
extern "C" DLLEXPORT const char* FSR4S_Version() { return Config::kVersion; }
