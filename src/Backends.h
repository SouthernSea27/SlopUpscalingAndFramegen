#pragma once
// Pluggable upscaler and frame-generation backends.
//
// Upscalers (switchable live): FSR (AMD FidelityFX), XeSS (Intel), DLSS (NVIDIA Streamline).
// Frame generators (chosen at startup, they own the swap chain): FSR FG, XeFG (+XeLL), DLSS-G (+Reflex).
//
// Conventions shared by every backend
// ------------------------------------
// * All resources are D3D12 resources opened from D3D11 shared textures (see Interop.h).
//   Upscaler inputs arrive in D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, the output in
//   D3D12_RESOURCE_STATE_UNORDERED_ACCESS; the backend must leave them in those states.
//   Frame-generation inputs (depth, motion, HUD-less) are in D3D12_RESOURCE_STATE_COMMON.
// * Render-size data sits in the top-left corner of display-size textures.
// * jitterX/jitterY: sub-pixel jitter in render pixels, range [-0.5, 0.5], in the sign convention
//   FSR expects (FSR's jitterOffset = { jitterX, jitterY }). DLSS uses the same convention.
//   Backends with a different convention convert.
// * Motion vectors are in UV space (render-size UV); FSR uses motionVectorScale = renderSize.
// * Depth is R32_FLOAT, standard (not inverted), not infinite.
// * Colour into the upscaler is linear HDR (R16G16B16A16_FLOAT, before tone mapping).
// * Matrices: DirectX row-vector convention (clip = float4(pos,1) * M), stored row-major,
//   exactly as the engine keeps them. View matrices are camera-relative (engine position adjust).

#include "Interop.h"

namespace Backends
{
	enum class UpscalerKind : std::uint32_t
	{
		kFSR = 0,
		kXeSS = 1,
		kDLSS = 2,
	};

	enum class FrameGenKind : std::uint32_t
	{
		kFSR = 0,
		kXeFG = 1,
		kDLSSG = 2,
	};

	struct Camera
	{
		float view[16]{};                 // world (camera-relative) -> view
		float projection[16]{};           // jittered
		float projectionUnjittered[16]{};
		float viewProjUnjittered[16]{};
		float prevViewProjUnjittered[16]{};
		float position[3]{};              // world space
		float up[3]{}, right[3]{}, forward[3]{};
		float nearPlane = 1.0f, farPlane = 1000.0f;
		float fovVerticalRad = 1.0f;
		float aspect = 1.0f;
	};

	struct UpscaleParams
	{
		ID3D12GraphicsCommandList* list = nullptr;
		ID3D12Resource* color = nullptr;     // render size, HDR linear
		ID3D12Resource* depth = nullptr;     // render size, R32_FLOAT
		ID3D12Resource* motion = nullptr;    // render size, R16G16_FLOAT, UV space
		ID3D12Resource* reactive = nullptr;  // render size, R8_UNORM (may be ignored)
		ID3D12Resource* output = nullptr;    // display size, same format as color
		std::uint32_t renderWidth = 0, renderHeight = 0;
		std::uint32_t displayWidth = 0, displayHeight = 0;
		float jitterX = 0.0f, jitterY = 0.0f;
		// Motion vector UV -> render pixels. 0 = render size (the documented convention); the diagnostics
		// switch passes the display size to test vectors that span the whole target instead.
		float motionScaleX = 0.0f, motionScaleY = 0.0f;
		float MotionScaleX() const { return motionScaleX > 0.0f ? motionScaleX : static_cast<float>(renderWidth); }
		float MotionScaleY() const { return motionScaleY > 0.0f ? motionScaleY : static_cast<float>(renderHeight); }
		float sharpness = 0.0f;               // 0..1
		float frameTimeMs = 16.6f;
		bool reset = false;
		Camera camera;
	};

	class IUpscaler
	{
	public:
		virtual ~IUpscaler() = default;
		// Creates the feature for this display size. Called again when the size changes.
		// Must return false (and log why) if the GPU/runtime cannot run it.
		virtual bool Create(ID3D12Device* a_device, std::uint32_t a_displayWidth, std::uint32_t a_displayHeight) = 0;
		virtual void Destroy() = 0;
		// Records the upscale into params.list. Returns false on failure.
		virtual bool Dispatch(const UpscaleParams& a_params) = 0;
		// Human-readable active provider, e.g. "FSR 4.1.2", "XeSS 3.0.0", "DLSS 310.4".
		virtual std::string ProviderName() const = 0;
		// Optional: query display/render upscale ratio (e.g. 1.5 for 67%) for Slop quality 0..4.
		// Returns 0.0f when unsupported or unavailable.
		virtual float QueryUpscaleRatio(std::uint32_t /*a_quality*/) { return 0.0f; }
	};

	struct FrameGenParams
	{
		ID3D12GraphicsCommandList* list = nullptr;  // recorded before the game's Present
		ID3D12Resource* depth = nullptr;             // R32_FLOAT, render size region
		ID3D12Resource* motion = nullptr;            // R16G16_FLOAT, render size region, UV
		ID3D12Resource* hudLess = nullptr;           // display size, scene without UI
		ID3D12Resource* backBuffer = nullptr;        // display size, scene + UI (what will be presented)
		std::uint32_t renderWidth = 0, renderHeight = 0;
		std::uint32_t displayWidth = 0, displayHeight = 0;
		float jitterX = 0.0f, jitterY = 0.0f;
		float frameTimeMs = 16.6f;
		bool generate = false;   // false = present real frames only this frame
		bool reset = false;
		std::uint64_t frameID = 0;
		Camera camera;
	};

	class IFrameGen
	{
	public:
		virtual ~IFrameGen() = default;
		// Creates the frame-generation swap chain for the game window. a_queue is the queue the
		// proxy presents from. Returns null (and logs) on failure.
		virtual IDXGISwapChain4* CreateSwapChain(IDXGIFactory4* a_factory, ID3D12CommandQueue* a_queue, HWND a_window, const DXGI_SWAP_CHAIN_DESC1& a_desc) = 0;
		// Called after the swap chain's buffers were resized.
		virtual void OnResize(const DXGI_SWAP_CHAIN_DESC1& a_desc) = 0;
		// Records/configures everything for this frame. Called right before IDXGISwapChain::Present.
		virtual void BeforePresent(const FrameGenParams& a_params) = 0;
		// Optional hooks around the frame (latency markers).
		virtual void OnSimulationStart(std::uint64_t /*a_frameID*/) {}
		virtual void OnRenderSubmitStart(std::uint64_t /*a_frameID*/) {}
		virtual void OnPresentStart(std::uint64_t /*a_frameID*/) {}
		virtual void OnCommandListExecuted() {}
		virtual void OnPresentEnd(std::uint64_t /*a_frameID*/) {}
		virtual std::string ProviderName() const = 0;
		// Generated frames per real frame this backend supports (1 = 2x).
		virtual std::uint32_t MaxGeneratedFrames() const { return 1; }
		// Let the backend's own limiter hold real frames to a_realFps (0 = no cap). Returns true if it
		// does (XeLL); otherwise the plugin paces with its own timer.
		virtual bool ApplyFrameCap(double /*a_realFps*/) { return false; }
		// True when the backend actually interpolated frames on the last Present (not just requested).
		// Prevents Pace() from halving real FPS when XeFG or DLSS-G falls back to 1x.
		virtual bool LastPresentGenerated() const { return true; }
		// Actual total frames presented per real frame on the last Present (e.g. 2 = 2x, 4 = 4x), or 0 if unknown.
		virtual std::uint32_t LastFramesPresented() const { return 0; }
		// True for a plain passthrough swap chain (no internal FG backend attached).
		virtual bool IsPassthrough() const { return false; }
	};

	// Factories (one per backend, each in its own .cpp). Return null if the runtime DLLs are missing.
	// a_ldr: input is the finished, tone-mapped frame (render-smaller mode) instead of HDR kMAIN.
	std::unique_ptr<IUpscaler> CreateFsrUpscaler(bool a_ldr = false);
	std::unique_ptr<IUpscaler> CreateXessUpscaler(bool a_ldr = false);
	std::unique_ptr<IUpscaler> CreateDlssUpscaler();
	std::unique_ptr<IFrameGen> CreateFsrFrameGen();
	std::unique_ptr<IFrameGen> CreateXefgFrameGen();
	std::unique_ptr<IFrameGen> CreateDlssgFrameGen();

	// Streamline must be initialised before the D3D12 device is created (it interposes D3D12/DXGI).
	// Returns true if Streamline loaded; DLSS/DLSS-G/Reflex are unavailable otherwise.
	bool InitStreamline();
	bool StreamlineReady();
	// Lets Streamline wrap a D3D12 device / DXGI factory it did not create (slUpgradeInterface).
	void StreamlineUpgrade(void** a_interface);
	// Streamline needs the device once created (slSetD3DDevice).
	void StreamlineSetDevice(ID3D12Device* a_device);
	// The real D3D12/DXGI object behind a Streamline proxy (AddRef'd), or a_object itself (AddRef'd)
	// when it is not a proxy. DXGI must never see a proxy queue unless Streamline made the swap chain.
	winrt::com_ptr<IUnknown> StreamlineNative(IUnknown* a_object);
}
