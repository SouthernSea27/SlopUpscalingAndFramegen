// NVIDIA Streamline 2.14.16: DLSS Super Resolution / DLAA, DLSS Frame Generation (multi-frame) and Reflex + PCL.
//
// Integration style: manual hooking (sl::PreferenceFlags::eUseManualHooking). sl.interposer.dll is loaded
// explicitly (after verifying NVIDIA's signature) and every core entry point is resolved with GetProcAddress, so
// no import library is needed. The feature helpers of sl_dlss.h & co. (slDLSSSetOptions, ...) are NOT used
// because they link against the static slGetFeatureFunction; instead the feature functions are fetched once
// through the dynamically resolved slGetFeatureFunction and called through the PFun_* typedefs of the headers.
//
// Conventions (see Backends.h):
//  * Matrices. Engine and Streamline both use DirectX row-vector convention (clip = float4(pos,1) * M) stored
//    row-major, so Camera matrices are copied row by row with NO transpose. Streamline wants matrices without
//    jitter: cameraViewToClip = projectionUnjittered; clipToPrevClip = inverse(viewProjUnjittered) * prevViewProjUnjittered
//    (row-vector order: current clip -> world -> previous clip); the others are inverses of those.
//  * Jitter: Constants::jitterOffset is in render pixels, same sign as Backends.h jitterX/jitterY (the FSR/DLSS
//    convention), copied unchanged.
//  * Motion vectors: UV space of the render size (a full-screen move is 1.0), so mvecScale = {1,1}
//    (Streamline normalises to "fraction of the render target"; pixel-space buffers would use 1/renderSize).
//    Same sign as FSR (previous = current + mv). If the picture smears, try mvecScale = {-1,-1}.
//  * Depth: R32_FLOAT, standard (near = 0, far = 1), not inverted. Camera motion is included in the vectors,
//    vectors are not jittered, not dilated, not 3D.
//  * Resource states: upscaler inputs are tagged in NON_PIXEL_SHADER_RESOURCE, the output in UNORDERED_ACCESS
//    (exactly what Backends.h guarantees on entry; Streamline manages transitions internally and returns them
//    to the tagged state). Frame-generation inputs are tagged in COMMON, valid until Present.
//  * Tagging uses slSetTagForFrame (sl::PreferenceFlags::eUseFrameBasedResourceTagging), frame tokens are
//    derived from the frame ids the core passes to the marker hooks / BeforePresent.

#include "BackendStreamline.h"
#include "Config.h"
#include "OptiScalerBridge.h"

// sl_pcl.h does `using to_underlying = std::to_underlying;` when __cplusplus == 202302L, which is ill-formed
// (alias of a function template). Present the SDK headers with a C++20 value and restore afterwards.
#if __cplusplus == 202302L
#	define FSR4_SL_RESTORE_CPLUSPLUS 1
#	undef __cplusplus
#	define __cplusplus 202002L
#endif

#include <sl.h>
#include <sl_consts.h>
#include <sl_helpers.h>
#include <sl_matrix_helpers.h>
// CommonLibSSE-NG targets Windows 7 (_WIN32_WINNT=0x0601), which hides the Windows 8+ WinTrust
// signature-settings API sl_security.h uses. Raise the target for this header only; wintrust.h is
// not part of the PCH, so nothing compiled earlier sees a different value.
#pragma push_macro("NTDDI_VERSION")
#undef NTDDI_VERSION
#define NTDDI_VERSION NTDDI_WIN8
#include <sl_security.h>
#pragma pop_macro("NTDDI_VERSION")

#ifdef FSR4_SL_RESTORE_CPLUSPLUS
#	undef __cplusplus
#	define __cplusplus 202302L
#endif

#include <cfloat>

namespace Backends
{
	namespace
	{
		constexpr auto kPluginSubDir = L"Data\\SKSE\\Plugins\\FSR4Standalone\\streamline\\";

		// ----------------------------------------------------------------------------------------
		// Dynamically resolved Streamline API
		// ----------------------------------------------------------------------------------------
		struct CoreApi
		{
			PFun_slInit* Init = nullptr;
			PFun_slShutdown* Shutdown = nullptr;
			PFun_slIsFeatureSupported* IsFeatureSupported = nullptr;
			PFun_slSetTagForFrame* SetTagForFrame = nullptr;
			PFun_slSetConstants* SetConstants = nullptr;
			PFun_slEvaluateFeature* EvaluateFeature = nullptr;
			PFun_slAllocateResources* AllocateResources = nullptr;
			PFun_slFreeResources* FreeResources = nullptr;
			PFun_slGetFeatureVersion* GetFeatureVersion = nullptr;
			PFun_slUpgradeInterface* UpgradeInterface = nullptr;
			PFun_slGetNativeInterface* GetNativeInterface = nullptr;
			PFun_slGetFeatureFunction* GetFeatureFunction = nullptr;
			PFun_slGetNewFrameToken* GetNewFrameToken = nullptr;
			PFun_slSetD3DDevice* SetD3DDevice = nullptr;
		};

		struct FeatureApi
		{
			PFun_slDLSSGetOptimalSettings* dlssGetOptimalSettings = nullptr;
			PFun_slDLSSSetOptions* dlssSetOptions = nullptr;
			PFun_slDLSSGSetOptions* dlssgSetOptions = nullptr;
			PFun_slDLSSGGetState* dlssgGetState = nullptr;
			PFun_slReflexSetOptions* reflexSetOptions = nullptr;
			PFun_slReflexSleep* reflexSleep = nullptr;
			PFun_slPCLSetMarker* pclSetMarker = nullptr;
		};

		CoreApi sl_;
		FeatureApi feat;

		HMODULE interposer = nullptr;
		bool initTried = false;
		bool initOk = false;
		bool deviceSet = false;
		bool supportDlss = false, supportDlssg = false, supportReflex = false, supportPcl = false;
		std::string statusText = "not initialised";
		std::mutex statusMutex;

		const sl::ViewportHandle viewport{ 0u };

		// Frame bookkeeping shared by upscaler and frame generator.
		std::atomic<std::uint64_t> simFrame{ 0 };      // last OnSimulationStart id
		std::atomic<std::uint64_t> presentFrame{ ~0ull };  // last OnPresentStart id (~0 = none yet)
		std::atomic<bool> frameGenActive{ false };       // DLSS-G owns the swap chain and receives the markers
		std::atomic<std::uint64_t> ownFrameCounter{ 0 }; // used when only the upscaler is DLSS
		std::mutex tokenMutex;

		void SetStatus(std::string a_text)
		{
			std::scoped_lock lock(statusMutex);
			statusText = std::move(a_text);
		}

		const char* Str(sl::Result a_result) { return sl::getResultAsStr(a_result); }

		// Streamline log callback -> SKSE log. SL itself is told to log at its default level into the SKSE log
		// folder (sl.log); only warnings and errors are mirrored into our own log.
		void LogCallback(sl::LogType a_type, const char* a_msg)
		{
			if (!a_msg)
				return;
			std::string msg = a_msg;
			while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r'))
				msg.pop_back();
			if (a_type == sl::LogType::eError)
				logger::error("[SL] {}", msg);
			else if (a_type == sl::LogType::eWarn)
				logger::warn("[SL] {}", msg);
		}

		std::wstring ExeDirectory()
		{
			wchar_t buffer[MAX_PATH * 2]{};
			const DWORD n = GetModuleFileNameW(nullptr, buffer, static_cast<DWORD>(std::size(buffer)));
			std::wstring path(buffer, n);
			const auto slash = path.find_last_of(L"\\/");
			return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash + 1);
		}

		template <class F>
		bool GetCore(F*& a_out, const char* a_name)
		{
			a_out = reinterpret_cast<F*>(GetProcAddress(interposer, a_name));
			if (!a_out)
				logger::warn("[SL] sl.interposer.dll does not export {}", a_name);
			return a_out != nullptr;
		}

		template <class F>
		bool GetFeature(sl::Feature a_feature, const char* a_name, F*& a_out)
		{
			void* fn = nullptr;
			const auto r = sl_.GetFeatureFunction(a_feature, a_name, fn);
			if (r != sl::Result::eOk || !fn) {
				logger::warn("[SL] Feature function {} unavailable: {}", a_name, Str(r));
				return false;
			}
			a_out = reinterpret_cast<F*>(fn);
			return true;
		}

		sl::FrameToken* Token(std::uint64_t a_frame)
		{
			if (!initOk)
				return nullptr;
			std::scoped_lock lock(tokenMutex);  // slGetNewFrameToken is not documented as thread safe for one index
			const std::uint32_t index = static_cast<std::uint32_t>(a_frame);
			sl::FrameToken* token = nullptr;
			if (sl_.GetNewFrameToken(token, &index) != sl::Result::eOk)
				return nullptr;
			return token;
		}

		std::string FeatureVersionText(sl::Feature a_feature, const char* a_prefix)
		{
			sl::FeatureVersion version{};
			if (sl_.GetFeatureVersion && sl_.GetFeatureVersion(a_feature, version) == sl::Result::eOk) {
				if (version.versionNGX)
					return std::format("{} {}", a_prefix, version.versionNGX.toStr());
				if (version.versionSL)
					return std::format("{} (SL {})", a_prefix, version.versionSL.toStr());
			}
			return a_prefix;
		}

		// ----------------------------------------------------------------------------------------
		// Common constants
		// ----------------------------------------------------------------------------------------
		sl::float4x4 ToSl(const float* a_rowMajor)
		{
			sl::float4x4 m;
			for (std::uint32_t i = 0; i < 4; ++i)
				m.row[i] = sl::float4(a_rowMajor[i * 4 + 0], a_rowMajor[i * 4 + 1], a_rowMajor[i * 4 + 2], a_rowMajor[i * 4 + 3]);
			return m;
		}

		bool Finite(const sl::float4x4& a_m)
		{
			for (const auto& r : a_m.row)
				if (!std::isfinite(r.x) || !std::isfinite(r.y) || !std::isfinite(r.z) || !std::isfinite(r.w))
					return false;
			return true;
		}

		sl::float4x4 Identity()
		{
			sl::float4x4 m;
			m.row[0] = sl::float4(1, 0, 0, 0);
			m.row[1] = sl::float4(0, 1, 0, 0);
			m.row[2] = sl::float4(0, 0, 1, 0);
			m.row[3] = sl::float4(0, 0, 0, 1);
			return m;
		}

		sl::Constants MakeConstants(const Camera& a_camera, float a_jitterX, float a_jitterY, bool a_reset)
		{
			sl::Constants c;

			c.cameraViewToClip = ToSl(a_camera.projectionUnjittered);
			sl::matrixFullInvert(c.clipToCameraView, c.cameraViewToClip);

			// clip(current) -> world(camera-relative) -> clip(previous). Needs prevViewProj expressed in the
			// same camera-relative space as the current one (see report).
			const sl::float4x4 viewProj = ToSl(a_camera.viewProjUnjittered);
			const sl::float4x4 prevViewProj = ToSl(a_camera.prevViewProjUnjittered);
			sl::float4x4 invViewProj;
			sl::matrixFullInvert(invViewProj, viewProj);
			sl::matrixMul(c.clipToPrevClip, invViewProj, prevViewProj);
			sl::matrixFullInvert(c.prevClipToClip, c.clipToPrevClip);

			bool reset = a_reset;
			if (!Finite(c.clipToCameraView) || !Finite(c.clipToPrevClip) || !Finite(c.prevClipToClip)) {
				// First frame / degenerate matrices: no history.
				c.clipToCameraView = Identity();
				c.clipToPrevClip = Identity();
				c.prevClipToClip = Identity();
				reset = true;
			}

			c.jitterOffset = sl::float2(a_jitterX, a_jitterY);
			c.mvecScale = sl::float2(1.0f, 1.0f);  // vectors are UV-space already
			c.cameraPinholeOffset = sl::float2(0.0f, 0.0f);
			c.cameraPos = sl::float3(a_camera.position[0], a_camera.position[1], a_camera.position[2]);
			c.cameraUp = sl::float3(a_camera.up[0], a_camera.up[1], a_camera.up[2]);
			c.cameraRight = sl::float3(a_camera.right[0], a_camera.right[1], a_camera.right[2]);
			c.cameraFwd = sl::float3(a_camera.forward[0], a_camera.forward[1], a_camera.forward[2]);
			c.cameraNear = a_camera.nearPlane;
			c.cameraFar = a_camera.farPlane;
			c.cameraFOV = a_camera.fovVerticalRad;
			c.cameraAspectRatio = a_camera.aspect;
			c.depthInverted = sl::Boolean::eFalse;
			c.cameraMotionIncluded = sl::Boolean::eTrue;
			c.motionVectors3D = sl::Boolean::eFalse;
			c.reset = reset ? sl::Boolean::eTrue : sl::Boolean::eFalse;
			c.orthographicProjection = sl::Boolean::eFalse;
			c.motionVectorsDilated = sl::Boolean::eFalse;
			c.motionVectorsJittered = sl::Boolean::eFalse;
			return c;
		}

		// Streamline rejects (or warns about) a second slSetConstants for the same frame index, and the upscaler
		// and the frame generator both need constants. The first one of a frame wins.
		std::mutex constantsMutex;
		std::array<std::uint64_t, 4> constantsFrames{ ~0ull, ~0ull, ~0ull, ~0ull };
		std::uint32_t constantsNext = 0;

		bool EnsureConstants(std::uint64_t a_frame, const Camera& a_camera, float a_jx, float a_jy, bool a_reset)
		{
			{
				std::scoped_lock lock(constantsMutex);
				for (auto f : constantsFrames)
					if (f == a_frame)
						return true;
				constantsFrames[constantsNext++ % constantsFrames.size()] = a_frame;
			}
			auto* token = Token(a_frame);
			if (!token)
				return false;
			const sl::Constants c = MakeConstants(a_camera, a_jx, a_jy, a_reset);
			const auto r = sl_.SetConstants(c, *token, viewport);
			if (r != sl::Result::eOk) {
				logger::warn("[SL] slSetConstants failed: {}", Str(r));
				return false;
			}
			return true;
		}

		sl::DLSSPreset PresetFromConfig()
		{
			switch (Config::Get().dlssPreset.load()) {
			case 1: return sl::DLSSPreset::ePresetJ;
			case 2: return sl::DLSSPreset::ePresetK;
			case 3: return sl::DLSSPreset::ePresetL;
			case 4: return sl::DLSSPreset::ePresetM;
			default: return sl::DLSSPreset::eDefault;
			}
		}

		// Tag-resource wrapper: all Backends.h resources are plain 2D textures.
		sl::Resource Tex(ID3D12Resource* a_res, D3D12_RESOURCE_STATES a_state)
		{
			return sl::Resource(sl::ResourceType::eTex2d, a_res, static_cast<std::uint32_t>(a_state));
		}

		// ----------------------------------------------------------------------------------------
		// DLSS Super Resolution
		// ----------------------------------------------------------------------------------------
		class DlssUpscaler final : public IUpscaler
		{
		public:
			~DlssUpscaler() override { Destroy(); }

			bool Create(ID3D12Device* a_device, std::uint32_t a_displayWidth, std::uint32_t a_displayHeight) override
			{
				try {
					Destroy();
					if (!initOk || !deviceSet || !supportDlss || !feat.dlssSetOptions || !feat.dlssGetOptimalSettings) {
						logger::warn("[DLSS] Unavailable ({})", StreamlineStatusText());
						return false;
					}
					(void)a_device;  // Streamline already knows the device (slSetD3DDevice)
					displayW = a_displayWidth;
					displayH = a_displayHeight;
					if (!QueryModes()) {
						logger::warn("[DLSS] slDLSSGetOptimalSettings returned nothing usable for {}x{}", displayW, displayH);
						return false;
					}
					provider = FeatureVersionText(sl::kFeatureDLSS, "DLSS");
					lastKey = {};
					created = true;
					logger::info("[DLSS] {} ready for {}x{}", provider, displayW, displayH);
					return true;
				} catch (...) {
					logger::error("[DLSS] Create threw");
					return false;
				}
			}

			void Destroy() override
			{
				if (!created)
					return;
				created = false;
				if (initOk && deviceSet) {
					sl::DLSSOptions off{};
					off.mode = sl::DLSSMode::eOff;
					if (feat.dlssSetOptions)
						feat.dlssSetOptions(viewport, off);
					if (sl_.FreeResources)
						sl_.FreeResources(sl::kFeatureDLSS, viewport);  // caller guarantees the GPU is idle
				}
			}

			bool Dispatch(const UpscaleParams& p) override
			{
				if (!created || !p.list || !p.color || !p.depth || !p.motion || !p.output)
					return false;
				try {
					if (p.displayWidth != displayW || p.displayHeight != displayH) {
						displayW = p.displayWidth;
						displayH = p.displayHeight;
						QueryModes();
						lastKey = {};
					}

					const std::uint64_t frame = frameGenActive.load() ? simFrame.load() : ownFrameCounter.fetch_add(1);
					auto* token = Token(frame);
					if (!token)
						return Fail("slGetNewFrameToken failed");

					// DLAA when the game renders at display size, else the DLSS mode whose optimal render size is closest.
					const sl::DLSSMode mode = ChooseMode(p.renderWidth, p.renderHeight);
					const sl::DLSSPreset preset = PresetFromConfig();
					const Key key{ mode, preset, displayW, displayH };
					if (!(key == lastKey)) {
						sl::DLSSOptions o{};
						o.mode = mode;
						o.outputWidth = displayW;
						o.outputHeight = displayH;
						// DLSSOptions::sharpness is deprecated ("Sharpness is not supported") in SL 2.14: Config::sharpness is ignored.
						o.preExposure = 1.0f;
						o.exposureScale = 1.0f;
						o.colorBuffersHDR = sl::Boolean::eTrue;       // linear HDR in, before tone mapping
						o.useAutoExposure = sl::Boolean::eTrue;       // no exposure texture is provided
						o.alphaUpscalingEnabled = sl::Boolean::eFalse;
						// Same preset for every quality mode.
						o.dlaaPreset = o.qualityPreset = o.balancedPreset = o.performancePreset = o.ultraPerformancePreset = o.ultraQualityPreset = preset;
						const auto r = feat.dlssSetOptions(viewport, o);
						if (r != sl::Result::eOk)
							return Fail("slDLSSSetOptions", r);
						lastKey = key;
					}

					if (!EnsureConstants(frame, p.camera, p.jitterX, p.jitterY, p.reset))
						return Fail("constants");

					// p.reactive is not consumed by DLSS-SR in Streamline 2.14 (only optional bias/reactive hints exist); ignored.
					sl::Resource color = Tex(p.color, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					sl::Resource depth = Tex(p.depth, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					sl::Resource motion = Tex(p.motion, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
					sl::Resource output = Tex(p.output, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
					const sl::Extent renderExtent{ 0, 0, p.renderWidth, p.renderHeight };  // top, left, width, height
					const sl::Extent displayExtent{ 0, 0, displayW, displayH };
					const sl::ResourceTag tags[] = {
						{ &color, sl::kBufferTypeScalingInputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent },
						{ &depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent },
						{ &motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilEvaluate, &renderExtent },
						{ &output, sl::kBufferTypeScalingOutputColor, sl::ResourceLifecycle::eValidUntilEvaluate, &displayExtent },
					};
					auto r = sl_.SetTagForFrame(*token, viewport, tags, static_cast<std::uint32_t>(std::size(tags)), p.list);
					if (r != sl::Result::eOk)
						return Fail("slSetTagForFrame", r);

					const sl::BaseStructure* inputs[] = { &viewport };
					r = sl_.EvaluateFeature(sl::kFeatureDLSS, *token, inputs, 1, p.list);
					if (r != sl::Result::eOk)
						return Fail("slEvaluateFeature", r);
					failures = 0;
					// NOTE: Streamline does not restore command list state (eDisableCLStateTracking); the core must
					// re-set root signature / PSO / descriptor heaps if it records more work on p.list afterwards.
					return true;
				} catch (...) {
					return Fail("exception");
				}
			}

			std::string ProviderName() const override { return created ? provider : "DLSS (not created)"; }

		private:
			struct Key
			{
				sl::DLSSMode mode;
				sl::DLSSPreset preset;
				std::uint32_t w, h;
				bool operator==(const Key& o) const { return mode == o.mode && preset == o.preset && w == o.w && h == o.h; }
			};
			struct ModeInfo
			{
				sl::DLSSMode mode;
				sl::DLSSOptimalSettings settings;
				bool ok = false;
			};

			bool Fail(const char* a_what, sl::Result a_result = sl::Result::eOk)
			{
				if (failures++ < 3 || failures % 600 == 0)
					logger::warn("[DLSS] {} failed: {}", a_what, Str(a_result));
				return false;
			}

			bool QueryModes()
			{
				static constexpr sl::DLSSMode kModes[] = {
					sl::DLSSMode::eMaxQuality, sl::DLSSMode::eBalanced, sl::DLSSMode::eMaxPerformance,
					sl::DLSSMode::eUltraPerformance, sl::DLSSMode::eUltraQuality
				};
				modes.clear();
				for (auto m : kModes) {
					ModeInfo info{};
					info.mode = m;
					sl::DLSSOptions o{};
					o.mode = m;
					o.outputWidth = displayW;
					o.outputHeight = displayH;
					if (feat.dlssGetOptimalSettings(o, info.settings) == sl::Result::eOk && info.settings.optimalRenderWidth > 0 && info.settings.optimalRenderHeight > 0)
						info.ok = true;
					if (info.ok)
						modes.push_back(info);
				}
				return !modes.empty();
			}

			sl::DLSSMode ChooseMode(std::uint32_t a_renderW, std::uint32_t a_renderH) const
			{
				if (a_renderW >= displayW && a_renderH >= displayH)
					return sl::DLSSMode::eDLAA;
				const ModeInfo* best = nullptr;
				bool bestInRange = false;
				double bestScore = 0.0;
				for (const auto& m : modes) {
					const bool inRange = a_renderW >= m.settings.renderWidthMin && a_renderW <= m.settings.renderWidthMax &&
					                     a_renderH >= m.settings.renderHeightMin && a_renderH <= m.settings.renderHeightMax;
					const double score = std::abs(static_cast<double>(m.settings.optimalRenderWidth) - a_renderW);
					// Prefer modes whose dynamic-resolution range contains the render size, then the closest optimum.
					if (!best || (inRange && !bestInRange) || (inRange == bestInRange && score < bestScore)) {
						best = &m;
						bestInRange = inRange;
						bestScore = score;
					}
				}
				return best ? best->mode : sl::DLSSMode::eMaxQuality;
			}

			bool created = false;
			std::uint32_t displayW = 0, displayH = 0;
			std::vector<ModeInfo> modes;
			Key lastKey{};
			std::string provider = "DLSS";
			std::uint32_t failures = 0;
		};

		// ----------------------------------------------------------------------------------------
		// DLSS Frame Generation + Reflex/PCL
		// ----------------------------------------------------------------------------------------
		class DlssgFrameGen final : public IFrameGen
		{
		public:
			~DlssgFrameGen() override
			{
				if (!swapChainCreated || !initOk || !deviceSet)
					return;
				frameGenActive = false;
				if (feat.dlssgSetOptions) {
					sl::DLSSGOptions off{};
					off.mode = sl::DLSSGMode::eOff;
					feat.dlssgSetOptions(viewport, off);
				}
				if (sl_.FreeResources)
					sl_.FreeResources(sl::kFeatureDLSS_G, viewport);
			}

			IDXGISwapChain4* CreateSwapChain(IDXGIFactory4* a_factory, ID3D12CommandQueue* a_queue, HWND a_window, const DXGI_SWAP_CHAIN_DESC1& a_desc) override
			{
				try {
					if (!initOk || !deviceSet || !supportDlssg || !feat.dlssgSetOptions || !feat.dlssgGetState) {
						logger::error("[DLSS-G] Unavailable ({})", StreamlineStatusText());
						return nullptr;
					}
					if (!supportReflex || !feat.reflexSleep || !feat.reflexSetOptions || !supportPcl || !feat.pclSetMarker) {
						logger::error("[DLSS-G] Reflex/PCL plugins are required for DLSS-G but are unavailable");
						return nullptr;
					}

					// Manual hooking: the factory must be a Streamline proxy BEFORE the swap chain is created, so
					// DLSS-G can wrap it. slUpgradeInterface hands our reference over to the proxy (so we AddRef first).
					a_factory->AddRef();
					void* upgraded = a_factory;
					const auto r = sl_.UpgradeInterface(&upgraded);
					winrt::com_ptr<IDXGIFactory4> factory;
					factory.attach(static_cast<IDXGIFactory4*>(upgraded));  // owns the extra reference either way
					if (r != sl::Result::eOk && r != sl::Result::eErrorInvalidIntegration)  // InvalidIntegration = already a proxy
						logger::warn("[DLSS-G] slUpgradeInterface(factory): {}", Str(r));

					auto factory2 = factory.try_as<IDXGIFactory2>();
					if (!factory2) {
						logger::error("[DLSS-G] Factory has no IDXGIFactory2");
						return nullptr;
					}
					desc = a_desc;
					winrt::com_ptr<IDXGISwapChain1> sc1;
					// a_queue must have been created from the Streamline-upgraded device (see StreamlineUpgrade).
					HRESULT hr = factory2->CreateSwapChainForHwnd(a_queue, a_window, &desc, nullptr, nullptr, sc1.put());
					if (FAILED(hr) || !sc1) {
						logger::error("[DLSS-G] CreateSwapChainForHwnd failed (0x{:08X})", static_cast<std::uint32_t>(hr));
						return nullptr;
					}
					IDXGISwapChain4* sc4 = nullptr;
					hr = sc1->QueryInterface(IID_PPV_ARGS(&sc4));
					if (FAILED(hr) || !sc4) {
						logger::error("[DLSS-G] Swap chain does not support IDXGISwapChain4 (0x{:08X})", static_cast<std::uint32_t>(hr));
						return nullptr;
					}

					provider = FeatureVersionText(sl::kFeatureDLSS_G, "DLSS-G");
					swapChainCreated = true;
					frameGenActive = true;
					RefreshMaxFrames();
					ApplyReflex(false, true);
					logger::info("[DLSS-G] {} swap chain created, up to {} generated frame(s) per real frame", provider, maxGenerated);
					return sc4;
				} catch (...) {
					logger::error("[DLSS-G] CreateSwapChain threw");
					return nullptr;
				}
			}

			void OnResize(const DXGI_SWAP_CHAIN_DESC1& a_desc) override { desc = a_desc; }

			void BeforePresent(const FrameGenParams& p) override
			{
				if (!swapChainCreated || !p.list)
					return;
				try {
					// DLSS-G looks the constants up by the frame index of the Present markers. The core may have moved
					// frameID on after OnPresentStart (history reset skips ids), so provide both indices.
					std::uint64_t frames[2] = { p.frameID, p.frameID };
					const auto ps = presentFrame.load();
					if (ps != ~0ull)
						frames[1] = ps;
					const std::uint32_t count = frames[0] == frames[1] ? 1u : 2u;

					for (std::uint32_t i = 0; i < count; ++i)
						EnsureConstants(frames[i], p.camera, p.jitterX, p.jitterY, p.reset);

					const auto& cfg = Config::Get();
					const bool generate = p.generate && p.depth && p.motion && p.hudLess;

					sl::DLSSGOptions o{};
					o.mode = generate ? sl::DLSSGMode::eOn : sl::DLSSGMode::eOff;
					o.numFramesToGenerate = std::clamp<std::uint32_t>(cfg.dlssgGenerated.load(), 1u, std::max(1u, maxGenerated));
					if (o.numFramesToGenerate != lastRequestedGen) {
						lastRequestedGen = o.numFramesToGenerate;
						lastFramesPresented = 0;
					}
					o.flags = sl::DLSSGFlags::eRetainResourcesWhenOff;  // no stutter when toggling in menus
					const bool dynamicRes = p.renderWidth < p.displayWidth || p.renderHeight < p.displayHeight;
					if (dynamicRes) {
						// Depth / motion are display-size textures holding render-size data in the top-left corner.
						o.flags |= sl::DLSSGFlags::eDynamicResolutionEnabled;
						o.dynamicResWidth = p.renderWidth;
						o.dynamicResHeight = p.renderHeight;
					}
					o.numBackBuffers = desc.BufferCount;
					o.colorWidth = p.displayWidth;
					o.colorHeight = p.displayHeight;
					o.colorBufferFormat = static_cast<std::uint32_t>(desc.Format);
					o.mvecBufferFormat = static_cast<std::uint32_t>(DXGI_FORMAT_R16G16_FLOAT);
					o.depthBufferFormat = static_cast<std::uint32_t>(DXGI_FORMAT_R32_FLOAT);
					if (p.depth) {
						const auto d = p.depth->GetDesc();
						o.mvecDepthWidth = static_cast<std::uint32_t>(d.Width);
						o.mvecDepthHeight = d.Height;
					}
					if (p.hudLess)
						o.hudLessBufferFormat = static_cast<std::uint32_t>(p.hudLess->GetDesc().Format);
					// No separate UI colour/alpha buffer exists in this pipeline (FrameGenParams has none), so no UI tag and
					// no user interface recomposition. The back buffer needs no tag (SL intercepts it from the swap chain).

					ApplyReflex(generate, false);

					auto r = feat.dlssgSetOptions(viewport, o);
					if (r != sl::Result::eOk)
						Warn("slDLSSGSetOptions", r);

					if (generate) {
						sl::Resource depth = Tex(p.depth, D3D12_RESOURCE_STATE_COMMON);
						sl::Resource motion = Tex(p.motion, D3D12_RESOURCE_STATE_COMMON);
						sl::Resource hudLess = Tex(p.hudLess, D3D12_RESOURCE_STATE_COMMON);
						const sl::Extent renderExtent{ 0, 0, p.renderWidth, p.renderHeight };
						const sl::Extent displayExtent{ 0, 0, p.displayWidth, p.displayHeight };
						const sl::ResourceTag tags[] = {
							{ &depth, sl::kBufferTypeDepth, sl::ResourceLifecycle::eValidUntilPresent, &renderExtent },
							{ &motion, sl::kBufferTypeMotionVectors, sl::ResourceLifecycle::eValidUntilPresent, &renderExtent },
							{ &hudLess, sl::kBufferTypeHUDLessColor, sl::ResourceLifecycle::eValidUntilPresent, &displayExtent },
						};
						for (std::uint32_t i = 0; i < count; ++i) {
							auto* token = Token(frames[i]);
							if (!token)
								continue;
							r = sl_.SetTagForFrame(*token, viewport, tags, static_cast<std::uint32_t>(std::size(tags)), p.list);
							if (r != sl::Result::eOk)
								Warn("slSetTagForFrame", r);
						}
					}

					if (generate)
						RefreshMaxFrames(true);
					else {
						lastPresentGenerated = false;
						lastFramesPresented = 0;
					}
				} catch (...) {
					Warn("BeforePresent exception", sl::Result::eOk);
				}
			}

			// Reflex: sleep once per frame, then the PCL markers. Markers are sent regardless of the Reflex mode.
			void OnSimulationStart(std::uint64_t a_frame) override
			{
				if (!swapChainCreated)
					return;
				simFrame = a_frame;
				ApplyReflex(lastGenerate, false);
				if (auto* t = Token(a_frame)) {
					if (supportReflex && feat.reflexSleep)
						feat.reflexSleep(*t);
					Marker(sl::PCLMarker::eSimulationStart, t);
				}
			}
			void OnRenderSubmitStart(std::uint64_t a_frame) override
			{
				if (!swapChainCreated)
					return;
				if (auto* t = Token(a_frame)) {
					Marker(sl::PCLMarker::eSimulationEnd, t);  // simulation is finished when rendering starts
					Marker(sl::PCLMarker::eRenderSubmitStart, t);
				}
			}
			void OnPresentStart(std::uint64_t a_frame) override
			{
				if (!swapChainCreated)
					return;
				presentFrame = a_frame;
				if (auto* t = Token(a_frame)) {
					Marker(sl::PCLMarker::eRenderSubmitEnd, t);
					Marker(sl::PCLMarker::ePresentStart, t);
				}
			}
			void OnPresentEnd(std::uint64_t a_frame) override
			{
				if (!swapChainCreated)
					return;
				if (auto* t = Token(a_frame))
					Marker(sl::PCLMarker::ePresentEnd, t);
			}

			std::string ProviderName() const override { return swapChainCreated ? provider : "DLSS-G (not created)"; }
			std::uint32_t MaxGeneratedFrames() const override { return std::max(1u, maxGenerated); }
			bool LastPresentGenerated() const override { return lastPresentGenerated; }
			std::uint32_t LastFramesPresented() const override { return lastFramesPresented; }

		private:
			void Marker(sl::PCLMarker a_marker, sl::FrameToken* a_token)
			{
				if (supportPcl && feat.pclSetMarker)
					feat.pclSetMarker(a_marker, *a_token);
			}

			void Warn(const char* a_what, sl::Result a_result)
			{
				if (warnings++ < 5 || warnings % 600 == 0)
					logger::warn("[DLSS-G] {}: {}", a_what, Str(a_result));
			}

			// slReflexSetOptions only when the effective mode changes. DLSS-G needs Reflex active
			// (eFailReflexNotDetectedAtRuntime otherwise), so "off" is raised to low latency while generating.
			void ApplyReflex(bool a_generating, bool a_force)
			{
				if (!supportReflex || !feat.reflexSetOptions)
					return;
				lastGenerate = a_generating;
				std::uint32_t mode = std::min(Config::Get().reflexMode.load(), 2u);
				if (mode == 0 && a_generating)
					mode = 1;
				if (!a_force && mode == appliedReflex)
					return;
				sl::ReflexOptions ro{};
				ro.mode = mode == 0 ? sl::ReflexMode::eOff : (mode == 1 ? sl::ReflexMode::eLowLatency : sl::ReflexMode::eLowLatencyWithBoost);
				const auto r = feat.reflexSetOptions(ro);
				if (r != sl::Result::eOk)
					Warn("slReflexSetOptions", r);
				appliedReflex = mode;
			}

			void RefreshMaxFrames(bool a_log = false)
			{
				sl::DLSSGState state{};
				const auto r = feat.dlssgGetState(viewport, state, nullptr);
				if (r != sl::Result::eOk)
					return;
				if (state.numFramesToGenerateMax > 0)
					maxGenerated = state.numFramesToGenerateMax;
				lastPresentGenerated = (state.status == sl::DLSSGStatus::eOk && state.numFramesActuallyPresented > 1);
				if (state.status == sl::DLSSGStatus::eOk && state.numFramesActuallyPresented > 1)
					lastFramesPresented = state.numFramesActuallyPresented;
				if (a_log && state.status != lastStatus) {
					lastStatus = state.status;
					if (state.status != sl::DLSSGStatus::eOk)
						logger::warn("[DLSS-G] Status flags 0x{:X} (1 resolution too low, 2 Reflex not detected, 4 HDR format, 8 constants invalid, 16 GetCurrentBackBufferIndex not called)", static_cast<std::uint32_t>(state.status));
				}
			}

			DXGI_SWAP_CHAIN_DESC1 desc{};
			bool swapChainCreated = false;
			std::uint32_t maxGenerated = 1;
			std::uint32_t appliedReflex = ~0u;
			bool lastGenerate = false;
			bool lastPresentGenerated = false;
			std::uint32_t lastFramesPresented = 0;
			std::uint32_t lastRequestedGen = 0;
			sl::DLSSGStatus lastStatus = sl::DLSSGStatus::eOk;
			std::uint32_t warnings = 0;
			std::string provider = "DLSS-G";
		};
	}

	// ============================================================================================
	// Public API
	// ============================================================================================
	bool InitStreamline()
	{
		if (initTried)
			return initOk;
		initTried = true;
		try {
			const std::wstring dir = ExeDirectory() + kPluginSubDir;  // Streamline needs absolute paths
			const std::wstring path = dir + L"sl.interposer.dll";
			if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) {
				SetStatus("sl.interposer.dll not found");
				logger::warn("[SL] {} not found; DLSS / DLSS-G / Reflex disabled", stl::utf16_to_utf8(path).value_or("sl.interposer.dll"));
				return false;
			}
			// Only official NVIDIA binaries are loaded (Windows signature + NVIDIA's secondary signature).
			if (!sl::security::verifyEmbeddedSignature(path.c_str())) {
				SetStatus("sl.interposer.dll signature check failed");
				logger::error("[SL] sl.interposer.dll is not signed by NVIDIA; Streamline disabled");
				return false;
			}
			interposer = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			if (!interposer) {
				SetStatus(std::format("sl.interposer.dll failed to load (error {})", GetLastError()));
				logger::error("[SL] LoadLibrary(sl.interposer.dll) failed, error {}", GetLastError());
				return false;
			}

			bool ok = true;
			ok &= GetCore(sl_.Init, "slInit");
			ok &= GetCore(sl_.Shutdown, "slShutdown");
			ok &= GetCore(sl_.IsFeatureSupported, "slIsFeatureSupported");
			ok &= GetCore(sl_.SetTagForFrame, "slSetTagForFrame");
			ok &= GetCore(sl_.SetConstants, "slSetConstants");
			ok &= GetCore(sl_.EvaluateFeature, "slEvaluateFeature");
			ok &= GetCore(sl_.AllocateResources, "slAllocateResources");
			ok &= GetCore(sl_.FreeResources, "slFreeResources");
			ok &= GetCore(sl_.GetFeatureVersion, "slGetFeatureVersion");
			ok &= GetCore(sl_.UpgradeInterface, "slUpgradeInterface");
			ok &= GetCore(sl_.GetNativeInterface, "slGetNativeInterface");
			ok &= GetCore(sl_.GetFeatureFunction, "slGetFeatureFunction");
			ok &= GetCore(sl_.GetNewFrameToken, "slGetNewFrameToken");
			ok &= GetCore(sl_.SetD3DDevice, "slSetD3DDevice");
			if (!ok) {
				SetStatus("sl.interposer.dll is missing exports (wrong Streamline version?)");
				return false;
			}

			static const wchar_t* pluginPaths[1];
			pluginPaths[0] = nullptr;
			static std::wstring pluginDir;
			static std::wstring logDir;
			pluginDir = dir;
			pluginPaths[0] = pluginDir.c_str();
			logDir = SKSE::log::log_directory().value_or(std::filesystem::path()).wstring();

			static const sl::Feature featuresAll[] = { sl::kFeatureDLSS, sl::kFeatureDLSS_G, sl::kFeatureReflex, sl::kFeaturePCL };
			static const sl::Feature featuresNoFg[] = { sl::kFeatureDLSS, sl::kFeatureReflex, sl::kFeaturePCL };
			const bool skipDlssg = OptiScalerBridge::IsActive();

			sl::Preferences pref{};
			pref.showConsole = false;
			pref.logLevel = sl::LogLevel::eDefault;  // sl.log in the SKSE log folder; we mirror only warnings/errors
			pref.pathsToPlugins = pluginPaths;
			pref.numPathsToPlugins = 1;
			pref.pathToLogsAndData = logDir.empty() ? nullptr : logDir.c_str();
			pref.logMessageCallback = &LogCallback;
			pref.flags = sl::PreferenceFlags::eDisableCLStateTracking | sl::PreferenceFlags::eDisableDebugText |
			             sl::PreferenceFlags::eUseManualHooking | sl::PreferenceFlags::eUseFrameBasedResourceTagging;
			// No OTA downloads, only the shipped plugins.
			pref.featuresToLoad = skipDlssg ? featuresNoFg : featuresAll;
			pref.numFeaturesToLoad = static_cast<std::uint32_t>(skipDlssg ? std::size(featuresNoFg) : std::size(featuresAll));
			pref.applicationId = 0;
			pref.engine = sl::EngineType::eCustom;
			pref.engineVersion = "1.0.0";
			pref.projectId = "c7d1b9a4-6f0e-4a52-9d3c-2e8b5f61a7c3";
			pref.renderAPI = sl::RenderAPI::eD3D12;

			const auto r = sl_.Init(pref, sl::kSDKVersion);
			if (r != sl::Result::eOk) {
				SetStatus(std::format("slInit: {}", Str(r)));
				logger::warn("[SL] slInit failed: {}; DLSS / DLSS-G / Reflex disabled", Str(r));
				return false;
			}
			initOk = true;
			SetStatus("initialised, waiting for device");
			logger::info("[SL] Streamline {}.{}.{} initialised (manual hooking)", SL_VERSION_MAJOR, SL_VERSION_MINOR, SL_VERSION_PATCH);
			return true;
		} catch (...) {
			SetStatus("exception during slInit");
			logger::error("[SL] Exception during InitStreamline");
			initOk = false;
			return false;
		}
	}

	bool StreamlineReady() { return initOk; }

	void StreamlineUpgrade(void** a_interface)
	{
		if (!initOk || !a_interface || !*a_interface)
			return;
		try {
			// In place: *a_interface becomes the proxy and the proxy takes over the caller's reference to the
			// original object (do not Release the old pointer separately).
			const auto r = sl_.UpgradeInterface(a_interface);
			if (r != sl::Result::eOk && r != sl::Result::eErrorInvalidIntegration)
				logger::warn("[SL] slUpgradeInterface failed: {}", Str(r));
		} catch (...) {
			logger::error("[SL] Exception in slUpgradeInterface");
		}
	}

	winrt::com_ptr<IUnknown> StreamlineNative(IUnknown* a_object)
	{
		winrt::com_ptr<IUnknown> result;
		if (!a_object)
			return result;
		if (initOk) {
			void* native = nullptr;
			try {
				if (sl_.GetNativeInterface(a_object, &native) == sl::Result::eOk && native) {
					result.attach(static_cast<IUnknown*>(native));  // already AddRef'd by Streamline
					return result;
				}
			} catch (...) {
				logger::error("[SL] Exception in slGetNativeInterface");
			}
		}
		result.copy_from(a_object);
		return result;
	}

	void StreamlineSetDevice(ID3D12Device* a_device)
	{
		if (!initOk || !a_device)
			return;
		try {
			// slSetD3DDevice wants the native device even if the caller holds the proxy.
			void* native = nullptr;
			void* use = a_device;
			if (sl_.GetNativeInterface(a_device, &native) == sl::Result::eOk && native)
				use = native;
			const auto r = sl_.SetD3DDevice(use);
			if (native)
				static_cast<IUnknown*>(native)->Release();  // slGetNativeInterface AddRef'd it
			if (r != sl::Result::eOk) {
				SetStatus(std::format("slSetD3DDevice: {}", Str(r)));
				logger::warn("[SL] slSetD3DDevice failed: {}", Str(r));
				return;
			}
			deviceSet = true;

			LUID luid = a_device->GetAdapterLuid();
			sl::AdapterInfo adapter{};
			adapter.deviceLUID = reinterpret_cast<std::uint8_t*>(&luid);
			adapter.deviceLUIDSizeInBytes = sizeof(LUID);

			std::string notes;
			auto check = [&](sl::Feature a_feature, const char* a_name, bool& a_out) {
				const auto s = sl_.IsFeatureSupported(a_feature, adapter);
				a_out = s == sl::Result::eOk;
				if (!a_out) {
					logger::warn("[SL] {} not supported on this GPU/system: {}", a_name, Str(s));
					notes += std::format("{}: {}; ", a_name, Str(s));
				} else {
					logger::info("[SL] {} supported", a_name);
				}
			};
			check(sl::kFeatureDLSS, "DLSS", supportDlss);
			if (!OptiScalerBridge::IsActive())
				check(sl::kFeatureDLSS_G, "DLSS-G", supportDlssg);
			else
				supportDlssg = false;
			check(sl::kFeatureReflex, "Reflex", supportReflex);
			check(sl::kFeaturePCL, "PCL", supportPcl);

			if (supportDlss) {
				supportDlss = GetFeature(sl::kFeatureDLSS, "slDLSSGetOptimalSettings", feat.dlssGetOptimalSettings) &&
				              GetFeature(sl::kFeatureDLSS, "slDLSSSetOptions", feat.dlssSetOptions);
			}
			if (supportDlssg) {
				supportDlssg = GetFeature(sl::kFeatureDLSS_G, "slDLSSGSetOptions", feat.dlssgSetOptions) &&
				               GetFeature(sl::kFeatureDLSS_G, "slDLSSGGetState", feat.dlssgGetState);
			}
			if (supportReflex) {
				supportReflex = GetFeature(sl::kFeatureReflex, "slReflexSetOptions", feat.reflexSetOptions) &&
				                GetFeature(sl::kFeatureReflex, "slReflexSleep", feat.reflexSleep);
			}
			if (supportPcl)
				supportPcl = GetFeature(sl::kFeaturePCL, "slPCLSetMarker", feat.pclSetMarker);

			SetStatus(notes.empty() ? "ok" : notes);
		} catch (...) {
			logger::error("[SL] Exception in StreamlineSetDevice");
		}
	}

	void ShutdownStreamline()
	{
		if (!initOk)
			return;
		try {
			frameGenActive = false;
			sl_.Shutdown();
		} catch (...) {
		}
		initOk = false;
		deviceSet = false;
		supportDlss = supportDlssg = supportReflex = supportPcl = false;
		feat = {};
		SetStatus("shut down");
	}

	std::string StreamlineStatusText()
	{
		std::scoped_lock lock(statusMutex);
		return statusText;
	}

	std::unique_ptr<IUpscaler> CreateDlssUpscaler()
	{
		if (!initOk || (deviceSet && !supportDlss))
			return nullptr;
		return std::make_unique<DlssUpscaler>();
	}

	std::unique_ptr<IFrameGen> CreateDlssgFrameGen()
	{
		if (!initOk || (deviceSet && !supportDlssg))
			return nullptr;
		return std::make_unique<DlssgFrameGen>();
	}
}
