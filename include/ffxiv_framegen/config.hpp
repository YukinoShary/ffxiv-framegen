#pragma once

#include <filesystem>
#include <string>

namespace ffxiv_framegen
{
	// Which NGX session DLSS-G is created on (in-process route).
	enum class NgxSession
	{
		bridge, // join the session dlss5-bridge opened
		own,    // open a second one; may disturb RenoDX NR
	};

	// How the presenter's swapchain is placed over the game (in-process route).
	enum class DisplayMode
	{
		composition, // DirectComposition layer on the game's own window
		popup,       // separate click-through window
	};

	struct Config
	{
		// Master switch for DLSS-G 2x frame generation.
		bool frame_generation_enabled = false;
		int multiplier = 2;

		// Compatibility expectations.
		bool require_renodx_nr = false;
		bool require_lightwarden = false;
		bool reject_sodium_presenters = true;

		// Development / validation.
		bool probe_shared_textures = false;
		bool allow_non_ffxiv_process = false;
		bool own_presentation = false;
		bool synthetic_dlssg_inputs = false;
		bool inprocess_ngx_probe = false;
		bool external_worker = false;
		bool overlay_only = false;
		DisplayMode display = DisplayMode::composition;
		NgxSession ngx_session = NgxSession::bridge;

		// Paths (relative paths resolve against the add-on directory).
		std::filesystem::path runtime_dir = L"runtime";

		// Logging.
		bool write_log_file = true;
		bool mirror_log_to_reshade = true;
	};

	bool config_exists(const std::filesystem::path &path);
	bool load_config(const std::filesystem::path &path, Config &out, std::string &error);
	bool write_default_config(const std::filesystem::path &path, const Config &config, std::string &error);
	std::filesystem::path choose_config_path(const std::filesystem::path &addon_dir);
	std::filesystem::path choose_log_path(const std::filesystem::path &addon_dir);
	bool parse_bool(std::string_view value, bool &out);
}
