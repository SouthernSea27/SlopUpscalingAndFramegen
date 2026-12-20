#include "Spoof.h"

#include <intrin.h>

namespace Spoof
{
	namespace
	{
		constexpr UINT kNvidiaVendor = 0x10DE;
		constexpr UINT kRtx4090Device = 0x2684;
		constexpr wchar_t kName[] = L"NVIDIA GeForce RTX 4090";

		bool active = false;

		using GetDesc_t = HRESULT(STDMETHODCALLTYPE*)(IDXGIAdapter*, DXGI_ADAPTER_DESC*);
		using GetDesc1_t = HRESULT(STDMETHODCALLTYPE*)(IDXGIAdapter1*, DXGI_ADAPTER_DESC1*);
		using GetDesc2_t = HRESULT(STDMETHODCALLTYPE*)(IDXGIAdapter2*, DXGI_ADAPTER_DESC2*);
		using GetDesc3_t = HRESULT(STDMETHODCALLTYPE*)(IDXGIAdapter4*, DXGI_ADAPTER_DESC3*);
		GetDesc_t origGetDesc = nullptr;
		GetDesc1_t origGetDesc1 = nullptr;
		GetDesc2_t origGetDesc2 = nullptr;
		GetDesc3_t origGetDesc3 = nullptr;

		// Only NVIDIA's own components are lied to.
		bool CallerWantsSpoof(void* a_returnAddress)
		{
			HMODULE module = nullptr;
			if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
					static_cast<LPCWSTR>(a_returnAddress), &module))
				return false;
			wchar_t path[MAX_PATH]{};
			if (!GetModuleFileNameW(module, path, MAX_PATH))
				return false;
			std::wstring name = std::filesystem::path(path).filename().wstring();
			std::ranges::transform(name, name.begin(), ::towlower);
			return name.starts_with(L"sl.") || name.starts_with(L"nvngx") || name.starts_with(L"_nvngx");
		}

		template <class Desc>
		void Apply(Desc* a_desc)
		{
			if (!a_desc || a_desc->VendorId == kNvidiaVendor)
				return;
			a_desc->VendorId = kNvidiaVendor;
			a_desc->DeviceId = kRtx4090Device;
			a_desc->SubSysId = 0;
			a_desc->Revision = 0xA1;
			wcsncpy_s(a_desc->Description, kName, _TRUNCATE);
		}

		HRESULT STDMETHODCALLTYPE HookGetDesc(IDXGIAdapter* a_this, DXGI_ADAPTER_DESC* a_desc)
		{
			const HRESULT hr = origGetDesc(a_this, a_desc);
			if (SUCCEEDED(hr) && CallerWantsSpoof(_ReturnAddress()))
				Apply(a_desc);
			return hr;
		}
		HRESULT STDMETHODCALLTYPE HookGetDesc1(IDXGIAdapter1* a_this, DXGI_ADAPTER_DESC1* a_desc)
		{
			const HRESULT hr = origGetDesc1(a_this, a_desc);
			if (SUCCEEDED(hr) && CallerWantsSpoof(_ReturnAddress()))
				Apply(a_desc);
			return hr;
		}
		HRESULT STDMETHODCALLTYPE HookGetDesc2(IDXGIAdapter2* a_this, DXGI_ADAPTER_DESC2* a_desc)
		{
			const HRESULT hr = origGetDesc2(a_this, a_desc);
			if (SUCCEEDED(hr) && CallerWantsSpoof(_ReturnAddress()))
				Apply(a_desc);
			return hr;
		}
		HRESULT STDMETHODCALLTYPE HookGetDesc3(IDXGIAdapter4* a_this, DXGI_ADAPTER_DESC3* a_desc)
		{
			const HRESULT hr = origGetDesc3(a_this, a_desc);
			if (SUCCEEDED(hr) && CallerWantsSpoof(_ReturnAddress()))
				Apply(a_desc);
			return hr;
		}

		template <class T>
		void PatchSlot(void** a_vtable, std::size_t a_index, T a_hook, T& a_original)
		{
			DWORD old = 0;
			if (!VirtualProtect(&a_vtable[a_index], sizeof(void*), PAGE_READWRITE, &old))
				return;
			a_original = reinterpret_cast<T>(a_vtable[a_index]);
			a_vtable[a_index] = reinterpret_cast<void*>(a_hook);
			VirtualProtect(&a_vtable[a_index], sizeof(void*), old, &old);
		}
	}

	void Install()
	{
		if (active)
			return;
		winrt::com_ptr<IDXGIFactory1> factory;
		if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))) {
			logger::warn("[Spoof] No DXGI factory; spoofing not installed");
			return;
		}
		winrt::com_ptr<IDXGIAdapter1> adapter;
		if (FAILED(factory->EnumAdapters1(0, adapter.put()))) {
			logger::warn("[Spoof] No adapter; spoofing not installed");
			return;
		}
		// Every DXGI adapter object shares dxgi.dll's vtable, so one patch covers all of them.
		// Slots: IUnknown 0-2, IDXGIObject 3-6, IDXGIAdapter EnumOutputs 7 / GetDesc 8 /
		// CheckInterfaceSupport 9, IDXGIAdapter1 GetDesc1 10, IDXGIAdapter2 GetDesc2 11,
		// IDXGIAdapter3 12-17, IDXGIAdapter4 GetDesc3 18.
		auto** vtable = *reinterpret_cast<void***>(adapter.get());
		PatchSlot(vtable, 8, &HookGetDesc, origGetDesc);
		PatchSlot(vtable, 10, &HookGetDesc1, origGetDesc1);
		if (adapter.try_as<IDXGIAdapter2>())
			PatchSlot(vtable, 11, &HookGetDesc2, origGetDesc2);
		if (adapter.try_as<IDXGIAdapter4>())
			PatchSlot(vtable, 18, &HookGetDesc3, origGetDesc3);
		active = origGetDesc && origGetDesc1;
		logger::info("[Spoof] {}: NVIDIA components will see an {}", active ? "Installed" : "Failed", "RTX 4090");
	}

	bool Active() { return active; }
}
