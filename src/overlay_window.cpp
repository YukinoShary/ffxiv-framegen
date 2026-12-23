#include "ffxiv_framegen/overlay_window.hpp"

namespace ffxiv_framegen
{
	namespace
	{
		// Alt-tabbing back shows the game's own frames for this long, so focus
		// flicker does not turn into popup flicker.
		constexpr ULONGLONG kFocusSettleMs = 250;

		bool game_is_foreground()
		{
			const HWND foreground = GetForegroundWindow();
			DWORD process = 0;
			if (foreground != nullptr)
				GetWindowThreadProcessId(foreground, &process);
			return process == GetCurrentProcessId();
		}

		bool client_rect_on_screen(HWND window, RECT &out)
		{
			POINT origin{};
			if (!GetClientRect(window, &out) || !ClientToScreen(window, &origin))
				return false;
			OffsetRect(&out, origin.x, origin.y);
			return out.right > out.left && out.bottom > out.top;
		}
	}

	bool OverlayWindow::create(HWND game, std::string &error)
	{
		destroy();
		if (GetWindowThreadProcessId(game, nullptr) != GetCurrentThreadId())
		{
			// An owned popup on another thread would join the two threads' input
			// queues, so a stall in one would freeze the other.
			error = "the game presents from a thread that does not own its window";
			return false;
		}
		RECT rect{};
		if (!client_rect_on_screen(game, rect))
		{
			error = "the game window has no client area";
			return false;
		}
		// STATIC is a system class: no window procedure of ours can outlive the
		// add-on, and without SS_NOTIFY it answers hit tests with HTTRANSPARENT.
		// Not WS_EX_LAYERED: that would rule out independent flip and VRR.
		window_ = CreateWindowExW(
			WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT, L"STATIC", L"", WS_POPUP,
			rect.left, rect.top, rect.right - rect.left, rect.bottom - rect.top, game, nullptr,
			nullptr, nullptr);
		if (window_ == nullptr)
		{
			error = "CreateWindowEx failed: " + std::to_string(GetLastError());
			return false;
		}
		if (SendMessageW(window_, WM_NCHITTEST, 0, MAKELPARAM(rect.left, rect.top)) != HTTRANSPARENT)
		{
			error = "the popup window would intercept the mouse";
			destroy();
			return false;
		}
		game_ = game;
		rect_ = rect;
		return true;
	}

	HRESULT OverlayWindow::create_swapchain(
		IDXGIFactory2 *factory, IUnknown *queue, DXGI_SWAP_CHAIN_DESC1 desc,
		Microsoft::WRL::ComPtr<IDXGISwapChain1> &swapchain)
	{
		desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
		const HRESULT hr =
			factory->CreateSwapChainForHwnd(queue, window_, &desc, nullptr, nullptr, &swapchain);
		if (SUCCEEDED(hr))
			factory->MakeWindowAssociation(
				window_, DXGI_MWA_NO_WINDOW_CHANGES | DXGI_MWA_NO_ALT_ENTER);
		return hr;
	}

	void OverlayWindow::update(bool ready)
	{
		if (!alive())
		{
			visible_ = false;
			return;
		}
		RECT rect{};
		const bool eligible = ready && IsWindowVisible(game_) && !IsIconic(game_) &&
		                      game_is_foreground() && client_rect_on_screen(game_, rect);
		if (!eligible)
		{
			eligible_since_ = 0;
			hide();
			return;
		}
		const ULONGLONG now = GetTickCount64();
		if (eligible_since_ == 0)
			eligible_since_ = now;
		if (!visible_ && now - eligible_since_ < kFocusSettleMs)
			return;
		if (visible_ && EqualRect(&rect, &rect_))
			return;
		const UINT flags = SWP_NOACTIVATE | SWP_NOOWNERZORDER |
		                   (visible_ ? SWP_NOZORDER : SWP_SHOWWINDOW);
		if (SetWindowPos(window_, HWND_TOP, rect.left, rect.top, rect.right - rect.left,
		                 rect.bottom - rect.top, flags))
		{
			rect_ = rect;
			visible_ = true;
		}
	}

	void OverlayWindow::hide()
	{
		if (visible_ && window_ != nullptr)
			ShowWindowAsync(window_, SW_HIDE);
		visible_ = false;
	}

	void OverlayWindow::destroy()
	{
		if (window_ != nullptr && IsWindow(window_))
		{
			// DestroyWindow only works on the owning thread; elsewhere, WM_CLOSE
			// makes the default procedure destroy it there.
			if (GetWindowThreadProcessId(window_, nullptr) == GetCurrentThreadId())
				DestroyWindow(window_);
			else
			{
				ShowWindowAsync(window_, SW_HIDE);
				PostMessageW(window_, WM_CLOSE, 0, 0);
			}
		}
		window_ = nullptr;
		visible_ = false;
		eligible_since_ = 0;
	}
}
