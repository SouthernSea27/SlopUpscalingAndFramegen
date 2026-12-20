#pragma once
// D3D11 <-> D3D12 interop: the D3D12 device that runs the AMD runtime, a shared fence,
// shared textures visible to both APIs, and a small ring of D3D12 command lists.

namespace Interop
{
	// A D3D11 texture created as an NT-handle shared resource and opened on the D3D12 device.
	struct SharedTexture
	{
		winrt::com_ptr<ID3D11Texture2D> tex11;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		winrt::com_ptr<ID3D11UnorderedAccessView> uav;
		winrt::com_ptr<ID3D11RenderTargetView> rtv;
		winrt::com_ptr<ID3D12Resource> res12;
		D3D11_TEXTURE2D_DESC desc{};

		bool Create(std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format, UINT a_bindFlags, const char* a_name);
		void Reset() { *this = {}; }
		explicit operator bool() const { return tex11 && res12; }
	};

	struct CommandContext
	{
		winrt::com_ptr<ID3D12CommandAllocator> allocator;
		winrt::com_ptr<ID3D12GraphicsCommandList> list;
		std::uint64_t fenceValue = 0;
		std::uint32_t scope = 0;  // GpuScope of the work recorded in it (timestamps), 0 = untimed
	};

	// GPU time measurement of the plugin's own D3D12 work (timestamp queries, read one ring cycle later).
	enum GpuScope : std::uint32_t
	{
		kScopeNone = 0,
		kScopeUpscale = 1,    // anti-aliasing / upscaling (+ Neural Rendering)
		kScopeFrameGen = 2,   // back buffer copy + frame generation dispatch (interpolation itself runs in the FG swap chain)
		kScopeCount = 3
	};
	float GpuMs(GpuScope a_scope);  // smoothed, 0 if unknown

	// Called from the D3D11 device-creation hook.
	bool Init(ID3D11Device* a_device, ID3D11DeviceContext* a_context, IDXGIAdapter* a_adapter);
	bool IsReady();

	ID3D11Device5* Device11();
	ID3D11DeviceContext4* Context11();
	ID3D12Device* Device12();
	ID3D12CommandQueue* Queue();
	// The queue without any Streamline proxy, for swap chains Streamline does not own.
	winrt::com_ptr<ID3D12CommandQueue> NativeQueue();
	// Fresh post-OptiScaler DXGI factory (non-null only when OptiScaler passthrough is active).
	winrt::com_ptr<IDXGIFactory4> FreshFactory();

	// Hands the D3D11 work recorded so far to the D3D12 queue (signal + flush + GPU wait).
	void D3D11ToD3D12();
	// Makes subsequent D3D11 work wait for everything submitted to the D3D12 queue.
	void D3D12ToD3D11();

	// Blocks until the D3D12 queue has finished all submitted work (bounded wait).
	void WaitIdle();

	// Begins a command list from the ring (waits on the CPU if that slot is still in flight).
	ID3D12GraphicsCommandList* BeginCommandList(GpuScope a_scope = kScopeNone);
	// Closes and executes the list returned by BeginCommandList.
	void ExecuteCommandList();

	void Transition(ID3D12GraphicsCommandList* a_list, ID3D12Resource* a_res, D3D12_RESOURCE_STATES a_before, D3D12_RESOURCE_STATES a_after);

	// Compiles HLSL source with d3dcompiler_47. Returns null and logs on failure.
	winrt::com_ptr<ID3DBlob> Compile(std::string_view a_source, const char* a_entry, const char* a_target, const char* a_name);

	// Saves and restores the D3D11 pipeline state the plugin touches, so the engine's own
	// state cache stays truthful after our passes.
	class StateBackup
	{
	public:
		explicit StateBackup(ID3D11DeviceContext* a_context);
		~StateBackup();

	private:
		ID3D11DeviceContext* ctx;
		winrt::com_ptr<ID3D11ComputeShader> cs;
		winrt::com_ptr<ID3D11VertexShader> vs;
		winrt::com_ptr<ID3D11PixelShader> ps;
		std::array<ID3D11ShaderResourceView*, 4> csSRV{}, psSRV{};
		std::array<ID3D11UnorderedAccessView*, 4> csUAV{};
		ID3D11Buffer* csCB = nullptr;
		ID3D11Buffer* psCB = nullptr;
		ID3D11SamplerState* psSampler = nullptr;
		winrt::com_ptr<ID3D11InputLayout> layout;
		D3D11_PRIMITIVE_TOPOLOGY topology{};
		winrt::com_ptr<ID3D11RasterizerState> rs;
		UINT viewportCount = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
		std::array<D3D11_VIEWPORT, D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE> viewports{};
		std::array<ID3D11RenderTargetView*, 2> rtv{};
		ID3D11DepthStencilView* dsv = nullptr;
		winrt::com_ptr<ID3D11BlendState> blend;
		std::array<float, 4> blendFactor{};
		UINT sampleMask = 0;
		winrt::com_ptr<ID3D11DepthStencilState> depthState;
		UINT stencilRef = 0;
	};
}
