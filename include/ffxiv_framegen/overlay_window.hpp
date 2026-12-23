#pragma once

#include <windows.h>

#include <string>

namespace ffxiv_framegen
{
	// A borderless popup, owned by the game window, that never activates and
	// lets every mouse message through to the game. All methods must run on the
	// game window's thread; ownership is what keeps it directly above the game.
	class OverlayWindow
	{
	public:
		bool create(HWND game, std::string &error);
		// Shows, hides and moves the popup to follow the game's client area.
		// `ready`: the popup's swapchain already holds valid frames.
		void update(bool ready);
		void hide();
		void destroy();

		HWND handle() const { return window_; }
		bool visible() const { return visible_; }
		bool alive() const { return window_ != nullptr && IsWindow(window_) != FALSE; }

	private:
		HWND game_ = nullptr;
		HWND window_ = nullptr;
		RECT rect_{};
		bool visible_ = false;
		ULONGLONG eligible_since_ = 0;
	};
}
