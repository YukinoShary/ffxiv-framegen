#pragma once

#include <windows.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <string>

namespace ffxiv_framegen
{
	// Where the presenter's swapchain appears over the game. All methods run on
	// the game's render thread; only the swapchain is used by the presenter.
	class DisplaySurface
	{
	public:
		virtual ~DisplaySurface() = default;

		virtual bool create(HWND game, std::string &error) = 0;
		// Fills in the swap effect. `queue` is the D3D12 present queue.
		virtual HRESULT create_swapchain(
			IDXGIFactory2 *factory, IUnknown *queue, DXGI_SWAP_CHAIN_DESC1 desc,
			Microsoft::WRL::ComPtr<IDXGISwapChain1> &swapchain) = 0;
		// Shows, hides and fits the surface to the game's client area.
		// `ready`: the swapchain already holds valid frames.
		virtual void update(bool ready) = 0;
		virtual void hide() = 0;
		// Call after the presenter stopped and released its swapchain.
		virtual void destroy() = 0;
		virtual bool visible() const = 0;
		virtual bool alive() const = 0;
	};
}
