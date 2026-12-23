#pragma once

#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_2.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <mutex>
#include <string>

namespace ffxiv_framegen
{
	struct SharedCaptureStatus
	{
		bool ready = false;
		std::uint64_t copies = 0;
		std::string error;
	};

	// Phase-1 validation for the D3D11 -> D3D12 hand-off that the future
	// DLSS-G presenter needs. This class never presents and never enters the
	// game's DLSS-SR path.
	class SharedCapture
	{
	public:
		bool initialize(ID3D11Device *device, UINT width, UINT height, DXGI_FORMAT format,
		                std::string &error);
		void capture(ID3D11Texture2D *source);
		void shutdown();
		SharedCaptureStatus status() const;

	private:
		mutable std::mutex mutex_;
		Microsoft::WRL::ComPtr<ID3D11Device> device11_;
		Microsoft::WRL::ComPtr<ID3D11DeviceContext> context11_;
		Microsoft::WRL::ComPtr<ID3D11Texture2D> shared11_;
		Microsoft::WRL::ComPtr<ID3D12Device> device12_;
		Microsoft::WRL::ComPtr<ID3D12Resource> shared12_;
		bool ready_ = false;
		std::uint64_t copies_ = 0;
		std::string error_;
	};
}
