#include "ffxiv_framegen/d3d12_device.hpp"

namespace ffxiv_framegen
{
	using Microsoft::WRL::ComPtr;

	namespace
	{
		HMODULE runtime()
		{
			static const HMODULE module =
				LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
			return module;
		}

		template <typename Function>
		Function resolve(const char *name)
		{
			return runtime() != nullptr
			           ? reinterpret_cast<Function>(
							 reinterpret_cast<void *>(GetProcAddress(runtime(), name)))
			           : nullptr;
		}
	}

	HRESULT create_private_d3d12_device(
		IDXGIAdapter *adapter, ComPtr<ID3D12Device> &device, std::string &error)
	{
		using GetInterface = HRESULT(WINAPI *)(REFCLSID, REFIID, void **);
		const auto get_interface = resolve<GetInterface>("D3D12GetInterface");
		if (get_interface == nullptr)
		{
			error = "D3D12GetInterface is unavailable";
			return E_NOINTERFACE;
		}
		ComPtr<ID3D12DeviceFactory> factory;
		HRESULT hr = get_interface(CLSID_D3D12DeviceFactory, IID_PPV_ARGS(&factory));
		if (FAILED(hr) || !factory)
		{
			error = "CLSID_D3D12DeviceFactory is unavailable";
			return FAILED(hr) ? hr : E_NOINTERFACE;
		}
		hr = factory->SetFlags(D3D12_DEVICE_FACTORY_FLAG_DISALLOW_STORING_NEW_DEVICE_AS_SINGLETON);
		if (SUCCEEDED(hr))
			hr = factory->CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device));
		if (FAILED(hr))
			error = "private D3D12 device creation failed";
		return hr;
	}

	HRESULT get_shared_d3d12_device(
		IDXGIAdapter *adapter, ComPtr<ID3D12Device> &device, std::string &error)
	{
		// ReShade's IID_UnwrappedObject (com_utils.hpp).
		static const GUID kUnwrapped = {
			0x7f2c9a11, 0x3b4e, 0x4d6a, {0x81, 0x2f, 0x5e, 0x9c, 0xd3, 0x7a, 0x1b, 0x42}};
		using CreateDevice = HRESULT(WINAPI *)(IUnknown *, D3D_FEATURE_LEVEL, REFIID, void **);
		const auto create = resolve<CreateDevice>("D3D12CreateDevice");
		ComPtr<ID3D12Device> created;
		const HRESULT hr = create != nullptr
		                       ? create(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&created))
		                       : E_NOINTERFACE;
		if (FAILED(hr) || !created)
		{
			error = "D3D12CreateDevice failed";
			return FAILED(hr) ? hr : E_FAIL;
		}
		ID3D12Device *raw = nullptr;
		if (SUCCEEDED(created->QueryInterface(kUnwrapped, reinterpret_cast<void **>(&raw))) &&
		    raw != nullptr)
		{
			device.Attach(raw);
			// Keep one reference on the proxy for good: dropping the last one
			// would announce destroy_device to every add-on.
			static_cast<void>(created.Detach());
		}
		else
			device = created;
		return S_OK;
	}
}
