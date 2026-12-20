#pragma once
// Engine addresses and struct offsets the pinned CommonLibSSE-NG does not model.
// Offsets are for SE 1.5.97 and AE 1.6.x (< 1.7.99); main.cpp refuses other runtimes.
// Sources: alandtse/CommonLibVR (RE/S/State.h, RE/I/ImageSpaceManager.h) and Community Shaders.

namespace Game
{
	inline bool IsAE() { return REL::Module::IsAE(); }

	// --- BSGraphics::State ---------------------------------------------------------------
	inline std::uint8_t* State() { return reinterpret_cast<std::uint8_t*>(RE::BSGraphics::State::GetSingleton()); }
	inline std::uint32_t ScreenWidth() { return RE::BSGraphics::State::GetSingleton()->screenWidth; }
	inline std::uint32_t ScreenHeight() { return RE::BSGraphics::State::GetSingleton()->screenHeight; }

	inline float& ProjectionPosScaleX() { return *reinterpret_cast<float*>(State() + 0x44); }
	inline float& ProjectionPosScaleY() { return *reinterpret_cast<float*>(State() + 0x48); }
	inline std::uint32_t& FrameCount() { return *reinterpret_cast<std::uint32_t*>(State() + 0x4C); }

	// RUNTIME_DATA starts at 0x58 (SE) / 0x60 (AE); dynamic-resolution block at +0xA4.
	inline std::uint8_t* DRS() { return State() + (IsAE() ? 0x60 : 0x58) + 0xA4; }
	inline float& DRSWidthRatio() { return *reinterpret_cast<float*>(DRS() + 0x00); }
	inline float& DRSHeightRatio() { return *reinterpret_cast<float*>(DRS() + 0x04); }
	inline float& DRSPrevWidthRatio() { return *reinterpret_cast<float*>(DRS() + 0x08); }
	inline float& DRSPrevHeightRatio() { return *reinterpret_cast<float*>(DRS() + 0x0C); }
	inline volatile std::int32_t& DRSLock() { return *reinterpret_cast<volatile std::int32_t*>(DRS() + 0x14); }

	// --- ImageSpaceManager: vanilla TAA switch ---------------------------------------------
	// ImageSpaceManager + 0x1F0 -> { shader, shaderUI, shaderWater, bool taaEnabled @0x18 }
	inline bool* TAAEnabledFlag()
	{
		static REL::Relocation<std::uint8_t**> ism{ RELOCATION_ID(527731, 414660) };
		auto* manager = *ism;
		if (!manager)
			return nullptr;
		auto* taa = *reinterpret_cast<std::uint8_t**>(manager + 0x1F0);
		return taa ? reinterpret_cast<bool*>(taa + 0x18) : nullptr;
	}

	// --- Camera / timing --------------------------------------------------------------------
	inline float CameraNear() { return *reinterpret_cast<float*>(REL::RelocationID(517032, 403540).address() + 0x40); }
	inline float CameraFar() { return *reinterpret_cast<float*>(REL::RelocationID(517032, 403540).address() + 0x44); }
	inline float DeltaTime() { return *reinterpret_cast<float*>(REL::RelocationID(523660, 410199).address()); }

	inline float VerticalFOVRad()
	{
		const float hFovDeg = *reinterpret_cast<float*>(REL::RelocationID(513786, 388785).address());
		const float halfWidth = std::tan(hFovDeg * 3.14159265f / 360.0f);
		const float aspect = static_cast<float>(ScreenWidth()) / static_cast<float>(std::max(1u, ScreenHeight()));
		return 2.0f * std::atan(halfWidth / aspect);
	}

	// Rebuilds the per-frame constant buffer (camera + dynamic-resolution parameters).
	inline void UpdateCameraData()
	{
		using func_t = void (*)();
		static REL::Relocation<func_t> func{ RELOCATION_ID(75472, 77258) };
		func();
	}

	// --- Camera matrices ----------------------------------------------------------------------
	// BSGraphics::State keeps a cache of per-camera view data (RUNTIME_DATA + 0x48, BSTArray of
	// CameraStateData, stride 0x290 on SE/AE). Each entry: NiCamera* @0x00, ViewData @0x10,
	// useJitter @0x284. ViewData: view @0x30, proj @0x70, viewProjUnjittered @0x130,
	// prevViewProjUnjittered @0x170, projUnjittered @0x1B0 (DirectX XMMATRIX, row-major memory).
	// Layout per alandtse/CommonLibVR RE/S/State.h.
	struct CameraViewData
	{
		const float* view = nullptr;
		const float* proj = nullptr;
		const float* viewProjUnjittered = nullptr;
		const float* prevViewProjUnjittered = nullptr;
		const float* projUnjittered = nullptr;
	};

	inline bool FindCameraViewData(const RE::NiCamera* a_camera, CameraViewData& a_out)
	{
		if (!a_camera)
			return false;
		auto* runtime = State() + (IsAE() ? 0x60 : 0x58);
		auto* array = runtime + 0x48;
		auto* data = *reinterpret_cast<std::uint8_t**>(array);
		const auto size = *reinterpret_cast<std::uint32_t*>(array + 0x10);
		if (!data || size == 0 || size > 64)
			return false;
		std::uint8_t* fallback = nullptr;
		for (std::uint32_t i = 0; i < size; ++i) {
			auto* entry = data + i * 0x290;
			if (*reinterpret_cast<const RE::NiCamera**>(entry) != a_camera)
				continue;
			if (*reinterpret_cast<bool*>(entry + 0x284)) {  // prefer the jittered entry
				fallback = entry;
				break;
			}
			if (!fallback)
				fallback = entry;
		}
		if (!fallback)
			return false;
		auto* view = fallback + 0x10;
		a_out.view = reinterpret_cast<const float*>(view + 0x30);
		a_out.proj = reinterpret_cast<const float*>(view + 0x70);
		a_out.viewProjUnjittered = reinterpret_cast<const float*>(view + 0x130);
		a_out.prevViewProjUnjittered = reinterpret_cast<const float*>(view + 0x170);
		a_out.projUnjittered = reinterpret_cast<const float*>(view + 0x1B0);
		return true;
	}

	// --- Renderer -----------------------------------------------------------------------------
	inline RE::BSGraphics::RendererData* Renderer() { return RE::BSGraphics::Renderer::GetRendererData(); }
	inline RE::BSGraphics::RenderTargetData& RT(RE::RENDER_TARGET a_target) { return Renderer()->renderTargets[a_target]; }
	// Depth-stencil targets: AE 1.6.1130+ added two render targets before them, so CommonLibSSE-NG's
	// fixed layout points two RenderTargetData entries too early (the depth SRV read as null).
	inline RE::BSGraphics::DepthStencilData& DS(RE::RENDER_TARGET_DEPTHSTENCIL a_target)
	{
		static const std::size_t shift = [] {
			const auto version = REL::Module::get().version();
			return (REL::Module::IsAE() && version >= REL::Version(1, 6, 1130, 0)) ? 2 * sizeof(RE::BSGraphics::RenderTargetData) : 0;
		}();
		auto* base = reinterpret_cast<std::uint8_t*>(&Renderer()->depthStencils[0]) + shift;
		return reinterpret_cast<RE::BSGraphics::DepthStencilData*>(base)[a_target];
	}

	inline bool IsLoading()
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME);
	}

	// Main menu and loading screens: no gameplay camera, so no usable motion vectors for temporal upscaling.
	inline bool MenuScene()
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && (ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) || ui->IsMenuOpen(RE::MainMenu::MENU_NAME));
	}

	inline bool InMenu()
	{
		auto* ui = RE::UI::GetSingleton();
		return ui && (ui->GameIsPaused() || ui->IsMenuOpen(RE::LoadingMenu::MENU_NAME) || ui->IsMenuOpen(RE::MainMenu::MENU_NAME));
	}
}
