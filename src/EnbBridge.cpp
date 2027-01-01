#include "EnbBridge.h"

#include "Config.h"
#include "OptiScalerBridge.h"
#include "Upscaler.h"

#include "ENB/ENBSeriesAPI.h"

namespace EnbBridge
{
	namespace
	{
		ENB_API::ENBSDKALT1001* enb = nullptr;
		bool uiRegistered = false;
		bool enbLimiterForced = false;
		BOOL savedEnbFpsLimit = FALSE;
		BOOL savedEnbVsync = FALSE;
		bool haveSavedEnbFpsLimit = false;
		bool haveSavedEnbVsync = false;
		std::atomic<bool> limiterOverridden{ false };
		bool fgNvidiaUsable = false;

		bool SetEnbBoolParam(const char* a_section, const char* a_key, BOOL a_val)
		{
			ENB_SDK::ENBParameter p{};
			p.Type = ENB_SDK::ENBParameterType::ENBParam_BOOL;
			p.Size = sizeof(BOOL);
			std::memcpy(p.Data, &a_val, sizeof(BOOL));
			return enb->SetParameter("enblocal.ini", a_section, a_key, &p);
		}

		bool GetEnbBoolParam(const char* a_section, const char* a_key, BOOL& a_out)
		{
			ENB_SDK::ENBParameter p{};
			if (!enb->GetParameter("enblocal.ini", a_section, a_key, &p) || p.Type != ENB_SDK::ENBParameterType::ENBParam_BOOL)
				return false;
			std::memcpy(&a_out, p.Data, sizeof(BOOL));
			return true;
		}

		void RestoreEnbLimiter()
		{
			if (!enb || !enbLimiterForced)
				return;
			if (haveSavedEnbFpsLimit)
				SetEnbBoolParam("LIMITER", "EnableFPSLimit", savedEnbFpsLimit);
			if (haveSavedEnbVsync)
				SetEnbBoolParam("ENGINE", "EnableVSync", savedEnbVsync);
			enbLimiterForced = false;
			limiterOverridden = false;
		}

		void SyncEnbLimiter()
		{
			if (!enb)
				return;
			const bool want = !OptiScalerBridge::IsActive() && Config::Get().forceUnlockFramerate.load();
			if (want == enbLimiterForced)
				return;
			if (want) {
				haveSavedEnbFpsLimit = GetEnbBoolParam("LIMITER", "EnableFPSLimit", savedEnbFpsLimit);
				haveSavedEnbVsync = GetEnbBoolParam("ENGINE", "EnableVSync", savedEnbVsync);
				bool fpsOk = true;
				bool vsyncOk = true;
				if (haveSavedEnbFpsLimit && savedEnbFpsLimit) {
					fpsOk = SetEnbBoolParam("LIMITER", "EnableFPSLimit", FALSE);
					if (!fpsOk)
						logger::warn("[ENB] ENB refused runtime override of LIMITER/EnableFPSLimit (read-only in this ENB build)");
				}
				if (haveSavedEnbVsync && savedEnbVsync) {
					vsyncOk = SetEnbBoolParam("ENGINE", "EnableVSync", FALSE);
					if (!vsyncOk)
						logger::warn("[ENB] ENB refused runtime override of ENGINE/EnableVSync (read-only in this ENB build)");
				}
				enbLimiterForced = true;
				limiterOverridden = fpsOk && haveSavedEnbFpsLimit;
				if (fpsOk && vsyncOk)
					logger::info("[ENB] Force override active: disabled ENB EnableFPSLimit / EnableVSync");
			} else {
				RestoreEnbLimiter();
				logger::info("[ENB] Force override off: restored ENB EnableFPSLimit / EnableVSync");
			}
		}

		void TW_CALL SetBoolAtomic(const void* a_value, void* a_data)
		{
			auto* atom = static_cast<std::atomic<bool>*>(a_data);
			atom->store(*static_cast<const bool*>(a_value));
			Config::MarkDirty();
		}

		void TW_CALL GetBoolAtomic(void* a_value, void* a_data)
		{
			auto* atom = static_cast<std::atomic<bool>*>(a_data);
			*static_cast<bool*>(a_value) = atom->load();
		}

		void TW_CALL SetSharpness(const void* a_value, void* a_data)
		{
			auto* atom = static_cast<std::atomic<float>*>(a_data);
			atom->store(std::clamp(*static_cast<const float*>(a_value), 0.0f, 1.0f));
			Config::MarkDirty();
		}

		void TW_CALL GetSharpness(void* a_value, void* a_data)
		{
			auto* atom = static_cast<std::atomic<float>*>(a_data);
			*static_cast<float*>(a_value) = atom->load();
		}

		void TW_CALL SetLowLatency(const void* a_value, void* a_data)
		{
			auto* atom = static_cast<std::atomic<std::uint32_t>*>(a_data);
			atom->store(*static_cast<const bool*>(a_value) ? 1u : 0u);
			Config::MarkDirty();
		}

		void TW_CALL GetLowLatency(void* a_value, void* a_data)
		{
			auto* atom = static_cast<std::atomic<std::uint32_t>*>(a_data);
			*static_cast<bool*>(a_value) = atom->load() != 0;
		}

		void TW_CALL SetUIntEnum(const void* a_value, void* a_data)
		{
			auto* atom = static_cast<std::atomic<std::uint32_t>*>(a_data);
			const int v = *static_cast<const int*>(a_value);
			atom->store(v >= 0 ? static_cast<std::uint32_t>(v) : 0u);
			Config::MarkDirty();
		}

		void TW_CALL GetUIntEnum(void* a_value, void* a_data)
		{
			auto* atom = static_cast<std::atomic<std::uint32_t>*>(a_data);
			*static_cast<int*>(a_value) = static_cast<int>(atom->load());
		}

		void TW_CALL GetFrameGenEnum(void* a_value, void* a_data)
		{
			auto* atom = static_cast<std::atomic<std::uint32_t>*>(a_data);
			const std::uint32_t v = atom->load();
			const std::uint32_t maxVal = fgNvidiaUsable ? 2u : 1u;
			*static_cast<int*>(a_value) = (v > maxVal) ? 0 : static_cast<int>(v);
		}

		void TW_CALL SetFsrVersionEnum(const void* a_value, void*)
		{
			const int v = *static_cast<const int*>(a_value);
			Config::SetEnbUpscalerVersion(v == 1 ? "FSR 4" : v == 2 ? "Auto" : "FSR 3");
			Config::MarkDirty();
		}

		void TW_CALL GetFsrVersionEnum(void* a_value, void*)
		{
			const auto cur = Config::GetEnbUpscalerVersion();
			if (cur == "Auto") {
				*static_cast<int*>(a_value) = 2;
				return;
			}
			const auto digit = cur.find_first_of("0123456789");
			*static_cast<int*>(a_value) = (digit != std::string::npos && cur[digit] == '4') ? 1 : 0;
		}

		void TW_CALL OnSaveButton(void*)
		{
			Config::Save();
		}

		void RegisterEditorWidget()
		{
			if (!enb || uiRegistered)
				return;
			TwBar* bar = enb->TwGetBarByEnum(ENB_API::ENBWindowType::EditorBar1);
			if (!bar)
				return;
			auto& s = Config::Get();
			static const TwEnumVal kUpscalerEnum[] = {
				{ 0, "AMD FSR" },
				{ 1, "Intel XeSS" },
			};
			static const TwEnumVal kFsrVersionEnum[] = {
				{ 0, "FSR 3" },
				{ 1, "FSR 4" },
				{ 2, "Auto" },
			};
			static const TwEnumVal kFrameGenEnum[] = {
				{ 0, "AMD FSR FG" },
				{ 1, "Intel XeFG" },
				{ 2, "NVIDIA DLSS-G" },
			};
			bool nvidiaUsable = s.spoofNvidia.load();
			if (!nvidiaUsable) {
				auto& st = Config::GetStatus();
				std::scoped_lock lock(st.mutex);
				nvidiaUsable = (st.vendorId == 0x10DE);
			}
			fgNvidiaUsable = nvidiaUsable;
			const TwType upscalerType = enb->TwDefineEnum("SlopUpscaling_UpscalerType", kUpscalerEnum, 2);
			const TwType fsrVerType = enb->TwDefineEnum("SlopUpscaling_FsrVerType", kFsrVersionEnum, 3);
			const TwType fgType = enb->TwDefineEnum("SlopUpscaling_FgType", kFrameGenEnum, nvidiaUsable ? 3u : 2u);

			if (OptiScalerBridge::IsActive()) {
				static const char* const kOptiManaged = "Managed by OptiScaler";
				enb->TwAddVarRO(bar, "SlopUpscaling_OptiStatus", TW_TYPE_CDSTRING, &kOptiManaged,
					"label='Upscaling / FG' group='Slop Upscaling and Framegen'");
				enb->TwAddVarCB(bar, "SlopUpscaling_Overlay", TW_TYPE_BOOLCPP, SetBoolAtomic, GetBoolAtomic, &s.showOverlay,
					"label='Performance Overlay' group='Slop Upscaling and Framegen'");
				enb->TwAddVarCB(bar, "SlopUpscaling_SharpUI", TW_TYPE_BOOLCPP, SetBoolAtomic, GetBoolAtomic, &s.enbSharpUI,
					"label='Native-Resolution UI' group='Slop Upscaling and Framegen'");
				enb->TwAddButton(bar, "SlopUpscaling_Save", OnSaveButton, nullptr,
					"label='Save Settings' group='Slop Upscaling and Framegen'");
				enb->TwRefreshBar(bar);
				uiRegistered = true;
				logger::info("[ENB] Registered 'Slop Upscaling and Framegen' widget in ENB editor (OptiScaler handover mode)");
				return;
			}

			enb->TwAddVarCB(bar, "SlopUpscaling_EnableAA", TW_TYPE_BOOLCPP, SetBoolAtomic, GetBoolAtomic, &s.upscaling,
				"label='Enable Upscaling / AA' group='Slop Upscaling and Framegen'");
			enb->TwAddVarCB(bar, "SlopUpscaling_Upscaler", upscalerType, SetUIntEnum, GetUIntEnum, &s.enbUpscalerBackend,
				"label='Upscaler (Live)' group='Slop Upscaling and Framegen'");
			enb->TwAddVarCB(bar, "SlopUpscaling_FsrVer", fsrVerType, SetFsrVersionEnum, GetFsrVersionEnum, nullptr,
				"label='FSR Version (Live)' group='Slop Upscaling and Framegen'");
			enb->TwAddVarCB(bar, "SlopUpscaling_Sharpness", TW_TYPE_FLOAT, SetSharpness, GetSharpness, &s.enbSharpness,
				"label='FSR Sharpness' min=0.0 max=1.0 step=0.05 group='Slop Upscaling and Framegen'");
			enb->TwAddVarCB(bar, "SlopUpscaling_FrameGen", TW_TYPE_BOOLCPP, SetBoolAtomic, GetBoolAtomic, &s.frameGeneration,
				"label='Frame Generation' group='Slop Upscaling and Framegen'");
			enb->TwAddVarCB(bar, "SlopUpscaling_FgBackend", fgType, SetUIntEnum, GetFrameGenEnum, &s.frameGenBackend,
				"label='Frame Generator (Live)' group='Slop Upscaling and Framegen'");
			enb->TwAddVarCB(bar, "SlopUpscaling_LowLatency", TW_TYPE_BOOLCPP, SetLowLatency, GetLowLatency, &s.reflexMode,
				"label='Low Latency (Anti-Lag 2 / XeLL / Reflex)' group='Slop Upscaling and Framegen'");
			enb->TwAddVarCB(bar, "SlopUpscaling_ForceUnlock", TW_TYPE_BOOLCPP, SetBoolAtomic, GetBoolAtomic, &s.forceUnlockFramerate,
				"label='Force Override VSync & FPS Cap' group='Slop Upscaling and Framegen'");
			enb->TwAddVarCB(bar, "SlopUpscaling_Overlay", TW_TYPE_BOOLCPP, SetBoolAtomic, GetBoolAtomic, &s.showOverlay,
				"label='Performance Overlay' group='Slop Upscaling and Framegen'");
			enb->TwAddVarCB(bar, "SlopUpscaling_SharpUI", TW_TYPE_BOOLCPP, SetBoolAtomic, GetBoolAtomic, &s.enbSharpUI,
				"label='Native-Resolution UI' group='Slop Upscaling and Framegen'");
			enb->TwAddButton(bar, "SlopUpscaling_Save", OnSaveButton, nullptr,
				"label='Save Settings' group='Slop Upscaling and Framegen'");
			enb->TwRefreshBar(bar);
			uiRegistered = true;
			logger::info("[ENB] Registered 'Slop Upscaling and Framegen' widget in ENB editor");
		}

		void WINAPI Callback(ENB_SDK::ENBCallbackType a_type)
		{
			switch (a_type) {
			case ENB_SDK::ENBCallbackType::ENBCallback_BeginFrame:
				SyncEnbLimiter();
				break;
			case ENB_SDK::ENBCallbackType::ENBCallback_PreSave:
				// Restore original ENB values before ENB writes enblocal.ini so we never corrupt presets.
				RestoreEnbLimiter();
				break;
			case ENB_SDK::ENBCallbackType::ENBCallback_PostLoad:
				RegisterEditorWidget();
				RestoreEnbLimiter();
				SyncEnbLimiter();
				Upscaler::RequestHistoryReset();
				break;
			case ENB_SDK::ENBCallbackType::ENBCallback_PostReset:
				RegisterEditorWidget();  // no-op once registered (re-adding the same names would fail)
				// Restore first so we never snapshot our own forced FALSE as the original enblocal.ini value.
				RestoreEnbLimiter();
				SyncEnbLimiter();
				Upscaler::RequestHistoryReset();
				break;
			default:
				break;
			}
		}
	}

	bool Init()
	{
		enb = static_cast<ENB_API::ENBSDKALT1001*>(ENB_API::RequestENBAPI(ENB_API::SDKVersion::V1001));
		if (!enb) {
			logger::info("[ENB] ENB API not found");
			return false;
		}
		enb->SetCallbackFunction(Callback);
		logger::info("[ENB] ENB API v{} found: editor widget + history reset on ENB reloads", enb->GetSDKVersion());
		return true;
	}

	bool Active() { return enb != nullptr; }
	bool LimiterOverridden() { return limiterOverridden.load(); }
}
