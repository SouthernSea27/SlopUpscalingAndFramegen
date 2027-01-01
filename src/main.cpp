// FSR4Standalone - AMD FSR 4 upscaling and FSR frame generation for Skyrim SE/AE.
// Works without ENB or Community Shaders.
// Licensed GPL-3.0-or-later. Render-path techniques follow Community Shaders (GPL-3.0).

#include "Config.h"
#include "Diagnostics.h"
#include "EnbBridge.h"
#include "Ffx.h"
#include "Interop.h"
#include "OptiScalerBridge.h"
#include "Spoof.h"
#include "SwapChain.h"
#include "Upscaler.h"

#include <detours/detours.h>

namespace
{
	using CreateDeviceAndSwapChain_t = decltype(&D3D11CreateDeviceAndSwapChain);
	using CreateDevice_t = decltype(&D3D11CreateDevice);
	CreateDeviceAndSwapChain_t originalCreateDeviceAndSwapChain = nullptr;  // Detours trampoline into System32 d3d11.dll
	CreateDevice_t systemCreateDevice = nullptr;                           // System32 d3d11.dll, never a wrapper
	std::atomic<bool> handledGameDevice{ false };                          // only the game's first swap chain is replaced
	std::string callerModule;                                              // who called us (game, ENB, ReShade...)

	std::string ModuleOf(void* a_address)
	{
		HMODULE module = nullptr;
		wchar_t path[MAX_PATH]{};
		if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, static_cast<LPCWSTR>(a_address), &module) ||
			!GetModuleFileNameW(module, path, MAX_PATH))
			return "?";
		return stl::utf16_to_utf8(path).value_or("?");
	}

	// Hook the function inside Windows' own d3d11.dll rather than the game's import. A d3d11.dll
	// wrapper (ENB, ReShade) sits between the game and Windows, so it now calls *us*: it renders its
	// effects into our swap chain, and frame generation runs on top of the finished ENB image.
	bool HookSystemD3D11();
	void InstallSamplerBias(ID3D11Device* a_device, float a_bias);

	// Informational: ENB/ReShade wrap d3d11.dll; they now sit above this plugin's swap chain.
	void LogD3D11Wrapper()
	{
		HMODULE module = GetModuleHandleW(L"d3d11.dll");
		wchar_t path[MAX_PATH]{}, system[MAX_PATH]{};
		if (module && GetModuleFileNameW(module, path, MAX_PATH) && GetSystemDirectoryW(system, MAX_PATH) &&
			_wcsnicmp(path, system, wcslen(system)) != 0) {
			logger::info("[Device] d3d11.dll wrapper in use: {}", stl::utf16_to_utf8(path).value_or("?"));
			// ENB keeps enbseries.ini / enblocal.ini next to its d3d11.dll.
			const auto dir = std::filesystem::path(path).parent_path();
			if (std::filesystem::exists(dir / "enbseries.ini") || std::filesystem::exists(dir / "enblocal.ini")) {
				auto& status = Config::GetStatus();
				std::scoped_lock lock(status.mutex);
				status.enbDetected = true;
				logger::info("[Device] ENB detected: upscaling render scale held at 100% unless LowerResolutionWithENB=true");
			}
		}
	}

	HRESULT WINAPI CreateDeviceAndSwapChainHook(IDXGIAdapter* a_adapter, D3D_DRIVER_TYPE a_driverType, HMODULE a_software, UINT a_flags,
		const D3D_FEATURE_LEVEL* a_levels, UINT a_levelCount, UINT a_sdkVersion, DXGI_SWAP_CHAIN_DESC* a_desc,
		IDXGISwapChain** a_swapChain, ID3D11Device** a_device, D3D_FEATURE_LEVEL* a_level, ID3D11DeviceContext** a_context)
	{
		auto& settings = Config::Get();
		// Only the game's own (first) device + swap chain; anything created later by other mods passes through.
		if (!a_desc || !a_swapChain || !a_device || !a_context || handledGameDevice.exchange(true)) {
			return originalCreateDeviceAndSwapChain(a_adapter, a_driverType, a_software, a_flags, a_levels, a_levelCount,
				a_sdkVersion, a_desc, a_swapChain, a_device, a_level, a_context);
		}
		callerModule = ModuleOf(_ReturnAddress());
		logger::info("[Device] D3D11CreateDeviceAndSwapChain from {}: {}x{}, windowed {}, buffers {}, swap effect {}, flags {:#x}",
			callerModule, a_desc->BufferDesc.Width, a_desc->BufferDesc.Height, a_desc->Windowed, a_desc->BufferCount, static_cast<int>(a_desc->SwapEffect), a_desc->Flags);

		// The proxy is created whenever frame generation is possible at all, so the frame generation
		// toggle, 'Allow in menus' and 'Allow below 120 Hz' all apply live.
		const bool optiWillActivate = OptiScalerBridge::WillActivate();
		bool proxy = optiWillActivate || Ffx::HasFrameGeneration();
		std::string reason;
		if (!optiWillActivate && !Ffx::HasFrameGeneration())
			reason = "AMD frame generation runtime not found";
		if (proxy && !settings.replaceSwapChain.load()) {
			if (optiWillActivate) {
				logger::info("[OptiScaler] Forcing D3D12 swap chain proxy on despite ReplaceSwapChain=false");
			} else {
				proxy = false;
				reason = "'Replace swap chain' is off (ENB/ReShade keep the swap chain; upscaling still works)";
			}
		}
		if (proxy && !a_desc->Windowed) {
			proxy = false;
			reason = "exclusive fullscreen (set the game to borderless/windowed and restart)";
		}
		LogD3D11Wrapper();
		if (proxy) {
			if (const auto other = Diagnostics::FrameGenConflict(); !other.empty()) {
				proxy = false;
				reason = "another frame generator is installed: " + other;
			}
		}
		if (!proxy && !reason.empty())
			logger::warn("[Device] Frame generation unavailable: {}", reason);

		if (!proxy) {
			if (optiWillActivate)
				OptiScalerBridge::SetProxySkipped(reason);
			SwapChain::ClearPresentScale();
			const HRESULT hr = originalCreateDeviceAndSwapChain(a_adapter, a_driverType, a_software, a_flags, a_levels, a_levelCount,
				a_sdkVersion, a_desc, a_swapChain, a_device, a_level, a_context);
			if (SUCCEEDED(hr) && a_device && *a_device && a_context && *a_context) {
				Interop::Init(*a_device, *a_context, a_adapter);
				if (settings.upscaling.load() && settings.enbTextureSharpening.load())
					InstallSamplerBias(*a_device, -0.5f);
			}
			if (SUCCEEDED(hr) && a_swapChain && *a_swapChain)
				SwapChain::HookNativePresent(*a_swapChain, reason.empty() ? std::string("not created") : reason);
			if (!reason.empty()) {
				auto& status = Config::GetStatus();
				std::scoped_lock lock(status.mutex);
				status.lastError = "Frame generation unavailable: " + reason;
			}
			return hr;
		}

		// Frame-generation path: the device without a DXGI swap chain, then our D3D12 one.
		const HRESULT hr = systemCreateDevice(a_adapter, a_driverType, a_software, a_flags, a_levels, a_levelCount, a_sdkVersion, a_device, a_level, a_context);
		if (FAILED(hr))
			return hr;

		winrt::com_ptr<IDXGIAdapter> adapter;
		if (a_adapter) {
			adapter.copy_from(a_adapter);
		} else {
			winrt::com_ptr<IDXGIDevice> dxgiDevice;
			if (SUCCEEDED((*a_device)->QueryInterface(IID_PPV_ARGS(dxgiDevice.put()))))
				dxgiDevice->GetAdapter(adapter.put());
		}

		if (adapter && Interop::Init(*a_device, *a_context, adapter.get())) {
			const bool optiInCharge = OptiScalerBridge::IsActive();
			logger::info("[Startup] In charge: {}", optiInCharge ? "OptiScaler" : "Slop Upscaling");
			bool enbDetected = false;
			{
				auto& st = Config::GetStatus();
				std::scoped_lock lock(st.mutex);
				enbDetected = st.enbDetected;
			}
			if (!SwapChain::PresentScaling() && !enbDetected) {
				std::uint32_t dispW = a_desc->BufferDesc.Width;
				std::uint32_t dispH = a_desc->BufferDesc.Height;
				if (optiInCharge) {
					const auto basePreset = settings.quality.load();
					const auto res = OptiScalerBridge::ResolveStartupRenderSize(basePreset);
					const float scale = (res.upscaleRatio > 1.0f) ? (1.0f / res.upscaleRatio) : 1.0f;
					const std::uint32_t rw = std::max(1u, static_cast<std::uint32_t>(static_cast<float>(dispW) * scale));
					const std::uint32_t rh = std::max(1u, static_cast<std::uint32_t>(static_cast<float>(dispH) * scale));
					logger::info("[Startup] Render size: {}x{} ({:.0f}% of {}x{}) [source: {}]",
						rw, rh, scale * 100.0f, dispW, dispH, res.source);
					auto& st = Config::GetStatus();
					std::scoped_lock lock(st.mutex);
					st.startupRenderSizeSource = res.source;
				} else {
					const float scale = settings.upscaling.load() ? Config::QualityRatio(settings.quality.load()) : 1.0f;
					const std::uint32_t rw = std::max(1u, static_cast<std::uint32_t>(static_cast<float>(dispW) * scale));
					const std::uint32_t rh = std::max(1u, static_cast<std::uint32_t>(static_cast<float>(dispH) * scale));
					logger::info("[Startup] Render size: {}x{} ({:.0f}% of {}x{}) [source: Base preset]",
						rw, rh, scale * 100.0f, dispW, dispH);
				}
			}
			if (auto* swapChain = SwapChain::Create(adapter.get(), *a_desc)) {
				if (SwapChain::PresentScaling() && settings.enbTextureSharpening.load()) {
					// log2(render / display): textures sampled for the display resolution. FSR's extra -1 is left out:
					// here ENB's effects run on the small image before FSR, and the extra bias made textures and
					// foliage crawl at 50% / 33% (-2.0 / -2.6).
					const float bias = std::log2(1.0f / SwapChain::PresentScaleFactor());
					InstallSamplerBias(*a_device, bias);
				} else if (!SwapChain::PresentScaling() && settings.upscaling.load() && settings.enbTextureSharpening.load()) {
					// Mild negative MIP LOD bias for Native AA / temporal upscaling so textures stay crisp.
					InstallSamplerBias(*a_device, -0.5f);
				}
				*a_swapChain = swapChain;
				logger::info("[Trace] Device + proxy swap chain returned to the game");
				return S_OK;
			}
		}

		// Fall back to a normal DXGI swap chain on the device we already made.
		if (OptiScalerBridge::IsActive())
			OptiScalerBridge::NotifySwapChainFailed();
		SwapChain::ClearPresentScale();
		if (settings.upscaling.load() && settings.enbTextureSharpening.load())
			InstallSamplerBias(*a_device, -0.5f);
		logger::error("[Device] Swap chain proxy failed; continuing without frame generation");
		{
			auto& status = Config::GetStatus();
			std::scoped_lock lock(status.mutex);
			status.lastError = "Frame generation swap chain could not be created (see log)";
		}
		winrt::com_ptr<IDXGIFactory> factory;
		if (!adapter || FAILED(adapter->GetParent(IID_PPV_ARGS(factory.put()))))
			return E_FAIL;
		const HRESULT scHr = factory->CreateSwapChain(*a_device, a_desc, a_swapChain);
		if (SUCCEEDED(scHr))
			SwapChain::HookNativePresent(*a_swapChain, "swap chain could not be created (see log)");
		return scHr;
	}

	// --- Render smaller (ENB) --------------------------------------------------------------------------
	// Hooked on the game's own import, i.e. ABOVE ENB's d3d11.dll: the game, ENB and everything below
	// see a smaller swap chain and render at that size; the system-level hook then builds the real
	// swap chain at the display size and FSR upscales every finished frame at present.
	CreateDeviceAndSwapChain_t gameImportTarget = nullptr;

	// Renderer::Begin asks Windows for the game window's client size every frame and sets the engine's viewport
	// from it. The window stays at display size, so while rendering smaller that call must report the render
	// size, or the scene is drawn for 1920x1080 into a 960x540 frame (top-left part zoomed to the screen).
	// Only this one call site is changed; window and focus handling still see the real size.
	// (Same call site as Theo's Render Pipeline: Renderer::Begin + 0x192 SE / + 0x18B AE.)
	std::uint32_t clientRectWidth = 0, clientRectHeight = 0;
	BOOL(WINAPI* originalRendererClientRect)(HWND, LPRECT) = nullptr;

	BOOL WINAPI RendererClientRect(HWND a_window, LPRECT a_rect)
	{
		const BOOL result = originalRendererClientRect(a_window, a_rect);
		if (result && a_rect && clientRectWidth && clientRectHeight) {
			static bool logged = false;
			if (!logged) {
				logged = true;
				logger::info("[Scale] Renderer window size {}x{} reported as {}x{}", a_rect->right - a_rect->left, a_rect->bottom - a_rect->top, clientRectWidth, clientRectHeight);
			}
			a_rect->right = a_rect->left + static_cast<LONG>(clientRectWidth);
			a_rect->bottom = a_rect->top + static_cast<LONG>(clientRectHeight);
		}
		return result;
	}

	void InstallRendererClientRectHook(std::uint32_t a_width, std::uint32_t a_height)
	{
		clientRectWidth = a_width;
		clientRectHeight = a_height;
		if (originalRendererClientRect)
			return;
		const std::uintptr_t site = REL::RelocationID(75460, 77245).address() + REL::Relocate(0x192, 0x18B);
		const auto* bytes = reinterpret_cast<const std::uint8_t*>(site);
		if (bytes[0] != 0xFF || bytes[1] != 0x15) {
			logger::error("[Scale] Renderer window-size call not found at {:X} (bytes {:02X} {:02X}); the scene may be drawn zoomed",
				site - REL::Module::get().base(), bytes[0], bytes[1]);
			return;
		}
		// The call is "call [rip+x]": the 6-byte patch returns the address of that pointer slot, not the
		// function. Read the function from the slot (whatever it points to, including other mods' hooks).
		const std::uintptr_t slot = SKSE::GetTrampoline().write_call<6>(site, reinterpret_cast<std::uintptr_t>(&RendererClientRect));
		originalRendererClientRect = *reinterpret_cast<decltype(originalRendererClientRect)*>(slot);
		if (!originalRendererClientRect)
			originalRendererClientRect = &::GetClientRect;
		logger::info("[Scale] Renderer window-size call hooked: the engine viewport follows the render size {}x{}", a_width, a_height);
	}

	// The game's present call in Renderer::End. Hooked at plugin load, so overlay mods that hook it later
	// (SKSE Menu Framework) draw before it. It closes the UI redirect before ENB's present-time passes run.
	using PresentCallFn = void (*)(std::uint32_t);
	PresentCallFn originalPresentCall = nullptr;

	void PresentCall(std::uint32_t a_arg)
	{
		SwapChain::CloseUiWindow();
		originalPresentCall(a_arg);
	}

	void InstallPresentCallHook()
	{
		const std::uintptr_t site = REL::RelocationID(75461, 77246).address() + REL::Relocate(0x9, 0x9);
		if (*reinterpret_cast<const std::uint8_t*>(site) != 0xE8) {
			logger::warn("[Scale] Present call not found at {:X}; the UI redirect ends at present instead", site - REL::Module::get().base());
			return;
		}
		originalPresentCall = reinterpret_cast<PresentCallFn>(SKSE::GetTrampoline().write_call<5>(site, reinterpret_cast<std::uintptr_t>(&PresentCall)));
		logger::info("[Scale] Present call hooked: the UI redirect ends before ENB's present-time passes");
	}

	HRESULT WINAPI GameCreateDeviceAndSwapChainHook(IDXGIAdapter* a_adapter, D3D_DRIVER_TYPE a_driverType, HMODULE a_software, UINT a_flags,
		const D3D_FEATURE_LEVEL* a_levels, UINT a_levelCount, UINT a_sdkVersion, DXGI_SWAP_CHAIN_DESC* a_desc,
		IDXGISwapChain** a_swapChain, ID3D11Device** a_device, D3D_FEATURE_LEVEL* a_level, ID3D11DeviceContext** a_context)
	{
		auto& s = Config::Get();
		bool enb = false;
		{
			auto& st = Config::GetStatus();
			std::scoped_lock lock(st.mutex);
			enb = st.enbDetected;
		}
		const auto basePreset = s.renderSmallerWithEnb.load() ? std::clamp(s.enbQuality.load(), 1u, 4u) : 0u;
		const bool optiWillActivate = OptiScalerBridge::WillActivate();
		bool ffxAvailable = false;
		if (optiWillActivate) {
			std::error_code ec;
			const std::wstring dir(Ffx::kDir);
			ffxAvailable = std::filesystem::exists(dir + L"amd_fidelityfx_loader_dx12.dll", ec) &&
			               std::filesystem::exists(dir + L"amd_fidelityfx_upscaler_dx12.dll", ec);
		} else {
			ffxAvailable = Ffx::IsLoaded() && Ffx::HasFrameGeneration();
		}

		// Resolve target upscale ratio:
		// - OptiScaler enabled: read OptiScaler.ini overrides (Override all -> Quality override -> Base preset).
		//   Final ratio > 1.0 decides whether to render smaller, even when Base preset is Native.
		// - OptiScaler off: exact 2.0.95 behavior (render smaller only when renderSmallerWithEnb && enbQuality > 0).
		float targetUpscaleRatio = 1.0f;
		std::string sizeSource = "Base preset";
		if (optiWillActivate) {
			const auto resolved = OptiScalerBridge::ResolveStartupRenderSize(basePreset);
			targetUpscaleRatio = resolved.upscaleRatio;
			sizeSource = resolved.source;
		} else if (basePreset > 0) {
			targetUpscaleRatio = 1.0f / Config::QualityRatio(basePreset);
		}

		const bool wantSmaller = targetUpscaleRatio > 1.0f;
		const std::string fgConflict = Diagnostics::FrameGenConflict();
		if (!a_desc || !enb || !wantSmaller || !a_desc->Windowed || !ffxAvailable || !s.replaceSwapChain.load() || !fgConflict.empty()) {
			if (a_desc && enb && (wantSmaller || s.renderSmallerWithEnb.load())) {
				const char* reason = "unknown";
				std::string uiReason;
				if (!wantSmaller) {
					reason = "Native AA preset";
				} else if (!a_desc->Windowed) {
					reason = "exclusive fullscreen";
					uiReason = "Exclusive fullscreen - switch Skyrim to Borderless Windowed and restart.";
				} else if (!s.replaceSwapChain.load()) {
					reason = "swap chain replacement off";
					uiReason = "'Replace swap chain' is off - enable it in Advanced > Frame Generation & Pacing and restart.";
				} else if (!fgConflict.empty()) {
					reason = "FG conflict";
					uiReason = std::format("Conflicting frame generator ({}) - remove it and restart.", fgConflict);
				} else if (!ffxAvailable) {
					reason = optiWillActivate ? "FSR DLLs missing in OptiScaler mode" : "FSR/FG not loaded";
					uiReason = "AMD FSR runtime DLLs are missing - reinstall Slop Upscaling and restart.";
				}
				logger::info("[Scale] Render smaller not used ({})", reason);
				if (!uiReason.empty()) {
					auto& st = Config::GetStatus();
					std::scoped_lock lock(st.mutex);
					st.scaleRefusalReason = uiReason;
				}
			}
			if (a_desc && enb && optiWillActivate) {
				logger::info("[Startup] Render size: {}x{} (100% of {}x{}) [source: {}]",
					a_desc->BufferDesc.Width, a_desc->BufferDesc.Height,
					a_desc->BufferDesc.Width, a_desc->BufferDesc.Height, sizeSource);
				auto& st = Config::GetStatus();
				std::scoped_lock lock(st.mutex);
				st.startupRenderSizeSource = sizeSource;
			}
			return gameImportTarget(a_adapter, a_driverType, a_software, a_flags, a_levels, a_levelCount, a_sdkVersion, a_desc, a_swapChain, a_device, a_level, a_context);
		}

		const std::uint32_t displayW = a_desc->BufferDesc.Width;
		const std::uint32_t displayH = a_desc->BufferDesc.Height;
		const float ratio = 1.0f / targetUpscaleRatio;
		const std::uint32_t renderW = std::max(320u, static_cast<std::uint32_t>(static_cast<float>(displayW) * ratio)) & ~1u;
		const std::uint32_t renderH = std::max(180u, static_cast<std::uint32_t>(static_cast<float>(displayH) * ratio)) & ~1u;

		DXGI_SWAP_CHAIN_DESC reduced = *a_desc;
		reduced.BufferDesc.Width = renderW;
		reduced.BufferDesc.Height = renderH;
		SwapChain::SetPresentScale(displayW, displayH, renderW, renderH);
		InstallRendererClientRectHook(renderW, renderH);

		// The engine sizes its render targets from its own screen size; make it match the swap chain.
		if (auto* state = RE::BSGraphics::State::GetSingleton()) {
			logger::info("[Scale] Engine screen size was {}x{}", state->screenWidth, state->screenHeight);
			state->screenWidth = renderW;
			state->screenHeight = renderH;
			state->frameBufferViewport[0] = renderW;
			state->frameBufferViewport[1] = renderH;
		}
		if (auto* prefs = RE::INIPrefSettingCollection::GetSingleton()) {
			if (auto* w = prefs->GetSetting("iSize W:Display"))
				w->data.i = static_cast<std::int32_t>(renderW);
			if (auto* h = prefs->GetSetting("iSize H:Display"))
				h->data.i = static_cast<std::int32_t>(renderH);
		}
		{
			auto& st = Config::GetStatus();
			std::scoped_lock lock(st.mutex);
			st.startupRenderSizeSource = sizeSource;
		}
		logger::info("[Scale] Render smaller: {}x{} -> game and ENB render at {}x{} ({:.0f}%)", displayW, displayH, renderW, renderH, ratio * 100.0f);
		logger::info("[Startup] Render size: {}x{} ({:.0f}% of {}x{}) [source: {}]", renderW, renderH, ratio * 100.0f, displayW, displayH, sizeSource);
		return gameImportTarget(a_adapter, a_driverType, a_software, a_flags, a_levels, a_levelCount, a_sdkVersion, &reduced, a_swapChain, a_device, a_level, a_context);
	}

	// --- Texture sharpening (ENB, render smaller) -----------------------------------------------------
	// World textures are sampled with a negative LOD bias so they keep the detail of the full output
	// resolution. Only wrapping, mip-mapped samplers are changed (world textures); clamped samplers
	// (post-processing, UI, ENB effects) are left alone.
	using CreateSamplerState_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_SAMPLER_DESC*, ID3D11SamplerState**);
	CreateSamplerState_t originalCreateSamplerState = nullptr;
	float samplerLodBias = 0.0f;
	std::atomic<std::uint32_t> biasedSamplers{ 0 };

	HRESULT STDMETHODCALLTYPE CreateSamplerStateHook(ID3D11Device* a_device, const D3D11_SAMPLER_DESC* a_desc, ID3D11SamplerState** a_state)
	{
		if (a_desc && samplerLodBias != 0.0f && a_desc->AddressU == D3D11_TEXTURE_ADDRESS_WRAP && a_desc->MaxLOD > 0.0f &&
			a_desc->Filter != D3D11_FILTER_MIN_MAG_MIP_POINT && a_desc->ComparisonFunc == D3D11_COMPARISON_NEVER) {
			D3D11_SAMPLER_DESC biased = *a_desc;
			biased.MipLODBias = std::clamp(a_desc->MipLODBias + samplerLodBias, -16.0f, 15.99f);
			++biasedSamplers;
			return originalCreateSamplerState(a_device, &biased, a_state);
		}
		return originalCreateSamplerState(a_device, a_desc, a_state);
	}

	void InstallSamplerBias(ID3D11Device* a_device, float a_bias)
	{
		if (!a_device || originalCreateSamplerState)
			return;
		samplerLodBias = a_bias;
		auto** vtable = *reinterpret_cast<void***>(a_device);
		DWORD old = 0;
		if (!VirtualProtect(&vtable[23], sizeof(void*), PAGE_EXECUTE_READWRITE, &old))
			return;
		originalCreateSamplerState = reinterpret_cast<CreateSamplerState_t>(vtable[23]);
		vtable[23] = reinterpret_cast<void*>(&CreateSamplerStateHook);
		VirtualProtect(&vtable[23], sizeof(void*), old, &old);
		{
			auto& status = Config::GetStatus();
			std::scoped_lock lock(status.mutex);
			status.textureLodBias = a_bias;
		}
		logger::info("[Scale] Texture sharpening: LOD bias {:.2f} on world texture samplers", a_bias);
	}

	bool HookSystemD3D11()
	{
		wchar_t dir[MAX_PATH]{};
		if (!GetSystemDirectoryW(dir, MAX_PATH))
			return false;
		const std::wstring path = std::wstring(dir) + L"\\d3d11.dll";
		HMODULE system = LoadLibraryW(path.c_str());
		if (!system) {
			logger::critical("[Device] Could not load {}", stl::utf16_to_utf8(path).value_or("?"));
			return false;
		}
		originalCreateDeviceAndSwapChain = reinterpret_cast<CreateDeviceAndSwapChain_t>(GetProcAddress(system, "D3D11CreateDeviceAndSwapChain"));
		systemCreateDevice = reinterpret_cast<CreateDevice_t>(GetProcAddress(system, "D3D11CreateDevice"));
		if (!originalCreateDeviceAndSwapChain || !systemCreateDevice)
			return false;

		DetourTransactionBegin();
		DetourUpdateThread(GetCurrentThread());
		DetourAttach(reinterpret_cast<PVOID*>(&originalCreateDeviceAndSwapChain), reinterpret_cast<PVOID>(&CreateDeviceAndSwapChainHook));
		const LONG result = DetourTransactionCommit();
		if (result != NO_ERROR) {
			logger::critical("[Device] Detours failed to hook System32 d3d11.dll ({})", result);
			return false;
		}
		logger::info("[Device] Hooked D3D11CreateDeviceAndSwapChain in {} (below any d3d11.dll wrapper)", stl::utf16_to_utf8(path).value_or("?"));
		LogD3D11Wrapper();
		return true;
	}

	void InitLogging()
	{
		auto dir = SKSE::log::log_directory();
		if (!dir)
			return;
		auto path = *dir / "FSR4Standalone.log";
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(path.string(), true);
		spdlog::sinks_init_list sinks{ sink, Diagnostics::MakeRingSink() };  // ring = menu viewer + export
		auto log = std::make_shared<spdlog::logger>("global", sinks);
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);
		log->set_pattern("[%H:%M:%S.%e] [%l] %v");
		spdlog::set_default_logger(std::move(log));
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (a_msg->type == SKSE::MessagingInterface::kDataLoaded) {
			Hotkeys::Install();
			Menu::Register();
			Diagnostics::ScanConflicts();
		}
	}
}

SKSEPluginInfo(
	.Version = REL::Version{ FSR4_VERSION_MAJOR, FSR4_VERSION_MINOR, FSR4_VERSION_PATCH, 0 },
	.Name = "Slop Upscaling and Framegen"sv,
	.Author = "Tester"sv,
	.StructCompatibility = SKSE::StructCompatibility::Independent,
	.RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary);

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	InitLogging();
	SKSE::Init(a_skse);

	const auto version = REL::Module::get().version();
	logger::info("Slop Upscaling and Framegen {} on Skyrim {}", Config::kVersion, version.string());
	if (REL::Module::IsVR() || version >= REL::Version(1, 6, 1180, 0)) {
		logger::critical("Unsupported runtime {} (supported: SE 1.5.97, AE 1.6.x up to 1.6.1170); plugin disabled", version.string());
		return true;
	}

	Config::Load();
	Config::StartAutoSaveWorker();
	const bool optiWillActivateAtLoad = OptiScalerBridge::WillActivate();
	if (Config::Get().spoofNvidia.load()) {
		if (!optiWillActivateAtLoad)
			Spoof::Install();
		else
			logger::info("[Spoof] Skipped while OptiScaler is enabled (OptiScaler handles its own spoofing)");
	}
	if (!optiWillActivateAtLoad) {
		Ffx::Load();
		auto& status = Config::GetStatus();
		std::scoped_lock lock(status.mutex);
		status.ffxLoaded = Ffx::IsLoaded();
	} else {
		logger::info("[OptiScaler] Deferring Ffx::Load() until after OptiScaler loads in Interop::Init()");
	}

	SKSE::AllocTrampoline(512);
	InstallPresentCallHook();
	if (!HookSystemD3D11()) {
		logger::critical("Could not hook D3D11CreateDeviceAndSwapChain; plugin disabled");
		return true;
	}
	// Above ENB (game import): only acts for "Render smaller for more FPS" with ENB.
	gameImportTarget = reinterpret_cast<CreateDeviceAndSwapChain_t>(
		SKSE::PatchIAT(reinterpret_cast<std::uintptr_t>(&GameCreateDeviceAndSwapChainHook), "d3d11.dll", "D3D11CreateDeviceAndSwapChain"));
	if (!gameImportTarget)
		logger::warn("[Scale] Game import of D3D11CreateDeviceAndSwapChain not found; 'Render smaller' unavailable");

	if (EnbBridge::Init()) {
		auto& status = Config::GetStatus();
		std::scoped_lock lock(status.mutex);
		status.enbDetected = true;
	}

	Upscaler::InstallHooks();
	SKSE::GetMessagingInterface()->RegisterListener(OnMessage);
	logger::info("Loaded");
	return true;
}
