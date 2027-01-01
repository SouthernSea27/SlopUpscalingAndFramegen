#include "Upscaler.h"

#include <optional>

#include "Backends.h"
#include "Config.h"
#include "Diagnostics.h"
#include "Ffx.h"
#include "NeuralRendering.h"
#include "OptiScalerBridge.h"
#include "Game.h"
#include "Hooks.h"
#include "Interop.h"
#include "SwapChain.h"

namespace Upscaler
{
	namespace
	{
		std::atomic<bool> resetRequested{ false };
	}

	void RequestHistoryReset()
	{
		resetRequested = true;
		SwapChain::RequestHistoryReset();
	}

	namespace
	{
		// ---- shaders ------------------------------------------------------------------------
		constexpr std::string_view kEncodeCS = R"(
cbuffer CB : register(b0) { uint2 RenderSize; uint2 Pad; };
Texture2D<float2> TAAMask : register(t0);
Texture2D<float> Depth : register(t1);
RWTexture2D<float> Reactive : register(u0);
RWTexture2D<float> DepthOut : register(u1);

[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)
{
	if (any(id.xy >= RenderSize))
		return;
	float2 mask = TAAMask[id.xy];
	Reactive[id.xy] = Pad.x != 0 ? 0.0 : saturate(mask.x * 0.1 + mask.y);  // same weighting Community Shaders uses
	DepthOut[id.xy] = Depth[id.xy];
}
)";

		constexpr std::string_view kFullscreenVS = R"(
struct VSOut { float4 Position : SV_POSITION; float2 TexCoord : TEXCOORD; };
VSOut main(uint id : SV_VertexID)
{
	VSOut o;
	o.Position = float4((float)(id / 2) * 4.0 - 1.0, (float)(id % 2) * 4.0 - 1.0, 0.0, 1.0);
	o.TexCoord = float2((float)(id / 2) * 2.0, 1.0 - (float)(id % 2) * 2.0);
	return o;
}
)";

		// Shared by the two resolve passes: render-size data sits in the top-left of each
		// full-size target; sample it with the jitter removed and stretch to the full target.
		constexpr std::string_view kResolveCommon = R"(
struct VSOut { float4 Position : SV_POSITION; float2 TexCoord : TEXCOORD; };
cbuffer CB : register(b0) { float2 Ratio; float2 InvScreen; float2 Jitter; float2 Pad; };
SamplerState Linear : register(s0);
float2 SourceUV(float2 uv)
{
	float2 src = uv * Ratio - Jitter * InvScreen;
	return clamp(src, 0.0, Ratio - 0.5 * InvScreen);
}
)";

		constexpr std::string_view kDepthPS = R"(
Texture2D<float4> RefractionNormals : register(t0);
Texture2D<float> DepthTex : register(t1);
struct PSOut { float4 RefractionNormals : SV_TARGET0; float SAOCameraZ : SV_TARGET1; float Depth : SV_Depth; };
PSOut main(VSOut i)
{
	PSOut o;
	float2 uv = SourceUV(i.TexCoord);
	o.RefractionNormals = RefractionNormals.SampleLevel(Linear, uv, 0);
	o.Depth = DepthTex.SampleLevel(Linear, uv, 0);
	o.SAOCameraZ = o.Depth;
	return o;
}
)";

		constexpr std::string_view kUnderwaterPS = R"(
Texture2D<float> UnderwaterMask : register(t0);
float main(VSOut i) : SV_TARGET
{
	return UnderwaterMask.SampleLevel(Linear, SourceUV(i.TexCoord), 0);
}
)";

		struct EncodeCB
		{
			std::uint32_t renderSize[2];
			std::uint32_t pad[2];
		};

		struct ResolveCB
		{
			float ratio[2];
			float invScreen[2];
			float jitter[2];
			float pad[2];
		};

		// ---- D3D11 objects -----------------------------------------------------------------------
		winrt::com_ptr<ID3D11ComputeShader> encodeCS;
		winrt::com_ptr<ID3D11VertexShader> fullscreenVS;
		winrt::com_ptr<ID3D11PixelShader> depthPS, underwaterPS;
		winrt::com_ptr<ID3D11Buffer> encodeCB, resolveCB;
		winrt::com_ptr<ID3D11SamplerState> linearSampler;
		winrt::com_ptr<ID3D11DepthStencilState> depthWriteAlways;
		winrt::com_ptr<ID3D11BlendState> noBlend;
		winrt::com_ptr<ID3D11RasterizerState> noCull;
		bool d3d11Ready = false;
		bool d3d11Failed = false;

		// Shared textures, all display-size; the render-size region is used at the top-left.
		Interop::SharedTexture colorShared, outputShared, depthShared, motionShared, reactiveShared;

		// ---- active upscaler backend -----------------------------------------------------------
		std::unique_ptr<Backends::IUpscaler> backend;
		std::uint32_t backendKind = UINT32_MAX;          // kind currently created
		std::uint32_t backendWidth = 0, backendHeight = 0;
		std::uint32_t failedKindMask = 0;                // kinds that failed; retried when the setting changes
		std::uint32_t lastRequestedKind = UINT32_MAX;
		Backends::Camera camera;                         // this frame's camera, captured in PostProcessing

		// ---- per-frame state (render thread) -------------------------------------------------------
		bool frameActive = false;        // FSR replaces TAA this frame
		bool presentActive = false;      // render smaller (ENB): jittered, no TAA, FSR runs at present
		bool lastFrameActive = false;
		std::uint32_t renderWidth = 0, renderHeight = 0;
		std::uint32_t lastRenderWidth = 0;
		float jitterX = 0.0f, jitterY = 0.0f;
		float engineScaleX = 0.0f, engineScaleY = 0.0f;
		float prevRatioX = 1.0f, prevRatioY = 1.0f;
		bool savedTAA = false;
		bool originalTAA = true;
		bool historyReset = true;
		bool upscalingAtStartup = true;  // engine resolution hooks installed (always, so upscaling can be switched on live)
		bool* fxaaFlag = nullptr;         // engine FXAA switch: off while FSR runs, the game's own value otherwise
		bool originalFxaa = false;
		bool optiScalerRatioOverrideActive = false;

		void SetError(const std::string& a_message)
		{
			logger::error("[Upscaler] {}", a_message);
			auto& status = Config::GetStatus();
			std::scoped_lock lock(status.mutex);
			status.lastError = a_message;
		}

		float RatioFor(std::uint32_t a_quality) { return Config::QualityRatio(a_quality); }

		// When OptiScaler is active with FSR as Slop's upscaler input, query OptiScaler's
		// effective upscale ratio via ffxQuery about twice a second (or on quality change)
		// so OptiScaler's "Upscale Ratio Override" sliders take effect live without restart.
		float EffectiveRenderScale(std::uint32_t a_quality, bool& a_overrideActive)
		{
			a_overrideActive = false;
			const float fallback = RatioFor(a_quality);
			if (!OptiScalerBridge::IsActive() || !backend || backendKind != 0u)
				return fallback;

			static std::uint32_t cachedQuality = UINT32_MAX;
			static float cachedScale = 0.0f;
			static auto lastQuery = std::chrono::steady_clock::time_point{};
			const auto now = std::chrono::steady_clock::now();
			if (cachedQuality != a_quality || (now - lastQuery) >= std::chrono::milliseconds(500)) {
				cachedQuality = a_quality;
				lastQuery = now;
				const float upscaleRatio = backend->QueryUpscaleRatio(a_quality);
				cachedScale = (upscaleRatio >= 1.0f) ? std::min(1.0f, 1.0f / upscaleRatio) : 0.0f;
			}
			if (cachedScale > 0.0f) {
				a_overrideActive = std::fabs(cachedScale - fallback) > 0.005f;
				return cachedScale;
			}
			return fallback;
		}

		float Halton(std::int32_t a_index, std::int32_t a_base)
		{
			float f = 1.0f, result = 0.0f;
			for (std::int32_t i = a_index; i > 0; i /= a_base) {
				f /= static_cast<float>(a_base);
				result += f * static_cast<float>(i % a_base);
			}
			return result;
		}

		bool InitD3D11()
		{
			if (d3d11Ready || d3d11Failed)
				return d3d11Ready;
			auto* device = Interop::Device11();

			auto cs = Interop::Compile(kEncodeCS, "main", "cs_5_0", "FSR4 encode");
			auto vs = Interop::Compile(kFullscreenVS, "main", "vs_5_0", "FSR4 fullscreen");
			auto dps = Interop::Compile(std::string(kResolveCommon) + std::string(kDepthPS), "main", "ps_5_0", "FSR4 depth resolve");
			auto ups = Interop::Compile(std::string(kResolveCommon) + std::string(kUnderwaterPS), "main", "ps_5_0", "FSR4 underwater resolve");
			if (!cs || !vs || !dps || !ups) {
				d3d11Failed = true;
				SetError("Shader compilation failed (see log)");
				return false;
			}

			try {
				winrt::check_hresult(device->CreateComputeShader(cs->GetBufferPointer(), cs->GetBufferSize(), nullptr, encodeCS.put()));
				winrt::check_hresult(device->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, fullscreenVS.put()));
				winrt::check_hresult(device->CreatePixelShader(dps->GetBufferPointer(), dps->GetBufferSize(), nullptr, depthPS.put()));
				winrt::check_hresult(device->CreatePixelShader(ups->GetBufferPointer(), ups->GetBufferSize(), nullptr, underwaterPS.put()));

				D3D11_BUFFER_DESC cb{};
				cb.Usage = D3D11_USAGE_DYNAMIC;
				cb.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
				cb.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
				cb.ByteWidth = sizeof(EncodeCB);
				winrt::check_hresult(device->CreateBuffer(&cb, nullptr, encodeCB.put()));
				cb.ByteWidth = sizeof(ResolveCB);
				winrt::check_hresult(device->CreateBuffer(&cb, nullptr, resolveCB.put()));

				D3D11_SAMPLER_DESC sampler{};
				sampler.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
				sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
				sampler.MaxLOD = D3D11_FLOAT32_MAX;
				winrt::check_hresult(device->CreateSamplerState(&sampler, linearSampler.put()));

				D3D11_DEPTH_STENCIL_DESC ds{};
				ds.DepthEnable = TRUE;
				ds.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
				ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
				winrt::check_hresult(device->CreateDepthStencilState(&ds, depthWriteAlways.put()));

				D3D11_BLEND_DESC blend{};
				blend.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
				blend.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
				blend.IndependentBlendEnable = TRUE;
				winrt::check_hresult(device->CreateBlendState(&blend, noBlend.put()));

				D3D11_RASTERIZER_DESC rs{};
				rs.FillMode = D3D11_FILL_SOLID;
				rs.CullMode = D3D11_CULL_NONE;
				winrt::check_hresult(device->CreateRasterizerState(&rs, noCull.put()));
			} catch (const winrt::hresult_error& e) {
				d3d11Failed = true;
				SetError(std::format("D3D11 object creation failed: 0x{:08X}", static_cast<std::uint32_t>(e.code())));
				return false;
			}
			d3d11Ready = true;
			return true;
		}

		template <class T>
		void Upload(ID3D11Buffer* a_buffer, const T& a_data)
		{
			D3D11_MAPPED_SUBRESOURCE mapped{};
			auto* ctx = Interop::Context11();
			if (SUCCEEDED(ctx->Map(a_buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
				std::memcpy(mapped.pData, &a_data, sizeof(T));
				ctx->Unmap(a_buffer, 0);
			}
		}

		// (Re)creates the display-size shared textures to match the engine's targets.
		bool EnsureSharedTextures()
		{
			auto& main = Game::RT(RE::RENDER_TARGETS::kMAIN);
			auto& motion = Game::RT(RE::RENDER_TARGETS::kMOTION_VECTOR);
			if (!main.texture || !motion.texture)
				return false;

			D3D11_TEXTURE2D_DESC mainDesc{}, motionDesc{};
			main.texture->GetDesc(&mainDesc);
			motion.texture->GetDesc(&motionDesc);

			if (colorShared && colorShared.desc.Width == mainDesc.Width && colorShared.desc.Height == mainDesc.Height && colorShared.desc.Format == mainDesc.Format)
				return true;

			constexpr UINT srvUav = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
			const bool ok =
				colorShared.Create(mainDesc.Width, mainDesc.Height, mainDesc.Format, srvUav, "FSR4 color") &&
				outputShared.Create(mainDesc.Width, mainDesc.Height, mainDesc.Format, srvUav, "FSR4 output") &&
				depthShared.Create(mainDesc.Width, mainDesc.Height, DXGI_FORMAT_R32_FLOAT, srvUav, "FSR4 depth") &&
				motionShared.Create(motionDesc.Width, motionDesc.Height, motionDesc.Format, srvUav, "FSR4 motion") &&
				reactiveShared.Create(mainDesc.Width, mainDesc.Height, DXGI_FORMAT_R8_UNORM, srvUav, "FSR4 reactive");
			if (!ok) {
				colorShared.Reset();
				SetError("Could not create shared textures");
				return false;
			}
			logger::info("[Upscaler] Shared textures {}x{} (color format {}, motion format {})",
				mainDesc.Width, mainDesc.Height, static_cast<int>(mainDesc.Format), static_cast<int>(motionDesc.Format));
			{
				// Every size the upscaler relies on, to catch a mismatch between them.
				auto sizeOf = [](ID3D11Resource* a_res) {
					D3D11_TEXTURE2D_DESC d{};
					if (a_res)
						static_cast<ID3D11Texture2D*>(a_res)->GetDesc(&d);
					return std::format("{}x{}", d.Width, d.Height);
				};
				auto& depth = Game::DS(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);
				ID3D11Resource* depthRes = nullptr;
				if (depth.depthSRV)
					reinterpret_cast<ID3D11ShaderResourceView*>(depth.depthSRV)->GetResource(&depthRes);
				const auto* state = RE::BSGraphics::State::GetSingleton();
				logger::info("[Scale] Sizes: main {}, motion {}, depth {}, frame buffer {}, engine screen {}x{}, viewport {}x{}, render {}x{}",
					sizeOf(reinterpret_cast<ID3D11Resource*>(main.texture)), sizeOf(reinterpret_cast<ID3D11Resource*>(motion.texture)), sizeOf(depthRes),
					sizeOf(reinterpret_cast<ID3D11Resource*>(Game::RT(RE::RENDER_TARGETS::kFRAMEBUFFER).texture)),
					state ? state->screenWidth : 0, state ? state->screenHeight : 0,
					state ? state->frameBufferViewport[0] : 0, state ? state->frameBufferViewport[1] : 0, renderWidth, renderHeight);
				if (depthRes)
					depthRes->Release();
				Diagnostics::LogScaleEnvironment();
			}
			return true;
		}

		void AddNote(const std::string& a_note)
		{
			logger::warn("[Upscaler] {}", a_note);
			auto& status = Config::GetStatus();
			std::scoped_lock lock(status.mutex);
			if (status.backendNotes.find(a_note) == std::string::npos)
				status.backendNotes += a_note + "\n";
		}

		std::unique_ptr<Backends::IUpscaler> MakeUpscaler(std::uint32_t a_kind)
		{
			switch (static_cast<Backends::UpscalerKind>(a_kind)) {
			case Backends::UpscalerKind::kXeSS: return Backends::CreateXessUpscaler();
			case Backends::UpscalerKind::kDLSS: return Backends::CreateDlssUpscaler();
			default: return Backends::CreateFsrUpscaler();
			}
		}

		// ENB present: the ENB profile is used, and it always runs FSR (its own version/sharpness settings).
		bool EnbPresent()
		{
			static const bool enb = [] {
				auto& st = Config::GetStatus();
				std::scoped_lock lock(st.mutex);
				return st.enbDetected;
			}();
			return enb;
		}

		const char* KindName(std::uint32_t a_kind)
		{
			switch (a_kind) {
			case 1: return "XeSS";
			case 2: return "DLSS";
			default: return "FSR";
			}
		}

		// Creates the requested backend for this display size; falls back to FSR if it cannot run.
		bool EnsureBackend(std::uint32_t a_width, std::uint32_t a_height)
		{
			const bool optiActive = OptiScalerBridge::IsActive();
			std::uint32_t wanted = optiActive ? 0u :
			                       (EnbPresent() ? std::min<std::uint32_t>(Config::Get().enbUpscalerBackend.load(), 1u) :
			                                       std::min<std::uint32_t>(Config::Get().upscalerBackend.load(), 2u));
			const bool versionChanged = !optiActive && Config::upscalerVersionDirty.exchange(false);
			if (wanted != lastRequestedKind) {
				failedKindMask &= ~(1u << wanted);  // a fresh choice gets a fresh attempt
				lastRequestedKind = wanted;
			}
			if (failedKindMask & (1u << wanted))
				wanted = 0;

			if (backend && backendKind == wanted && backendWidth == a_width && backendHeight == a_height && !(versionChanged && wanted == 0))
				return true;

			if (backend) {
				Interop::WaitIdle();  // backends may only be destroyed with no GPU work in flight
				backend.reset();
			}
			backendKind = UINT32_MAX;
			for (const std::uint32_t kind : { wanted, 0u }) {
				if (failedKindMask & (1u << kind))
					continue;
				auto candidate = MakeUpscaler(kind);
				if (!candidate) {
					AddNote(std::format("{}: runtime DLLs not found", KindName(kind)));
					failedKindMask |= 1u << kind;
					continue;
				}
				if (!candidate->Create(Interop::Device12(), a_width, a_height)) {
					AddNote(std::format("{}: not supported on this GPU/driver (see log)", KindName(kind)));
					failedKindMask |= 1u << kind;
					continue;
				}
				backend = std::move(candidate);
				backendKind = kind;
				break;
			}
			if (!backend) {
				SetError("No upscaler could be created");
				return false;
			}
			backendWidth = a_width;
			backendHeight = a_height;
			historyReset = true;
			const auto provider = backend->ProviderName();
			logger::info("[Upscaler] Active: {}", provider);
			auto& status = Config::GetStatus();
			std::scoped_lock lock(status.mutex);
			status.upscalerProvider = provider;
			return true;
		}

		// Is FSR usable at all right now (independent of the user setting)?
		// One-frame log of the draws between the upscale and the UI: which game targets each pass reads and
		// writes and at what size. Requested from the menu (Diagnostics); used to find passes that still
		// assume the render size.
		namespace PassDump
		{
			std::atomic<bool> requested{ false };
			bool active = false;
			bool afterUpscale = false;
			bool headerLogged = false;
			bool upscaleLogged = false;
			bool waitingLogged = false;
			int emptyFrames = 0;
			int draws = 0;
			using DrawFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
			using DrawIndexedFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
			using DispatchFn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
			DrawFn originalDraw = nullptr;
			DrawIndexedFn originalDrawIndexed = nullptr;
			DispatchFn originalDispatch = nullptr;
			constexpr int kMaxLines = 400;

			// Frames rendered while a menu pauses the world have no passes: the header is written with the
			// first pass, and an empty frame re-arms the capture for the next one.
			void Header()
			{
				if (!headerLogged) {
					headerLogged = true;
					logger::info("[PassDump] Begin: render {}x{}, screen {}x{} (full-screen passes and compute, frame start to UI)",
						renderWidth, renderHeight, Game::ScreenWidth(), Game::ScreenHeight());
				}
				if (afterUpscale && !upscaleLogged) {
					upscaleLogged = true;
					logger::info("[PassDump] ---- upscale (FSR) ----");
				}
			}


			std::string Name(ID3D11Resource* a_res)
			{
				if (!a_res)
					return "null";
				for (int i = 0; i < RE::RENDER_TARGETS::kTOTAL; ++i) {
					auto& rt = Game::RT(static_cast<RE::RENDER_TARGET>(i));
					if (reinterpret_cast<ID3D11Resource*>(rt.texture) == a_res)
						return std::format("RT{}", i);
					if (reinterpret_cast<ID3D11Resource*>(rt.textureCopy) == a_res)
						return std::format("RT{}copy", i);
				}
				for (int i = 0; i < RE::RENDER_TARGETS_DEPTHSTENCIL::kTOTAL; ++i) {
					auto& ds = Game::DS(static_cast<RE::RENDER_TARGET_DEPTHSTENCIL>(i));
					if (reinterpret_cast<ID3D11Resource*>(ds.texture) == a_res)
						return std::format("DS{}", i);
				}
				return std::format("{:X}", reinterpret_cast<std::uintptr_t>(a_res) & 0xFFFFFF);
			}

			std::string Describe(ID3D11Resource* a_res)
			{
				if (!a_res)
					return "-";
				std::string out = Name(a_res);
				winrt::com_ptr<ID3D11Texture2D> tex;
				if (SUCCEEDED(a_res->QueryInterface(IID_PPV_ARGS(tex.put())))) {
					D3D11_TEXTURE2D_DESC d{};
					tex->GetDesc(&d);
					out += std::format(" {}x{} f{}", d.Width, d.Height, static_cast<int>(d.Format));
				}
				return out;
			}

			// Whole frame: only full-screen style passes (a quad or a triangle), not the thousands of scene meshes.
			void LogDraw(ID3D11DeviceContext* a_ctx, const char* a_kind, UINT a_count)
			{
				if (a_count > 6 || ++draws > kMaxLines)
					return;
				Header();
				ID3D11RenderTargetView* rtvs[2]{};
				ID3D11DepthStencilView* dsv = nullptr;
				a_ctx->OMGetRenderTargets(2, rtvs, &dsv);
				std::string targets;
				for (auto* v : rtvs) {
					if (!v)
						continue;
					winrt::com_ptr<ID3D11Resource> r;
					v->GetResource(r.put());
					targets += Describe(r.get()) + "; ";
					v->Release();
				}
				if (dsv) {
					winrt::com_ptr<ID3D11Resource> r;
					dsv->GetResource(r.put());
					targets += "depth " + Describe(r.get());
					dsv->Release();
				}
				UINT vpCount = 1;
				D3D11_VIEWPORT vp{};
				a_ctx->RSGetViewports(&vpCount, &vp);
				ID3D11ShaderResourceView* srvs[8]{};
				a_ctx->PSGetShaderResources(0, 8, srvs);
				std::string reads;
				for (int i = 0; i < 8; ++i) {
					if (!srvs[i])
						continue;
					winrt::com_ptr<ID3D11Resource> r;
					srvs[i]->GetResource(r.put());
					reads += std::format("t{}={}; ", i, Describe(r.get()));
					srvs[i]->Release();
				}
				ID3D11PixelShader* ps = nullptr;
				a_ctx->PSGetShader(&ps, nullptr, nullptr);
				logger::info("[PassDump] {} #{} {}({}) PS {:X} | viewport {}x{} at {},{} | writes {} | reads {}", afterUpscale ? "post " : "scene", draws, a_kind, a_count,
					reinterpret_cast<std::uintptr_t>(ps) & 0xFFFFFF, vp.Width, vp.Height, vp.TopLeftX, vp.TopLeftY, targets, reads);
				if (ps)
					ps->Release();
			}

			void LogDispatch(ID3D11DeviceContext* a_ctx, UINT a_x, UINT a_y)
			{
				if (++draws > kMaxLines)
					return;
				Header();
				ID3D11UnorderedAccessView* uavs[4]{};
				a_ctx->CSGetUnorderedAccessViews(0, 4, uavs);
				std::string writes;
				for (int i = 0; i < 4; ++i) {
					if (!uavs[i])
						continue;
					winrt::com_ptr<ID3D11Resource> r;
					uavs[i]->GetResource(r.put());
					writes += std::format("u{}={}; ", i, Describe(r.get()));
					uavs[i]->Release();
				}
				ID3D11ShaderResourceView* srvs[8]{};
				a_ctx->CSGetShaderResources(0, 8, srvs);
				std::string reads;
				for (int i = 0; i < 8; ++i) {
					if (!srvs[i])
						continue;
					winrt::com_ptr<ID3D11Resource> r;
					srvs[i]->GetResource(r.put());
					reads += std::format("t{}={}; ", i, Describe(r.get()));
					srvs[i]->Release();
				}
				ID3D11ComputeShader* cs = nullptr;
				a_ctx->CSGetShader(&cs, nullptr, nullptr);
				logger::info("[PassDump] {} #{} Dispatch({}x{}) CS {:X} | writes {} | reads {}", afterUpscale ? "post " : "scene", draws, a_x, a_y,
					reinterpret_cast<std::uintptr_t>(cs) & 0xFFFFFF, writes, reads);
				if (cs)
					cs->Release();
			}

			void STDMETHODCALLTYPE HookDispatch(ID3D11DeviceContext* a_ctx, UINT a_x, UINT a_y, UINT a_z)
			{
				if (active)
					LogDispatch(a_ctx, a_x, a_y);
				originalDispatch(a_ctx, a_x, a_y, a_z);
			}

			// Diagnostics: skip one full-screen pass after the upscale (numbered per frame) to find the one that
			// draws an artefact. 0 = skip nothing.
			std::atomic<int> skipPass{ 0 };
			std::atomic<bool> ignoreReactive{ false };  // diagnostics: FSR without the reactive mask
			std::atomic<int> lastPostCount{ 0 };
			bool postPhase = false;
			int postIndex = 0;

			bool SkipThis(UINT a_count)
			{
				if (!postPhase || a_count == 0 || a_count > 6)
					return false;
				++postIndex;
				const int skip = skipPass.load();
				return skip > 0 && postIndex == skip;
			}

			void STDMETHODCALLTYPE HookDraw(ID3D11DeviceContext* a_ctx, UINT a_count, UINT a_start)
			{
				if (active)
					LogDraw(a_ctx, "Draw", a_count);
				if (SkipThis(a_count))
					return;
				originalDraw(a_ctx, a_count, a_start);
			}

			void STDMETHODCALLTYPE HookDrawIndexed(ID3D11DeviceContext* a_ctx, UINT a_count, UINT a_start, INT a_base)
			{
				if (active)
					LogDraw(a_ctx, "DrawIndexed", a_count);
				if (SkipThis(a_count))
					return;
				originalDrawIndexed(a_ctx, a_count, a_start, a_base);
			}

			// Installed from the post-processing hook, on the context the image-space passes are drawn with
			// (2.0.15/2.0.16 patched it from the frame-start hook and caught nothing).
			void EnsureHooks()
			{
				if (originalDraw)
					return;
				auto* ctx = reinterpret_cast<ID3D11DeviceContext*>(Game::Renderer()->context);
				if (!ctx)
					return;
				{
					auto** vtable = *reinterpret_cast<void***>(ctx);
					DWORD old = 0;
					if (VirtualProtect(&vtable[12], sizeof(void*) * 2, PAGE_EXECUTE_READWRITE, &old)) {
						originalDrawIndexed = reinterpret_cast<DrawIndexedFn>(vtable[12]);
						originalDraw = reinterpret_cast<DrawFn>(vtable[13]);
						vtable[12] = reinterpret_cast<void*>(&HookDrawIndexed);
						vtable[13] = reinterpret_cast<void*>(&HookDraw);
						VirtualProtect(&vtable[12], sizeof(void*) * 2, old, &old);
					}
					if (VirtualProtect(&vtable[41], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
						originalDispatch = reinterpret_cast<DispatchFn>(vtable[41]);
						vtable[41] = reinterpret_cast<void*>(&HookDispatch);
						VirtualProtect(&vtable[41], sizeof(void*), old, &old);
					}
				}
				logger::info("[PassDump] Draw hooks {} (context {:X})", originalDraw ? "installed" : "FAILED", reinterpret_cast<std::uintptr_t>(ctx));
			}

			// Another mod can overwrite the context's table after us; put the hooks back on top (chaining to
			// whatever is there now) when a capture starts.
			bool HooksIntact()
			{
				auto* ctx = reinterpret_cast<ID3D11DeviceContext*>(Game::Renderer()->context);
				if (!ctx)
					return false;
				auto** vtable = *reinterpret_cast<void***>(ctx);
				return vtable[12] == reinterpret_cast<void*>(&HookDrawIndexed) && vtable[13] == reinterpret_cast<void*>(&HookDraw);
			}

			void Begin()
			{
				if (!originalDraw || !requested.exchange(false))
					return;
				if (!waitingLogged) {
					waitingLogged = true;
					logger::info("[PassDump] Armed: capturing the next frame that draws the world");
				}
				draws = 0;
				afterUpscale = false;
				headerLogged = false;
				upscaleLogged = false;
				active = true;
			}

			void MarkUpscale()
			{
				postPhase = true;
				postIndex = 0;
				if (!active)
					return;
				afterUpscale = true;
			}

			void End()
			{
				if (postPhase) {
					postPhase = false;
					lastPostCount = postIndex;
				}
				if (!active)
					return;
				active = false;
				if (draws == 0) {
					requested = true;  // the world was paused (menu open): capture the next rendered frame
					if (++emptyFrames % 300 == 0)
						logger::info("[PassDump] Still waiting: {} frames without full-screen passes (hooks intact: {}, upscaling this frame: {})",
							emptyFrames, HooksIntact() ? "yes" : "no", afterUpscale ? "yes" : "no");
					return;
				}
				emptyFrames = 0;
				waitingLogged = false;
				logger::info("[PassDump] End: {} passes{}", draws, draws > kMaxLines ? " (log capped)" : "");
			}
		}

		// The game's depth-of-field effect (dialogue/camera blur) takes its in-focus area from data that does
		// not line up below 100%: the sharp area lands beside the subject. The INI switch does not reach it,
		// so the effect itself is switched off while rendering smaller and restored otherwise.
		void SuppressDepthOfFieldEffect(bool a_off)
		{
			static bool forced = false;
			static bool savedActive = true;
			static bool savedEnabled = true;
			auto* ism = RE::ImageSpaceManager::GetSingleton();
			if (!ism || ism->effects.capacity() <= RE::ImageSpaceManager::ImageSpaceEffectEnum::DepthOfField)
				return;
			auto* effect = static_cast<RE::ImageSpaceEffectDepthOfField*>(ism->effects[RE::ImageSpaceManager::ImageSpaceEffectEnum::DepthOfField]);
			if (!effect)
				return;
			if (a_off) {
				if (!forced) {
					savedActive = effect->active;
					savedEnabled = effect->enabled;
					forced = true;
					logger::info("[Upscaler] Depth-of-field effect off while rendering below 100% (its focus area does not line up)");
				}
				effect->active = false;
				effect->enabled = false;
			} else if (forced) {
				effect->active = savedActive;
				effect->enabled = savedEnabled;
				forced = false;
				logger::info("[Upscaler] Depth-of-field effect restored");
			}
		}

		bool CanUpscale()
		{
			if (!Interop::IsReady() || d3d11Failed || (failedKindMask & 1u) != 0)
				return false;
			if (OptiScalerBridge::IsActive())
				return Ffx::IsLoaded();
			if (OptiScalerBridge::WillActivate() && !Ffx::IsLoaded()) {
				const std::uint32_t wanted = EnbPresent() ? std::min<std::uint32_t>(Config::Get().enbUpscalerBackend.load(), 1u)
				                                          : std::min<std::uint32_t>(Config::Get().upscalerBackend.load(), 2u);
				if (wanted == 0u)
					return false;  // deferred Ffx::Load() failed; don't shrink/jitter when FSR is selected
			}
			return true;
		}

		// ---- passes --------------------------------------------------------------------------

		// Reactive mask + R32 depth (compute), colour + motion vectors (copies), render-size region.
		void CopyInputs(bool a_withColor)
		{
			auto* ctx = Interop::Context11();
			auto& taaMask = Game::RT(RE::RENDER_TARGETS::kTEMPORAL_AA_MASK);
			auto& depth = Game::DS(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);

			{
				Interop::StateBackup backup(ctx);
				Upload(encodeCB.get(), EncodeCB{ { renderWidth, renderHeight }, { PassDump::ignoreReactive.load() ? 1u : 0u, 0u } });
				static bool maskLogged = false;
				if (!maskLogged && taaMask.texture) {
					maskLogged = true;
					D3D11_TEXTURE2D_DESC d{};
					reinterpret_cast<ID3D11Texture2D*>(taaMask.texture)->GetDesc(&d);
					logger::info("[Upscaler] TAA mask {}x{} f{} (render {}x{})", d.Width, d.Height, static_cast<int>(d.Format), renderWidth, renderHeight);
				}
				ID3D11Buffer* cbs[] = { encodeCB.get() };
				ID3D11ShaderResourceView* srvs[] = { taaMask.SRV, depth.depthSRV };
				ID3D11UnorderedAccessView* uavs[] = { reactiveShared.uav.get(), depthShared.uav.get() };
				ctx->OMSetRenderTargets(0, nullptr, nullptr);
				ctx->CSSetShader(encodeCS.get(), nullptr, 0);
				ctx->CSSetConstantBuffers(0, 1, cbs);
				ctx->CSSetShaderResources(0, 2, srvs);
				ctx->CSSetUnorderedAccessViews(0, 2, uavs, nullptr);
				ctx->Dispatch((renderWidth + 7) / 8, (renderHeight + 7) / 8, 1);
				ID3D11ShaderResourceView* nullSrv[2]{};
				ID3D11UnorderedAccessView* nullUav[2]{};
				ctx->CSSetShaderResources(0, 2, nullSrv);
				ctx->CSSetUnorderedAccessViews(0, 2, nullUav, nullptr);
			}

			const D3D11_BOX box{ 0, 0, 0, renderWidth, renderHeight, 1 };
			ctx->CopySubresourceRegion(motionShared.tex11.get(), 0, 0, 0, 0, Game::RT(RE::RENDER_TARGETS::kMOTION_VECTOR).texture, 0, &box);
			if (a_withColor)
				ctx->CopySubresourceRegion(colorShared.tex11.get(), 0, 0, 0, 0, Game::RT(RE::RENDER_TARGETS::kMAIN).texture, 0, &box);
		}

		bool DispatchUpscaler()
		{
			auto& settings = Config::Get();
			const std::uint32_t displayWidth = Game::ScreenWidth();
			const std::uint32_t displayHeight = Game::ScreenHeight();

			Interop::D3D11ToD3D12();
			auto* list = Interop::BeginCommandList(Interop::kScopeUpscale);

			ID3D12Resource* inputs[] = { colorShared.res12.get(), depthShared.res12.get(), motionShared.res12.get(), reactiveShared.res12.get() };
			for (auto* res : inputs)
				Interop::Transition(list, res, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
			Interop::Transition(list, outputShared.res12.get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

			Backends::UpscaleParams p;
			p.list = list;
			p.color = colorShared.res12.get();
			p.depth = depthShared.res12.get();
			p.motion = motionShared.res12.get();
			p.reactive = reactiveShared.res12.get();
			p.output = outputShared.res12.get();
			p.renderWidth = renderWidth;
			p.renderHeight = renderHeight;
			p.displayWidth = displayWidth;
			p.displayHeight = displayHeight;
			// Backends.h convention: the value FSR takes as jitterOffset.
			p.jitterX = -jitterX;
			p.jitterY = -jitterY;
			{
				if (OptiScalerBridge::IsActive()) {
					p.sharpness = 0.0f;  // OptiScaler owns sharpening
				} else {
					// ENB profile has its own sharpness.
					static const bool enb = [] {
						auto& st = Config::GetStatus();
						std::scoped_lock lock(st.mutex);
						return st.enbDetected;
					}();
					p.sharpness = enb ? settings.enbSharpness.load() : settings.sharpness.load();
				}
			}
			p.frameTimeMs = Game::DeltaTime() * 1000.0f;
			p.reset = historyReset || resetRequested.exchange(false);
			p.camera = camera;

			const bool ok = backend->Dispatch(p);

			// DLSS 5 Neural Rendering on the upscaled frame (still linear HDR, before the tone map).
			if (ok && !OptiScalerBridge::IsActive() && !EnbPresent() && settings.neuralRendering.load()) {
				static bool initTried = false;
				if (!initTried) {
					initTried = true;
					NeuralRendering::Init(Interop::Device12());
				}
				if (NeuralRendering::Available()) {
					NeuralRendering::Tuning tuning;
					tuning.intensity = settings.neuralRenderingIntensity.load();
					NeuralRendering::Apply(p, outputShared.res12.get(), tuning);
				}
				auto& status = Config::GetStatus();
				std::scoped_lock lock(status.mutex);
				status.neuralRenderingStatus = NeuralRendering::StatusText();
			}

			for (auto* res : inputs)
				Interop::Transition(list, res, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
			Interop::Transition(list, outputShared.res12.get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON);
			Interop::ExecuteCommandList();
			Interop::D3D12ToD3D11();

			if (!ok) {
				static std::uint32_t failures = 0;
				if (++failures == 1)
					SetError(std::format("{} dispatch failed (see log)", backend->ProviderName()));
				return false;
			}

			historyReset = false;
			Interop::Context11()->CopyResource(Game::RT(RE::RENDER_TARGETS::kMAIN).texture, outputShared.tex11.get());
			return true;
		}

		// Stretches depth, refraction normals, SAO camera-Z and the underwater mask from render
		// size to full size so the image-space effects that run afterwards see full-size data.
		void ResolveDepth()
		{
			auto* ctx = Interop::Context11();
			auto& depth = Game::DS(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN);
			auto& depthCopy = Game::DS(RE::RENDER_TARGETS_DEPTHSTENCIL::kMAIN_COPY);
			auto& refraction = Game::RT(RE::RENDER_TARGETS::kREFRACTION_NORMALS);
			auto& saoZ = Game::RT(RE::RENDER_TARGETS::kSAO_CAMERAZ);
			auto& underwater = Game::RT(RE::RENDER_TARGETS::kUNDERWATER_MASK);
			if (!depth.texture || !depth.views[0] || !depthCopy.texture || !depthCopy.depthSRV ||
				!refraction.texture || !refraction.textureCopy || !refraction.SRVCopy || !refraction.RTV || !saoZ.RTV ||
				!underwater.texture || !underwater.textureCopy || !underwater.SRVCopy || !underwater.RTV)
				return;

			const float screenW = static_cast<float>(Game::ScreenWidth());
			const float screenH = static_cast<float>(Game::ScreenHeight());

			Interop::StateBackup backup(ctx);

			ResolveCB cb{};
			cb.ratio[0] = static_cast<float>(renderWidth) / screenW;
			cb.ratio[1] = static_cast<float>(renderHeight) / screenH;
			cb.invScreen[0] = 1.0f / screenW;
			cb.invScreen[1] = 1.0f / screenH;
			cb.jitter[0] = jitterX;
			cb.jitter[1] = jitterY;
			Upload(resolveCB.get(), cb);

			ID3D11Buffer* cbs[] = { resolveCB.get() };
			ID3D11SamplerState* samplers[] = { linearSampler.get() };
			ctx->IASetInputLayout(nullptr);
			ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			ctx->VSSetShader(fullscreenVS.get(), nullptr, 0);
			ctx->PSSetConstantBuffers(0, 1, cbs);
			ctx->PSSetSamplers(0, 1, samplers);
			ctx->RSSetState(noCull.get());
			ctx->OMSetBlendState(noBlend.get(), nullptr, 0xFFFFFFFF);

			D3D11_VIEWPORT viewport{ 0.0f, 0.0f, screenW, screenH, 0.0f, 1.0f };
			ctx->RSSetViewports(1, &viewport);

			// Depth, refraction normals and SAO camera-Z.
			if (depthCopy.texture != depth.texture)
				ctx->CopyResource(depthCopy.texture, depth.texture);
			ctx->CopyResource(refraction.textureCopy, refraction.texture);
			{
				ID3D11ShaderResourceView* srvs[] = { refraction.SRVCopy, depthCopy.depthSRV };
				ID3D11RenderTargetView* rtvs[] = { refraction.RTV, saoZ.RTV };
				ctx->OMSetDepthStencilState(depthWriteAlways.get(), 0);
				ctx->OMSetRenderTargets(2, rtvs, depth.views[0]);
				ctx->PSSetShaderResources(0, 2, srvs);
				ctx->PSSetShader(depthPS.get(), nullptr, 0);
				ctx->Draw(3, 0);
				ID3D11ShaderResourceView* nullSrv[2]{};
				ctx->PSSetShaderResources(0, 2, nullSrv);
			}
			// Post-processing (depth of field) reads depth through the copy, since the main depth stays bound
			// as the depth target. Refresh it from the now full-size depth, or it keeps the render-size layout
			// and the blur follows a stretched copy of the scene's shapes.
			if (depthCopy.texture != depth.texture) {
				ctx->OMSetRenderTargets(0, nullptr, nullptr);
				ctx->CopyResource(depthCopy.texture, depth.texture);
				FSR4_TRACE_ONCE("[Upscaler] Depth copy refreshed at full size for post-processing");
			}

			// Underwater mask is a half-size target.
			viewport.Width = screenW * 0.5f;
			viewport.Height = screenH * 0.5f;
			ctx->RSSetViewports(1, &viewport);
			ctx->CopyResource(underwater.textureCopy, underwater.texture);
			{
				ID3D11ShaderResourceView* srvs[] = { underwater.SRVCopy };
				ID3D11RenderTargetView* rtvs[] = { underwater.RTV };
				ctx->OMSetDepthStencilState(nullptr, 0);
				ctx->OMSetRenderTargets(1, rtvs, nullptr);
				ctx->PSSetShaderResources(0, 1, srvs);
				ctx->PSSetShader(underwaterPS.get(), nullptr, 0);
				ctx->Draw(3, 0);
				ID3D11ShaderResourceView* nullSrv[1]{};
				ctx->PSSetShaderResources(0, 1, nullSrv);
			}
			ctx->OMSetRenderTargets(0, nullptr, nullptr);
		}

		void PublishStatus()
		{
			auto& status = Config::GetStatus();
			std::scoped_lock lock(status.mutex);
			status.renderWidth = renderWidth;
			status.renderHeight = renderHeight;
			status.displayWidth = static_cast<std::uint32_t>(Game::ScreenWidth() * SwapChain::PresentScaleFactor() + 0.5f);
			status.displayHeight = static_cast<std::uint32_t>(Game::ScreenHeight() * SwapChain::PresentScaleFactor() + 0.5f);
			status.optiScalerRatioOverrideActive = optiScalerRatioOverrideActive;
		}

		void CaptureCamera()
		{
			camera = {};
			camera.nearPlane = Game::CameraNear();
			camera.farPlane = Game::CameraFar();
			camera.fovVerticalRad = Game::VerticalFOVRad();
			camera.aspect = static_cast<float>(Game::ScreenWidth()) / static_cast<float>(std::max(1u, Game::ScreenHeight()));

			auto* niCamera = RE::Main::WorldRootCamera();
			if (!niCamera)
				return;
			// NiCamera world rotation columns: 0 = forward, 1 = up, 2 = right.
			const auto& m = niCamera->world.rotate.entry;
			const auto& t = niCamera->world.translate;
			for (int i = 0; i < 3; ++i) {
				camera.forward[i] = m[i][0];
				camera.up[i] = m[i][1];
				camera.right[i] = m[i][2];
			}
			camera.position[0] = t.x;
			camera.position[1] = t.y;
			camera.position[2] = t.z;

			Game::CameraViewData data;
			if (Game::FindCameraViewData(niCamera, data)) {
				std::copy_n(data.view, 16, camera.view);
				std::copy_n(data.proj, 16, camera.projection);
				std::copy_n(data.projUnjittered, 16, camera.projectionUnjittered);
				std::copy_n(data.viewProjUnjittered, 16, camera.viewProjUnjittered);
				std::copy_n(data.prevViewProjUnjittered, 16, camera.prevViewProjUnjittered);
			}
		}

		// ---- hooks -------------------------------------------------------------------------------

		struct UpdateJitter
		{
			static void thunk(RE::BSGraphics::State* a_state)
			{
				FSR4_TRACE_ONCE("Game hook UpdateJitter (first call)");
				PassDump::Begin();  // whole frame, when requested from the menu
				auto& settings = Config::Get();
				SwapChain::Marker(SwapChain::MarkerKind::kSimulationStart);
				// Render smaller (ENB): FSR runs at present on the whole frame; the engine only jitters.
				presentActive = SwapChain::PresentScaling() && !Game::MenuScene();  // menus: resampled, not jittered
				const bool wantUpscaling = OptiScalerBridge::IsActive() || settings.upscaling.load();
				frameActive = !SwapChain::PresentScaling() && upscalingAtStartup && wantUpscaling && CanUpscale() && !Game::IsLoading();

				auto* taa = Game::TAAEnabledFlag();
				if (taa && !savedTAA) {
					originalTAA = *taa;
					savedTAA = true;
				}
				// With FSR on, the engine must render as if TAA were on (jitter, TAA mask,
				// motion vectors); the TAA pass itself is switched off in PostProcessing.
				if (taa && (frameActive || presentActive))
					*taa = true;
				else if (taa && lastFrameActive)
					*taa = originalTAA;

				original(a_state);

				const std::uint32_t screenW = Game::ScreenWidth();
				const std::uint32_t screenH = Game::ScreenHeight();
				engineScaleX = Game::ProjectionPosScaleX();
				engineScaleY = Game::ProjectionPosScaleY();

				optiScalerRatioOverrideActive = false;
				if (frameActive) {
					// ENB composites assuming a full-size scene; a lower render resolution ends up in the top-left corner.
					static const bool enb = [] {
						auto& st = Config::GetStatus();
						std::scoped_lock lock(st.mutex);
						return st.enbDetected;
					}();
					const float ratio = (enb && !settings.lowerResolutionWithEnb.load()) ? 1.0f : EffectiveRenderScale(settings.quality.load(), optiScalerRatioOverrideActive);
					renderWidth = std::max(1u, static_cast<std::uint32_t>(screenW * ratio));
					renderHeight = std::max(1u, static_cast<std::uint32_t>(screenH * ratio));
					const float scaleX = static_cast<float>(renderWidth) / static_cast<float>(screenW);
					const float scaleY = static_cast<float>(renderHeight) / static_cast<float>(screenH);

					const float upscale = static_cast<float>(screenW) / static_cast<float>(renderWidth);
					const auto phases = std::max(1, static_cast<std::int32_t>(8.0f * upscale * upscale));
					const auto index = static_cast<std::int32_t>(Game::FrameCount() % phases) + 1;
					jitterX = Halton(index, 2) - 0.5f;
					jitterY = Halton(index, 3) - 0.5f;

					Game::ProjectionPosScaleX() = -2.0f * jitterX / static_cast<float>(renderWidth);
					Game::ProjectionPosScaleY() = 2.0f * jitterY / static_cast<float>(renderHeight);

					Game::DRSPrevWidthRatio() = prevRatioX;
					Game::DRSPrevHeightRatio() = prevRatioY;
					Game::DRSWidthRatio() = scaleX;
					Game::DRSHeightRatio() = scaleY;
					Game::DRSLock() = 1;
					prevRatioX = scaleX;
					prevRatioY = scaleY;

					if (renderWidth != lastRenderWidth || !lastFrameActive)
						historyReset = true;
					lastRenderWidth = renderWidth;
				} else if (presentActive) {
					// The engine renders at the (smaller) swap chain size; jitter for an upscale to display size.
					renderWidth = screenW;
					renderHeight = screenH;
					const float upscale = SwapChain::PresentScaleFactor();
					const auto phases = std::max(1, static_cast<std::int32_t>(8.0f * upscale * upscale));
					const auto index = static_cast<std::int32_t>(Game::FrameCount() % phases) + 1;
					jitterX = Halton(index, 2) - 0.5f;
					jitterY = Halton(index, 3) - 0.5f;
					Game::ProjectionPosScaleX() = -2.0f * jitterX / static_cast<float>(renderWidth);
					Game::ProjectionPosScaleY() = 2.0f * jitterY / static_cast<float>(renderHeight);
					prevRatioX = prevRatioY = 1.0f;
					// The swap chain is already render-sized; the engine's own dynamic resolution must not shrink it again.
					Game::DRSWidthRatio() = Game::DRSHeightRatio() = 1.0f;
					Game::DRSPrevWidthRatio() = Game::DRSPrevHeightRatio() = 1.0f;
				} else {
					renderWidth = screenW;
					renderHeight = screenH;
					// Vanilla TAA jitter, in pixels, for frame generation.
					jitterX = -engineScaleX * static_cast<float>(screenW) / 2.0f;
					jitterY = engineScaleY * static_cast<float>(screenH) / 2.0f;
					prevRatioX = prevRatioY = 1.0f;
					if (upscalingAtStartup) {
						// We own the dynamic-resolution ratios once the engine controller is patched out.
						Game::DRSWidthRatio() = Game::DRSHeightRatio() = 1.0f;
						Game::DRSPrevWidthRatio() = Game::DRSPrevHeightRatio() = 1.0f;
					}
				}
				static bool wasLoadingJitter = false;
				const bool loadingNow = Game::IsLoading();
				if (loadingNow != wasLoadingJitter)
					historyReset = true;
				wasLoadingJitter = loadingNow;
				// FXAA follows the live upscaling switch: off while FSR runs, the game's setting otherwise.
				if (fxaaFlag && frameActive != lastFrameActive)
					*fxaaFlag = frameActive ? false : originalFxaa;
				lastFrameActive = frameActive;
			}
			static inline decltype(&thunk) original = nullptr;
		};

		struct PostProcessing
		{
			static void thunk(void* a_manager, std::uint32_t a_arg2, std::uint32_t a_target, void* a_arg4, bool a_arg5)
			{
				FSR4_TRACE_ONCE("Game hook PostProcessing (first call)");
				// Diagnostics only: the draw hooks go in when a capture or a pass skip is asked for, never with ENB.
				if (!EnbPresent() && (PassDump::requested.load() || PassDump::skipPass.load() > 0))
					PassDump::EnsureHooks();
				const bool wantFrameGen = SwapChain::IsActive() && (OptiScalerBridge::IsActive() ? OptiScalerBridge::ShouldFeedFsrFg() : Config::Get().frameGeneration.load());
				bool inputsReady = false;
				CaptureCamera();
				SwapChain::Marker(SwapChain::MarkerKind::kRenderSubmitStart);

				if ((frameActive || presentActive || wantFrameGen) && Interop::IsReady() && InitD3D11() && EnsureSharedTextures()) {
					CopyInputs(frameActive);
					inputsReady = true;

					if (frameActive && EnsureBackend(Game::ScreenWidth(), Game::ScreenHeight()) && DispatchUpscaler()) {
						ResolveDepth();
						// Everything after this point is full size: colour and depth have been brought to display
						// size, so the post-process passes (depth of field, its half-size blur) must see a full
						// frame too. Leaving the ratios at the render scale made depth of field cover only part
						// of the screen. UpdateJitter sets them again next frame from its own copy.
						Game::DRSWidthRatio() = 1.0f;
						Game::DRSHeightRatio() = 1.0f;
						Game::DRSPrevWidthRatio() = 1.0f;
						Game::DRSPrevHeightRatio() = 1.0f;
						Game::DRSLock() = 1;
						if (auto* renderer = RE::BSGraphics::Renderer::GetSingleton())
							renderer->UpdateViewPort(0, 0, true);
						Game::UpdateCameraData();  // refresh the per-frame constants accordingly
						FSR4_TRACE_ONCE("[Upscaler] Post-processing after the upscale runs at full size (depth of field included)");
						PassDump::MarkUpscale();
					}
				}

				auto& inputs = SwapChain::Inputs();
				inputs.valid = inputsReady;
				inputs.depth = depthShared.res12.get();
				inputs.motion = motionShared.res12.get();
				inputs.renderWidth = renderWidth;
				inputs.renderHeight = renderHeight;
				inputs.jitterX = -jitterX;  // Backends.h convention (FSR's jitterOffset)
				inputs.jitterY = -jitterY;
				static bool wasLoadingPost = false;
				const bool loadingPost = Game::IsLoading();
				inputs.reset = inputs.reset || (loadingPost != wasLoadingPost);
				wasLoadingPost = loadingPost;
				inputs.camera = camera;
				PublishStatus();

				auto* taa = Game::TAAEnabledFlag();
				if ((frameActive || presentActive) && taa)
					*taa = false;  // FSR resolves this frame (here, or at present when rendering smaller)
				SuppressDepthOfFieldEffect(frameActive && static_cast<float>(renderWidth) < static_cast<float>(Game::ScreenWidth()));
				original(a_manager, a_arg2, a_target, a_arg4, a_arg5);
			}
			static inline decltype(&thunk) original = nullptr;
		};

		// Restores the engine's own camera/viewport state before the UI and grabs the HUD-less
		// scene for frame generation.
		struct DrawInterfaceStart
		{
			static void thunk(std::int64_t a1)
			{
				FSR4_TRACE_ONCE("Game hook DrawInterfaceStart (first call)");
				PassDump::End();
				if (presentActive && !frameActive) {
					Game::ProjectionPosScaleX() = engineScaleX;  // the UI is not jittered
					Game::ProjectionPosScaleY() = engineScaleY;
					Game::UpdateCameraData();
				}
				if (frameActive) {
					Game::ProjectionPosScaleX() = engineScaleX;
					Game::ProjectionPosScaleY() = engineScaleY;
					Game::DRSPrevWidthRatio() = 1.0f;
					Game::DRSPrevHeightRatio() = 1.0f;
					Game::DRSWidthRatio() = 1.0f;
					Game::DRSHeightRatio() = 1.0f;
					Game::DRSLock() = 1;
					if (auto* renderer = RE::BSGraphics::Renderer::GetSingleton())
						renderer->UpdateViewPort(0, 0, true);
					Game::UpdateCameraData();
				}
				SwapChain::CaptureHUDLess();
				if (presentActive)
					SwapChain::UpscaleBeforeUI();  // ENB Sharp UI: the UI then draws at full size
				original(a1);
			}
			static inline decltype(&thunk) original = nullptr;
		};

		// Precipitation occlusion and face-gen textures must render at full size.
		struct RenderPrecipitation
		{
			static void thunk()
			{
				FSR4_TRACE_ONCE("Game hook RenderPrecipitation (first call)");
				Game::DRSLock() = 1;
				original();
				Game::DRSLock() = 0;
			}
			static inline decltype(&thunk) original = nullptr;
		};

		struct FaceGenUpdate
		{
			static void thunk()
			{
				FSR4_TRACE_ONCE("Game hook FaceGenUpdate (first call)");
				Game::DRSLock() = 1;
				original();
				Game::DRSLock() = 0;
			}
			static inline decltype(&thunk) original = nullptr;
		};

		struct FaceGenCopyRenderTarget
		{
			static RE::NiTexture::RendererData* thunk(RE::BSGraphics::Renderer* a_renderer, std::uint32_t a_target, D3D11_USAGE a_usage)
			{
				FSR4_TRACE_ONCE("Game hook FaceGenCopyRenderTarget (first call)");
				auto* data = Game::Renderer();
				auto* source = data->renderTargets[a_target].texture;
				if (!source)
					return nullptr;
				// The manager is stored inline at this address (not behind a pointer).
				static REL::Relocation<RE::BSGraphics::RenderTargetManager*> manager{ RELOCATION_ID(524970, 411451) };
				const auto& props = manager->renderTargetData[a_target];
				using CreateTexture = RE::NiTexture::RendererData* (*)(RE::BSGraphics::Renderer*, std::uint32_t, std::uint32_t, const void*, D3D11_USAGE, DXGI_FORMAT, bool);
				static REL::Relocation<CreateTexture> createTexture{ RELOCATION_ID(75511, 77303) };
				auto* texture = createTexture(a_renderer, props.width, props.height, nullptr, a_usage, DXGI_FORMAT_R8G8B8A8_UNORM, false);
				if (!texture || !texture->texture)
					return texture;
				reinterpret_cast<ID3D11DeviceContext*>(data->context)->CopyResource(texture->texture, source);
				return texture;
			}
			static inline decltype(&thunk) original = nullptr;
		};

		struct InitFXAA
		{
			static void thunk()
			{
				FSR4_TRACE_ONCE("Game hook InitFXAA (first call)");
				original();
				fxaaFlag = reinterpret_cast<bool*>(REL::RelocationID(513281, 391028).address());
				originalFxaa = *fxaaFlag;
				if (OptiScalerBridge::IsActive() || Config::Get().upscaling.load())
					*fxaaFlag = false;  // FSR replaces it
			}
			static inline decltype(&thunk) original = nullptr;
		};
	}

	void InstallHooks()
	{
		upscalingAtStartup = Ffx::IsLoaded() || OptiScalerBridge::WillActivate();  // independent of the setting: upscaling switches on and off live
		const bool ae = REL::Module::IsAE();
		const bool gog = !GetModuleHandleW(L"steam_api64.dll");

		Hooks::WriteCall<UpdateJitter>(REL::RelocationID(75460, 77245).address() + (ae ? (gog ? 0x133 : 0xE2) : 0xE5), "UpdateJitter");
		Hooks::WriteCall<PostProcessing>(REL::RelocationID(100430, 107148).address() + (ae ? 0x1E7 : 0x1F0), "PostProcessing");
		Hooks::Detour<DrawInterfaceStart>(REL::RelocationID(79947, 82084).address(), "DrawInterfaceStart");

		if (!upscalingAtStartup) {
			logger::info("[Upscaler] AMD runtime not loaded; engine resolution hooks not installed (frame generation only)");
			return;
		}

		// The engine's own dynamic-resolution controller would fight our ratios.
		REL::safe_write(REL::RelocationID(35556, 36555).address() + 0x2D, REL::NOP5, sizeof(REL::NOP5));
		Hooks::WriteCall<RenderPrecipitation>(REL::RelocationID(35560, 36559).address() + 0x3A1, "RenderPrecipitation");

		const auto faceGenUpdate = REL::RelocationID(26455, 27041).address();
		const auto faceGenCopy = faceGenUpdate + (ae ? 0x187 : 0x119);
		if (Hooks::IsCallTo(faceGenCopy, REL::RelocationID(75524, 77318).address()))
			Hooks::WriteCall<FaceGenCopyRenderTarget>(faceGenCopy, "FaceGenCopyRenderTarget");
		else
			logger::warn("[Upscaler] FaceGen copy call not where expected; guard not installed");
		Hooks::Detour<FaceGenUpdate>(faceGenUpdate, "FaceGenUpdate");

		Hooks::Detour<InitFXAA>(REL::RelocationID(98974, 105626).address(), "InitFXAA");
	}
	void RequestPassDump()
	{
		PassDump::requested = true;
	}

	void SetSkipPostPass(int a_index)
	{
		PassDump::skipPass = a_index;
	}

	int GetSkipPostPass()
	{
		return PassDump::skipPass.load();
	}

	void SetIgnoreReactive(bool a_on)
	{
		PassDump::ignoreReactive = a_on;
	}

	bool GetIgnoreReactive()
	{
		return PassDump::ignoreReactive.load();
	}

	int PostPassCount()
	{
		return PassDump::lastPostCount.load();
	}
}
