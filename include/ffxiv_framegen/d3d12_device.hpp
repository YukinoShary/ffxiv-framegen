#pragma once

#include <windows.h>
#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <string>

namespace ffxiv_framegen
{
	// A device independent of the process-wide singleton that ReShade and
	// dlss5-bridge share. ReShade never sees it.
	HRESULT create_private_d3d12_device(
		IDXGIAdapter *adapter, Microsoft::WRL::ComPtr<ID3D12Device> &device, std::string &error);

	// The process-wide singleton device for the adapter, with ReShade's proxy
	// removed: the object dlss5-bridge opens its NGX session on by default. (It
	// keeps the proxy with unwrap=0, ReShade as d3d12.dll, or one RenoDX build.)
	HRESULT get_shared_d3d12_device(
		IDXGIAdapter *adapter, Microsoft::WRL::ComPtr<ID3D12Device> &device, std::string &error);
}
