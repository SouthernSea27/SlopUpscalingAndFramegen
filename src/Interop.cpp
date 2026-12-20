#include "Interop.h"

#include "BackendStreamline.h"
#include "Backends.h"
#include "Config.h"
#include "Ffx.h"
#include "OptiScalerBridge.h"

#include <d3dx12/d3dx12.h>

namespace Interop
{
	namespace
	{
		winrt::com_ptr<ID3D11Device5> device11;
		winrt::com_ptr<ID3D11DeviceContext4> context11;
		winrt::com_ptr<ID3D12Device> device12;
		winrt::com_ptr<ID3D12CommandQueue> queue;
		winrt::com_ptr<IDXGIFactory4> freshFactory;
		winrt::com_ptr<ID3D11Fence> fence11;
		winrt::com_ptr<ID3D12Fence> fence12;
		std::uint64_t fenceValue = 0;

		constexpr std::size_t kRing = 4;
		std::array<CommandContext, kRing> ring;
		std::size_t ringCursor = 0;
		CommandContext* open = nullptr;
		std::size_t openSlot = 0;

		bool ready = false;

		// Two timestamps per ring slot, resolved into a persistently mapped readback buffer.
		winrt::com_ptr<ID3D12QueryHeap> timestampHeap;
		winrt::com_ptr<ID3D12Resource> timestampReadback;
		const std::uint64_t* timestampData = nullptr;
		double timestampToMs = 0.0;
		std::array<std::atomic<float>, kScopeCount> gpuMs{};

		void WaitFence(std::uint64_t a_value)
		{
			if (a_value == 0 || fence12->GetCompletedValue() >= a_value)
				return;
			HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
			if (event && SUCCEEDED(fence12->SetEventOnCompletion(a_value, event)))
				WaitForSingleObject(event, 2000);  // bounded: a lost device must not hang the render thread
			if (event)
				CloseHandle(event);
		}
	}

	bool Init(ID3D11Device* a_device, ID3D11DeviceContext* a_context, IDXGIAdapter* a_adapter)
	{
		if (ready)
			return true;
		try {
			winrt::check_hresult(a_device->QueryInterface(IID_PPV_ARGS(device11.put())));
			winrt::check_hresult(a_context->QueryInterface(IID_PPV_ARGS(context11.put())));

			winrt::com_ptr<IDXGIAdapter> adapter;
			if (a_adapter) {
				adapter.copy_from(a_adapter);
			} else {
				winrt::com_ptr<IDXGIDevice> dxgiDevice;
				winrt::check_hresult(a_device->QueryInterface(IID_PPV_ARGS(dxgiDevice.put())));
				winrt::check_hresult(dxgiDevice->GetAdapter(adapter.put()));
			}

			DXGI_ADAPTER_DESC adapterDesc{};
			adapter->GetDesc(&adapterDesc);
			const auto gpu = std::format("{} (vendor 0x{:04X}, device 0x{:04X})",
				stl::utf16_to_utf8(adapterDesc.Description).value_or("?"), adapterDesc.VendorId, adapterDesc.DeviceId);
			logger::info("[Interop] Adapter: {}", gpu);
			{
				auto& status = Config::GetStatus();
				std::scoped_lock lock(status.mutex);
				status.gpuName = gpu;
				status.vendorId = adapterDesc.VendorId;
			}

			// Optional OptiScaler passthrough: load right before Streamline / D3D12 device creation
			// so OptiScaler's D3D12/DXGI/LoadLibrary hooks see our device, fresh factory, and upscalers.
			const bool optiWillActivate = OptiScalerBridge::WillActivate();
			const bool optiActive = OptiScalerBridge::LoadIfEnabled();
			if (optiWillActivate) {
				Ffx::Load();
				auto& status = Config::GetStatus();
				std::scoped_lock lock(status.mutex);
				status.ffxLoaded = Ffx::IsLoaded();
				if (!Ffx::IsLoaded()) {
					logger::warn("[FFX] Deferred Ffx::Load() failed in OptiScaler mode; XeSS input only");
					status.backendNotes += "FSR runtime failed to load (XeSS input only)\n";
				}
			}

			winrt::com_ptr<IDXGIAdapter> d3d12Adapter = adapter;
			if (optiActive) {
				// Create a fresh DXGI factory *after* OptiScaler loaded (outside Streamline's proxy)
				// so OptiScaler's CreateDXGIFactory* / CreateSwapChainForHwnd hooks see our swap chain.
				using CreateDXGIFactory2_t = HRESULT(WINAPI*)(UINT, REFIID, void**);
				HMODULE dxgiMod = GetModuleHandleW(L"dxgi.dll");
				if (!dxgiMod)
					dxgiMod = LoadLibraryW(L"dxgi.dll");
				auto createFactory2 = dxgiMod ? reinterpret_cast<CreateDXGIFactory2_t>(GetProcAddress(dxgiMod, "CreateDXGIFactory2")) : nullptr;
				if (createFactory2 && SUCCEEDED(createFactory2(0, IID_PPV_ARGS(freshFactory.put()))) && freshFactory) {
					winrt::com_ptr<IDXGIAdapter> matched;
					if (SUCCEEDED(freshFactory->EnumAdapterByLuid(adapterDesc.AdapterLuid, IID_PPV_ARGS(matched.put()))) && matched)
						d3d12Adapter = matched;
					logger::info("[OptiScaler] Created fresh post-load DXGI factory for D3D12 device and swap chain");
				} else {
					logger::warn("[OptiScaler] Could not create fresh DXGI factory; falling back to adapter parent factory");
				}
			}

			// Streamline (DLSS, DLSS-G, Reflex) must be initialised before the device exists, then
			// wraps it. Every later D3D12 object (queue included) is created through the wrapper.
			// Only load it when an NVIDIA backend is selected: its proxies must never reach the AMD/Intel
			// paths (a proxy queue inside a DXGI swap chain crashes in D3D12Core on the first Present).
			auto& cfg = Config::Get();
			const bool wantStreamline = optiActive ? (cfg.upscalerBackend.load() == 2)
			                                       : (cfg.upscalerBackend.load() == 2 || cfg.frameGenBackend.load() == 2);
			const bool streamline = wantStreamline && Backends::InitStreamline();
			{
				auto& status = Config::GetStatus();
				std::scoped_lock lock(status.mutex);
				status.streamlineLoaded = streamline && Backends::StreamlineReady();
			}
			if (!wantStreamline)
				logger::info("[SL] Not loaded (no NVIDIA backend selected; choose DLSS / DLSS-G and restart to use it)");
			if (optiActive) {
				// Resolve D3D12CreateDevice dynamically *after* OptiScaler loaded.
				using D3D12CreateDevice_t = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
				HMODULE d3d12Mod = GetModuleHandleW(L"d3d12.dll");
				if (!d3d12Mod)
					d3d12Mod = LoadLibraryW(L"d3d12.dll");
				auto createDev12 = d3d12Mod ? reinterpret_cast<D3D12CreateDevice_t>(GetProcAddress(d3d12Mod, "D3D12CreateDevice")) : nullptr;
				if (createDev12)
					winrt::check_hresult(createDev12(d3d12Adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device12.put())));
				else
					winrt::check_hresult(D3D12CreateDevice(d3d12Adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device12.put())));
			} else {
				winrt::check_hresult(D3D12CreateDevice(adapter.get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(device12.put())));
			}
			if (streamline && Backends::StreamlineReady()) {
				ID3D12Device* raw = device12.detach();
				Backends::StreamlineUpgrade(reinterpret_cast<void**>(&raw));  // proxy takes over our reference
				device12.attach(raw);
				Backends::StreamlineSetDevice(device12.get());
			}
			{
				auto& status = Config::GetStatus();
				std::scoped_lock lock(status.mutex);
				const auto text = Backends::StreamlineStatusText();
				if (!text.empty())
					status.backendNotes += "NVIDIA Streamline: " + text + "\n";
			}

			D3D12_COMMAND_QUEUE_DESC queueDesc{};
			queueDesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
			winrt::check_hresult(device12->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(queue.put())));
			queue->SetName(L"FSR4Standalone queue");

			HANDLE shared = nullptr;
			winrt::check_hresult(device12->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(fence12.put())));
			winrt::check_hresult(device12->CreateSharedHandle(fence12.get(), nullptr, GENERIC_ALL, nullptr, &shared));
			const HRESULT hr = device11->OpenSharedFence(shared, IID_PPV_ARGS(fence11.put()));
			CloseHandle(shared);
			winrt::check_hresult(hr);

			for (auto& ctx : ring) {
				winrt::check_hresult(device12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(ctx.allocator.put())));
				winrt::check_hresult(device12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, ctx.allocator.get(), nullptr, IID_PPV_ARGS(ctx.list.put())));
				ctx.list->Close();
			}

			// GPU timers (optional: failure only disables the GPU time readout).
			{
				UINT64 freq = 0;
				D3D12_QUERY_HEAP_DESC qh{ D3D12_QUERY_HEAP_TYPE_TIMESTAMP, static_cast<UINT>(kRing * 2), 0 };
				const auto rb = CD3DX12_RESOURCE_DESC::Buffer(kRing * 2 * sizeof(std::uint64_t));
				const CD3DX12_HEAP_PROPERTIES readback(D3D12_HEAP_TYPE_READBACK);
				void* mapped = nullptr;
				if (SUCCEEDED(queue->GetTimestampFrequency(&freq)) && freq &&
					SUCCEEDED(device12->CreateQueryHeap(&qh, IID_PPV_ARGS(timestampHeap.put()))) &&
					SUCCEEDED(device12->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &rb, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(timestampReadback.put()))) &&
					SUCCEEDED(timestampReadback->Map(0, nullptr, &mapped))) {
					timestampData = static_cast<const std::uint64_t*>(mapped);
					timestampToMs = 1000.0 / static_cast<double>(freq);
				} else {
					timestampHeap = nullptr;
					timestampReadback = nullptr;
					logger::warn("[Interop] GPU timestamps unavailable; GPU time readout disabled");
				}
			}

			ready = true;
			logger::info("[Interop] D3D12 device, queue and shared fence ready");
		} catch (const winrt::hresult_error& e) {
			logger::error("[Interop] Initialisation failed: 0x{:08X}", static_cast<std::uint32_t>(e.code()));
			ready = false;
		}
		return ready;
	}

	bool IsReady() { return ready; }
	ID3D11Device5* Device11() { return device11.get(); }
	ID3D11DeviceContext4* Context11() { return context11.get(); }
	ID3D12Device* Device12() { return device12.get(); }
	ID3D12CommandQueue* Queue() { return queue.get(); }

	winrt::com_ptr<ID3D12CommandQueue> NativeQueue()
	{
		winrt::com_ptr<ID3D12CommandQueue> result;
		if (auto native = Backends::StreamlineNative(queue.get()))
			native->QueryInterface(IID_PPV_ARGS(result.put()));
		return result;
	}

	winrt::com_ptr<IDXGIFactory4> FreshFactory()
	{
		return freshFactory;
	}

	void D3D11ToD3D12()
	{
		++fenceValue;
		context11->Signal(fence11.get(), fenceValue);
		context11->Flush();  // let the D3D12 queue start as soon as the copies are done
		queue->Wait(fence12.get(), fenceValue);
	}

	void D3D12ToD3D11()
	{
		++fenceValue;
		queue->Signal(fence12.get(), fenceValue);
		context11->Wait(fence11.get(), fenceValue);
	}

	void WaitIdle()
	{
		if (!ready)
			return;
		++fenceValue;
		queue->Signal(fence12.get(), fenceValue);
		WaitFence(fenceValue);
	}

	ID3D12GraphicsCommandList* BeginCommandList(GpuScope a_scope)
	{
		const std::size_t slot = ringCursor;
		auto& ctx = ring[slot];
		ringCursor = (ringCursor + 1) % kRing;
		WaitFence(ctx.fenceValue);

		// The slot's previous work is finished: its timestamps are in the readback buffer.
		if (timestampData && ctx.scope != kScopeNone && ctx.fenceValue) {
			const auto begin = timestampData[slot * 2];
			const auto end = timestampData[slot * 2 + 1];
			if (end > begin) {
				const float ms = static_cast<float>(static_cast<double>(end - begin) * timestampToMs);
				auto& avg = gpuMs[ctx.scope];
				const float prev = avg.load();
				avg = prev > 0.0f ? prev * 0.9f + ms * 0.1f : ms;
			}
		}

		ctx.allocator->Reset();
		ctx.list->Reset(ctx.allocator.get(), nullptr);
		ctx.scope = timestampHeap ? a_scope : kScopeNone;
		if (ctx.scope != kScopeNone)
			ctx.list->EndQuery(timestampHeap.get(), D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(slot * 2));
		open = &ctx;
		openSlot = slot;
		return ctx.list.get();
	}

	float GpuMs(GpuScope a_scope) { return a_scope < kScopeCount ? gpuMs[a_scope].load() : 0.0f; }

	void ExecuteCommandList()
	{
		if (!open)
			return;
		if (open->scope != kScopeNone) {
			open->list->EndQuery(timestampHeap.get(), D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(openSlot * 2 + 1));
			open->list->ResolveQueryData(timestampHeap.get(), D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(openSlot * 2), 2,
				timestampReadback.get(), openSlot * 2 * sizeof(std::uint64_t));
		}
		open->list->Close();
		ID3D12CommandList* lists[] = { open->list.get() };
		queue->ExecuteCommandLists(1, lists);
		++fenceValue;
		queue->Signal(fence12.get(), fenceValue);
		open->fenceValue = fenceValue;
		open = nullptr;
	}

	void Transition(ID3D12GraphicsCommandList* a_list, ID3D12Resource* a_res, D3D12_RESOURCE_STATES a_before, D3D12_RESOURCE_STATES a_after)
	{
		if (!a_res || a_before == a_after)
			return;
		auto barrier = CD3DX12_RESOURCE_BARRIER::Transition(a_res, a_before, a_after);
		a_list->ResourceBarrier(1, &barrier);
	}

	bool SharedTexture::Create(std::uint32_t a_width, std::uint32_t a_height, DXGI_FORMAT a_format, UINT a_bindFlags, const char* a_name)
	{
		Reset();
		desc.Width = a_width;
		desc.Height = a_height;
		desc.MipLevels = 1;
		desc.ArraySize = 1;
		desc.Format = a_format;
		desc.SampleDesc.Count = 1;
		desc.Usage = D3D11_USAGE_DEFAULT;
		desc.BindFlags = a_bindFlags;
		desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

		try {
			winrt::check_hresult(device11->CreateTexture2D(&desc, nullptr, tex11.put()));

			winrt::com_ptr<IDXGIResource1> dxgiRes;
			winrt::check_hresult(tex11->QueryInterface(IID_PPV_ARGS(dxgiRes.put())));
			HANDLE handle = nullptr;
			winrt::check_hresult(dxgiRes->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle));
			const HRESULT hr = device12->OpenSharedHandle(handle, IID_PPV_ARGS(res12.put()));
			CloseHandle(handle);
			winrt::check_hresult(hr);

			if (a_bindFlags & D3D11_BIND_SHADER_RESOURCE)
				winrt::check_hresult(device11->CreateShaderResourceView(tex11.get(), nullptr, srv.put()));
			if (a_bindFlags & D3D11_BIND_UNORDERED_ACCESS)
				winrt::check_hresult(device11->CreateUnorderedAccessView(tex11.get(), nullptr, uav.put()));
			if (a_bindFlags & D3D11_BIND_RENDER_TARGET)
				winrt::check_hresult(device11->CreateRenderTargetView(tex11.get(), nullptr, rtv.put()));

			if (a_name) {
				tex11->SetPrivateData(WKPDID_D3DDebugObjectName, static_cast<UINT>(std::strlen(a_name)), a_name);
				res12->SetName(stl::utf8_to_utf16(a_name).value_or(L"").c_str());
			}
		} catch (const winrt::hresult_error& e) {
			logger::error("[Interop] Shared texture '{}' ({}x{}, format {}) failed: 0x{:08X}",
				a_name ? a_name : "?", a_width, a_height, static_cast<int>(a_format), static_cast<std::uint32_t>(e.code()));
			Reset();
			return false;
		}
		return true;
	}

	winrt::com_ptr<ID3DBlob> Compile(std::string_view a_source, const char* a_entry, const char* a_target, const char* a_name)
	{
		winrt::com_ptr<ID3DBlob> blob, errors;
		const HRESULT hr = D3DCompile(a_source.data(), a_source.size(), a_name, nullptr, nullptr, a_entry, a_target,
			D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, blob.put(), errors.put());
		if (FAILED(hr)) {
			logger::error("[Interop] Shader '{}' failed to compile: {}", a_name,
				errors ? std::string_view(static_cast<const char*>(errors->GetBufferPointer()), errors->GetBufferSize()) : "no log"sv);
			return nullptr;
		}
		return blob;
	}

	StateBackup::StateBackup(ID3D11DeviceContext* a_context) :
		ctx(a_context)
	{
		ctx->CSGetShader(cs.put(), nullptr, nullptr);
		ctx->CSGetShaderResources(0, 4, csSRV.data());
		ctx->CSGetUnorderedAccessViews(0, 4, csUAV.data());
		ctx->CSGetConstantBuffers(0, 1, &csCB);
		ctx->VSGetShader(vs.put(), nullptr, nullptr);
		ctx->PSGetShader(ps.put(), nullptr, nullptr);
		ctx->PSGetShaderResources(0, 4, psSRV.data());
		ctx->PSGetConstantBuffers(0, 1, &psCB);
		ctx->PSGetSamplers(0, 1, &psSampler);
		ctx->IAGetInputLayout(layout.put());
		ctx->IAGetPrimitiveTopology(&topology);
		ctx->RSGetState(rs.put());
		ctx->RSGetViewports(&viewportCount, viewports.data());
		ctx->OMGetRenderTargets(2, rtv.data(), &dsv);
		ctx->OMGetBlendState(blend.put(), blendFactor.data(), &sampleMask);
		ctx->OMGetDepthStencilState(depthState.put(), &stencilRef);
	}

	StateBackup::~StateBackup()
	{
		ctx->CSSetShader(cs.get(), nullptr, 0);
		ctx->CSSetShaderResources(0, 4, csSRV.data());
		const UINT keep[4] = { UINT(-1), UINT(-1), UINT(-1), UINT(-1) };
		ctx->CSSetUnorderedAccessViews(0, 4, csUAV.data(), keep);
		ctx->CSSetConstantBuffers(0, 1, &csCB);
		ctx->VSSetShader(vs.get(), nullptr, 0);
		ctx->PSSetShader(ps.get(), nullptr, 0);
		ctx->PSSetShaderResources(0, 4, psSRV.data());
		ctx->PSSetConstantBuffers(0, 1, &psCB);
		ctx->PSSetSamplers(0, 1, &psSampler);
		ctx->IASetInputLayout(layout.get());
		ctx->IASetPrimitiveTopology(topology);
		ctx->RSSetState(rs.get());
		ctx->RSSetViewports(viewportCount, viewports.data());
		ctx->OMSetRenderTargets(2, rtv.data(), dsv);
		ctx->OMSetBlendState(blend.get(), blendFactor.data(), sampleMask);
		ctx->OMSetDepthStencilState(depthState.get(), stencilRef);

		// The Get* calls above returned owned references.
		for (auto* p : csSRV) if (p) p->Release();
		for (auto* p : psSRV) if (p) p->Release();
		for (auto* p : csUAV) if (p) p->Release();
		for (auto* p : rtv) if (p) p->Release();
		if (dsv) dsv->Release();
		if (csCB) csCB->Release();
		if (psCB) psCB->Release();
		if (psSampler) psSampler->Release();
	}
}
