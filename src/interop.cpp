#include "ffxiv_framegen/interop.hpp"

#include <cstdio>
#include <utility>

namespace ffxiv_framegen
{
	namespace
	{
		template <typename T>
		void release(Microsoft::WRL::ComPtr<T> &pointer)
		{
			pointer.Reset();
		}
	}

	bool SharedCapture::initialize(ID3D11Device *device, UINT width, UINT height, DXGI_FORMAT format,
	                               std::string &error)
	{
		std::lock_guard lock(mutex_);
		ready_ = false;
		error_.clear();
		release(shared11_);
		release(shared12_);
		release(device12_);
		release(context11_);
		release(device11_);

		if (device == nullptr || width == 0 || height == 0)
		{
			error = "invalid D3D11 device or texture dimensions";
			error_ = error;
			return false;
		}

		device11_ = device;
		device11_->GetImmediateContext(&context11_);
		if (!context11_)
		{
			error = "ID3D11Device::GetImmediateContext failed";
			error_ = error;
			return false;
		}

		D3D11_TEXTURE2D_DESC texture_desc{};
		texture_desc.Width = width;
		texture_desc.Height = height;
		texture_desc.MipLevels = 1;
		texture_desc.ArraySize = 1;
		texture_desc.Format = format;
		texture_desc.SampleDesc.Count = 1;
		texture_desc.Usage = D3D11_USAGE_DEFAULT;
		texture_desc.BindFlags = 0;
		texture_desc.CPUAccessFlags = 0;
		texture_desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

		HRESULT hr = device11_->CreateTexture2D(&texture_desc, nullptr, &shared11_);
		if (FAILED(hr))
		{
			char detail[128]{};
			std::snprintf(detail, sizeof(detail), "CreateTexture2D failed (0x%08X)",
			              static_cast<unsigned>(hr));
			error = detail;
			error_ = error;
			return false;
		}

		Microsoft::WRL::ComPtr<IDXGIDevice> dxgi_device;
		Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
		hr = device11_.As(&dxgi_device);
		if (SUCCEEDED(hr))
			hr = dxgi_device->GetAdapter(&adapter);
		if (FAILED(hr) || !adapter)
		{
			error = "failed to resolve the rendering adapter";
			error_ = error;
			return false;
		}

		hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device12_));
		if (FAILED(hr))
		{
			char detail[160]{};
			std::snprintf(detail, sizeof(detail), "D3D12CreateDevice failed (0x%08X)",
			              static_cast<unsigned>(hr));
			error = detail;
			error_ = error;
			return false;
		}

		Microsoft::WRL::ComPtr<IDXGIResource1> resource;
		hr = shared11_.As(&resource);
		if (FAILED(hr))
		{
			error = "IDXGIResource1 unavailable for the shared D3D11 texture";
			error_ = error;
			return false;
		}
		HANDLE handle = nullptr;
		hr = resource->CreateSharedHandle(
			nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr, &handle);
		if (FAILED(hr) || handle == nullptr)
		{
			char detail[160]{};
			std::snprintf(detail, sizeof(detail), "CreateSharedHandle failed (0x%08X)",
			              static_cast<unsigned>(hr));
			error = detail;
			error_ = error;
			return false;
		}
		hr = device12_->OpenSharedHandle(handle, IID_PPV_ARGS(&shared12_));
		CloseHandle(handle);
		if (FAILED(hr) || !shared12_)
		{
			char detail[160]{};
			std::snprintf(detail, sizeof(detail), "D3D12 OpenSharedHandle failed (0x%08X)",
			              static_cast<unsigned>(hr));
			error = detail;
			error_ = error;
			return false;
		}

		ready_ = true;
		copies_ = 0;
		return true;
	}

	void SharedCapture::capture(ID3D11Texture2D *source)
	{
		if (source == nullptr)
			return;
		std::lock_guard lock(mutex_);
		if (!ready_ || !context11_ || !shared11_)
			return;
		context11_->CopyResource(shared11_.Get(), source);
		++copies_;
	}

	void SharedCapture::shutdown()
	{
		std::lock_guard lock(mutex_);
		ready_ = false;
		release(shared12_);
		release(device12_);
		release(shared11_);
		release(context11_);
		release(device11_);
	}

	SharedCaptureStatus SharedCapture::status() const
	{
		std::lock_guard lock(mutex_);
		SharedCaptureStatus result;
		result.ready = ready_;
		result.copies = copies_;
		result.error = error_;
		return result;
	}
}
