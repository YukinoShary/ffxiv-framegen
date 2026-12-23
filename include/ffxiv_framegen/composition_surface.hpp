#pragma once

#include <windows.h>
#include <dcomp.h>

#include "ffxiv_framegen/display_surface.hpp"

namespace ffxiv_framegen
{
	// A DirectComposition visual bound to the game's own window. Windows always
	// composes it above whatever the window presents, so there is no second
	// window: no focus, z-order, mouse or window tracking to handle.
	class CompositionSurface final : public DisplaySurface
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
		bool alive() const override { return target_ && IsWindow(game_) != FALSE; }

	private:
		HWND game_ = nullptr;
		SIZE content_{};
		SIZE client_{};
		bool visible_ = false;
		Microsoft::WRL::ComPtr<IDCompositionDevice> device_;
		Microsoft::WRL::ComPtr<IDCompositionTarget> target_;
		Microsoft::WRL::ComPtr<IDCompositionVisual> visual_;
	};
}
