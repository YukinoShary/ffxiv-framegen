#include "ffxiv_framegen/composition_surface.hpp"

#include <cstdio>

#include "ffxiv_framegen/log.hpp"

namespace ffxiv_framegen
{
	namespace
	{
		std::string failure(const char *what, HRESULT hr)
		{
			char text[128]{};
			std::snprintf(text, sizeof(text), "%s failed 0x%08X", what, static_cast<unsigned>(hr));
			return text;
		}
	}

	bool CompositionSurface::create(HWND game, std::string &error)
	{
		destroy();
		game_ = game;
		// No rendering device: the only content is our own swapchain.
		HRESULT hr = DCompositionCreateDevice(nullptr, IID_PPV_ARGS(&device_));
		if (FAILED(hr))
		{
			error = failure("DCompositionCreateDevice", hr);
			return false;
		}
		// Topmost, so child windows of the game cannot clip it. A window has
		// only one such layer; this fails if another overlay already owns it.
		hr = device_->CreateTargetForHwnd(game, TRUE, &target_);
		if (FAILED(hr))
		{
			error = failure("CreateTargetForHwnd", hr) +
			        " (another overlay may own the window's composition layer; try display=popup)";
			destroy();
			return false;
		}
		hr = device_->CreateVisual(&visual_);
		if (FAILED(hr))
		{
			error = failure("CreateVisual", hr);
			destroy();
			return false;
		}
		return true;
	}

	HRESULT CompositionSurface::create_swapchain(
		IDXGIFactory2 *factory, IUnknown *queue, DXGI_SWAP_CHAIN_DESC1 desc,
		Microsoft::WRL::ComPtr<IDXGISwapChain1> &swapchain)
	{
		// The documented swap effect for composition swapchains.
		desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
		HRESULT hr = factory->CreateSwapChainForComposition(queue, &desc, nullptr, &swapchain);
		if (SUCCEEDED(hr))
			hr = visual_->SetContent(swapchain.Get());
		content_ = {static_cast<LONG>(desc.Width), static_cast<LONG>(desc.Height)};
		return hr;
	}

	void CompositionSurface::update(bool ready)
	{
		RECT rect{};
		if (!ready || !alive() || IsIconic(game_) || !GetClientRect(game_, &rect) ||
		    rect.right <= 0 || rect.bottom <= 0)
		{
			hide();
			return;
		}
		const bool resized = rect.right != client_.cx || rect.bottom != client_.cy;
		if (visible_ && !resized)
			return;
		HRESULT hr = S_OK;
		if (resized)
		{
			// Normally identity. DXGI stretches the game's frame the same way
			// when the window and the back buffer differ in size.
			const D2D_MATRIX_3X2_F scale = {{{
				static_cast<float>(rect.right) / static_cast<float>(content_.cx), 0.0f, 0.0f,
				static_cast<float>(rect.bottom) / static_cast<float>(content_.cy), 0.0f, 0.0f}}};
			hr = visual_->SetTransform(scale);
			if (SUCCEEDED(hr))
				hr = visual_->SetBitmapInterpolationMode(
					rect.right == content_.cx && rect.bottom == content_.cy
						? DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR
						: DCOMPOSITION_BITMAP_INTERPOLATION_MODE_LINEAR);
		}
		if (SUCCEEDED(hr))
			hr = target_->SetRoot(visual_.Get());
		if (SUCCEEDED(hr))
			hr = device_->Commit();
		if (FAILED(hr))
		{
			static bool logged = false;
			if (!logged)
				log_error("In-process FG: " + failure("DirectComposition update", hr));
			logged = true;
			hide();
			return;
		}
		client_ = {rect.right, rect.bottom};
		visible_ = true;
	}

	void CompositionSurface::hide()
	{
		if (visible_ && target_)
		{
			target_->SetRoot(nullptr);
			device_->Commit();
		}
		visible_ = false;
		client_ = {};
	}

	void CompositionSurface::destroy()
	{
		hide();
		// Releasing the target frees the window's layer for the next session.
		visual_.Reset();
		target_.Reset();
		if (device_)
			device_->Commit();
		device_.Reset();
	}
}
