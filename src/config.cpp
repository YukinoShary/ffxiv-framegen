#include "ffxiv_framegen/config.hpp"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>

namespace ffxiv_framegen
{
	namespace
	{
		std::string trim(std::string_view input)
		{
			size_t begin = 0;
			size_t end = input.size();
			while (begin < end && std::isspace(static_cast<unsigned char>(input[begin])))
				++begin;
			while (end > begin && std::isspace(static_cast<unsigned char>(input[end - 1])))
				--end;
			return std::string(input.substr(begin, end - begin));
		}

		std::string lower(std::string value)
		{
			std::transform(
				value.begin(), value.end(), value.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return value;
		}

		bool directory_writable(const std::filesystem::path &directory)
		{
			std::error_code ec;
			std::filesystem::create_directories(directory, ec);
			if (ec)
				return false;
			const auto probe = directory / L"FFXIVFrameGen.write-test.tmp";
			{
				std::ofstream output(probe, std::ios::binary | std::ios::trunc);
				if (!output.is_open())
					return false;
			}
			std::filesystem::remove(probe, ec);
			return true;
		}

		std::filesystem::path local_app_data()
		{
			wchar_t buffer[32768]{};
			const DWORD length =
				GetEnvironmentVariableW(L"LOCALAPPDATA", buffer, static_cast<DWORD>(std::size(buffer)));
			if (length > 0 && length < std::size(buffer))
				return std::filesystem::path(buffer) / L"FFXIVFrameGen";
			return std::filesystem::path(L"FFXIVFrameGen");
		}
	}

	bool parse_bool(std::string_view value, bool &out)
	{
		const std::string normalized = lower(trim(value));
		if (normalized == "1" || normalized == "true" || normalized == "yes" ||
		    normalized == "on")
		{
			out = true;
			return true;
		}
		if (normalized == "0" || normalized == "false" || normalized == "no" ||
		    normalized == "off")
		{
			out = false;
			return true;
		}
		return false;
	}

	bool config_exists(const std::filesystem::path &path)
	{
		std::error_code ec;
		return std::filesystem::is_regular_file(path, ec);
	}

	bool load_config(const std::filesystem::path &path, Config &out, std::string &error)
	{
		std::ifstream input(path, std::ios::binary);
		if (!input.is_open())
		{
			error = "Unable to open config file: " + path.string();
			return false;
		}

		std::string section;
		std::string line;
		size_t line_number = 0;
		bool ok = true;
		while (std::getline(input, line))
		{
			++line_number;
			if (!line.empty() && line.back() == '\r')
				line.pop_back();
			const std::string stripped = trim(line);
			if (stripped.empty() || stripped[0] == '#' || stripped[0] == ';')
				continue;
			if (stripped.front() == '[' && stripped.back() == ']')
			{
				section = lower(trim(std::string_view(stripped).substr(1, stripped.size() - 2)));
				continue;
			}
			const size_t separator = stripped.find('=');
			if (separator == std::string::npos)
			{
				error += "Invalid line " + std::to_string(line_number) + ": " + stripped + "\n";
				ok = false;
				continue;
			}
			const std::string key = lower(trim(std::string_view(stripped).substr(0, separator)));
			const std::string value = trim(std::string_view(stripped).substr(separator + 1));
			const std::string full_key = section + "." + key;

			bool boolean = false;
			if (full_key == "general.frame_generation_enabled" ||
			    full_key == "general.enabled")
			{
				if (!parse_bool(value, boolean))
				{
					error += "Invalid boolean for " + full_key + " at line " +
					         std::to_string(line_number) + "\n";
					ok = false;
				}
				else
					out.frame_generation_enabled = boolean;
			}
			else if (full_key == "general.multiplier")
			{
				try
				{
					out.multiplier = std::stoi(value);
				}
				catch (...)
				{
					error += "Invalid multiplier at line " + std::to_string(line_number) + "\n";
					ok = false;
				}
			}
			else if (full_key == "compat.require_renodx_nr")
			{
				if (parse_bool(value, boolean))
					out.require_renodx_nr = boolean;
			}
			else if (full_key == "compat.require_lightwarden")
			{
				if (parse_bool(value, boolean))
					out.require_lightwarden = boolean;
			}
			else if (full_key == "compat.reject_sodium_presenters")
			{
				if (parse_bool(value, boolean))
					out.reject_sodium_presenters = boolean;
			}
			else if (full_key == "dev.probe_shared_textures")
			{
				if (parse_bool(value, boolean))
					out.probe_shared_textures = boolean;
			}
			else if (full_key == "dev.allow_non_ffxiv_process")
			{
				if (parse_bool(value, boolean))
					out.allow_non_ffxiv_process = boolean;
			}
			else if (full_key == "dev.own_presentation")
			{
				if (parse_bool(value, boolean))
					out.own_presentation = boolean;
			}
			else if (full_key == "dev.synthetic_dlssg_inputs")
			{
				if (parse_bool(value, boolean))
					out.synthetic_dlssg_inputs = boolean;
			}
			else if (full_key == "dev.inprocess_ngx_probe")
			{
				if (parse_bool(value, boolean))
					out.inprocess_ngx_probe = boolean;
			}
			else if (full_key == "dev.external_worker")
			{
				if (parse_bool(value, boolean))
					out.external_worker = boolean;
			}
			else if (full_key == "dev.overlay_only")
			{
				if (parse_bool(value, boolean))
					out.overlay_only = boolean;
			}
			else if (full_key == "dev.display")
			{
				const std::string display = lower(value);
				if (display == "composition" || display == "popup")
					out.display =
						display == "popup" ? DisplayMode::popup : DisplayMode::composition;
				else
				{
					error += "display must be composition or popup at line " +
					         std::to_string(line_number) + "\n";
					ok = false;
				}
			}
			else if (full_key == "dev.ngx_session")
			{
				const std::string session = lower(value);
				if (session == "bridge" || session == "own")
					out.ngx_session =
						session == "own" ? NgxSession::own : NgxSession::bridge;
				else
				{
					error += "ngx_session must be bridge or own at line " +
					         std::to_string(line_number) + "\n";
					ok = false;
				}
			}
			else if (full_key == "paths.runtime_dir")
			{
				if (!value.empty())
					out.runtime_dir = std::filesystem::path(value);
			}
			else if (full_key == "logging.write_log_file")
			{
				if (parse_bool(value, boolean))
					out.write_log_file = boolean;
			}
			else if (full_key == "logging.mirror_log_to_reshade")
			{
				if (parse_bool(value, boolean))
					out.mirror_log_to_reshade = boolean;
			}
		}

		if (out.multiplier != 2)
		{
			error += "multiplier must be 2 in this build; using 2\n";
			out.multiplier = 2;
			ok = false;
		}
		return ok;
	}

	bool write_default_config(const std::filesystem::path &path, const Config &config, std::string &error)
	{
		std::error_code ec;
		if (!path.parent_path().empty())
			std::filesystem::create_directories(path.parent_path(), ec);
		std::ofstream output(path, std::ios::binary | std::ios::trunc);
		if (!output.is_open())
		{
			error = "Unable to create config file: " + path.string();
			return false;
		}
		output << "# FFXIV Frame Generation\n"
		       << "# DLSS-G 2x, in-process. Requires the bridge fork for depth/MV.\n"
		       << "# The camera comes from the game's Render.Camera with Lightwarden fallback.\n"
		       << "\n"
		       << "[general]\n"
		       << "# Enable DLSS-G 2x generation, shown on top of the game (see dev.display).\n"
		       << "frame_generation_enabled=" << (config.frame_generation_enabled ? 1 : 0) << "\n"
		       << "multiplier=" << config.multiplier << "\n"
		       << "\n"
		       << "[compat]\n"
		       << "# Require the named add-on/module before frame generation may start.\n"
		       << "require_renodx_nr=" << (config.require_renodx_nr ? 1 : 0) << "\n"
		       << "require_lightwarden=" << (config.require_lightwarden ? 1 : 0) << "\n"
		       << "# Refuse to load a second frame-generation presenter.\n"
		       << "reject_sodium_presenters=" << (config.reject_sodium_presenters ? 1 : 0) << "\n"
		       << "\n"
		       << "[paths]\n"
		       << "# Relative paths resolve against the add-on directory.\n"
		       << "runtime_dir=" << config.runtime_dir.string() << "\n"
		       << "\n"
		       << "[dev]\n"
		       << "# Test the display path alone: no DLSS-G, real frames only.\n"
		       << "overlay_only=" << (config.overlay_only ? 1 : 0) << "\n"
		       << "# composition: DirectComposition layer on the game window. popup: separate window.\n"
		       << "display=" << (config.display == DisplayMode::popup ? "popup" : "composition") << "\n"
		       << "# bridge: join dlss5-bridge's NGX session. own: open a second one (may disturb NR).\n"
		       << "ngx_session=" << (config.ngx_session == NgxSession::own ? "own" : "bridge") << "\n"
		       << "# Superseded routes, kept for comparison only: worker process, swapchain takeover.\n"
		       << "external_worker=" << (config.external_worker ? 1 : 0) << "\n"
		       << "# Phase-1 diagnostics. Keep off for normal play.\n"
		       << "probe_shared_textures=" << (config.probe_shared_textures ? 1 : 0) << "\n"
		       << "# Experimental: own the DXGI swapchain and present via D3D12.\n"
		       << "own_presentation=" << (config.own_presentation ? 1 : 0) << "\n"
		       << "# Developer test host only: feed synthetic depth/MV/camera to DLSS-G.\n"
		       << "synthetic_dlssg_inputs=" << (config.synthetic_dlssg_inputs ? 1 : 0) << "\n"
		       << "# Early in-process private Streamline DLSS-G init probe (no presentation).\n"
		       << "inprocess_ngx_probe=" << (config.inprocess_ngx_probe ? 1 : 0) << "\n"
		       << "# Allow add-on diagnostics under a non-ffxiv_dx11 executable.\n"
		       << "allow_non_ffxiv_process=" << (config.allow_non_ffxiv_process ? 1 : 0) << "\n"
		       << "\n"
		       << "[logging]\n"
		       << "write_log_file=" << (config.write_log_file ? 1 : 0) << "\n"
		       << "mirror_log_to_reshade=" << (config.mirror_log_to_reshade ? 1 : 0) << "\n";
		if (!output.good())
		{
			error = "Unable to write config file: " + path.string();
			return false;
		}
		return true;
	}

	std::filesystem::path choose_config_path(const std::filesystem::path &addon_dir)
	{
		const auto preferred = addon_dir / L"FFXIVFrameGen.ini";
		std::error_code ec;
		if (std::filesystem::is_regular_file(preferred, ec))
			return preferred;
		if (directory_writable(addon_dir))
			return preferred;
		return local_app_data() / L"FFXIVFrameGen.ini";
	}

	std::filesystem::path choose_log_path(const std::filesystem::path &addon_dir)
	{
		if (directory_writable(addon_dir))
			return addon_dir / L"FFXIVFrameGen.log";
		return local_app_data() / L"FFXIVFrameGen.log";
	}
}
