#pragma once

#include <windows.h>

#include <string>

#include "ffxiv_framegen/display_surface.hpp"

namespace ffxiv_framegen
{
	// A borderless popup, owned by the game window, that never activates and
	// lets every mouse message through to the game. All methods must run on the
	// game window's thread; ownership is what keeps it directly above the game.
	class OverlayWindow final : public DisplaySurface
	{
	public:
		bool create(HWND game, std::string &error) override;
		HRESULT create_swapchain(
			IDXGIFactory2 *factory, IUnknown *queue, DXGI_SWAP_CHAIN_DESC1 desc,
			Microsoft::WRL::ComPtr<IDXGISwapChain1> &swapchain) override;
		void update(bool ready) override;
		void hide() override;
		void destroy() override;
		bool visible() const override { return visible_; }
		bool alive() const override { return window_ != nullptr && IsWindow(window_) != FALSE; }

	private:
		HWND game_ = nullptr;
		HWND window_ = nullptr;
		RECT rect_{};
		bool visible_ = false;
		ULONGLONG eligible_since_ = 0;
	};
}
