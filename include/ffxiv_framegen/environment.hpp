#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "ffxiv_framegen/config.hpp"

namespace ffxiv_framegen
{
	struct ModulePresence
	{
		bool renodx_dlss5 = false;
		bool dlss5_bridge = false;
		bool lightwarden = false;
		bool sodium_nr = false;
		bool sodium_dlssg = false;
		bool sodium_streamline_host = false;
		bool streamline_interposer = false;
		bool nvngx_dlssg = false;
		bool nvngx_dlss = false;
		bool reshade = false;
	};

	struct MarkerInfo
	{
		bool exists = false;
		bool enabled = false;
		std::string value;
	};

	struct RuntimeFile
	{
		std::string name;
		bool exists = false;
		std::uint64_t size = 0;
		std::string version;
	};

	struct RuntimeCheck
	{
		std::filesystem::path directory;
		bool inspected = false;
		bool complete = false;
		std::vector<RuntimeFile> files;
		std::vector<std::string> missing;
	};

	struct Environment
	{
		std::filesystem::path executable;
		std::filesystem::path game_dir;
		std::filesystem::path addon_dir;
		std::filesystem::path config_path;
		std::filesystem::path log_path;
		std::filesystem::path runtime_dir;
		bool is_ffxiv = false;
		std::string executable_version;
		std::string reshade_version;
		std::string output_dir_note;

		ModulePresence modules;
		MarkerInfo lightwarden_hdr_marker;
		MarkerInfo lightwarden_dlss_marker;
		RuntimeCheck private_runtime;
		RuntimeCheck game_runtime;
	};

	Environment build_environment(void *addon_module, const Config &config);
	void refresh_environment(Environment &environment, const Config &config);
	std::filesystem::path module_path(void *module);
	std::string file_version_string(const std::filesystem::path &path);
	ModulePresence detect_modules();
	MarkerInfo detect_marker(const std::filesystem::path &directory, const wchar_t *name);
	RuntimeCheck inspect_runtime(const std::filesystem::path &directory);
	std::vector<std::string> environment_summary(const Environment &environment);
}
