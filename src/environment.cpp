#include "ffxiv_framegen/environment.hpp"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cwctype>
#include <fstream>
#include <iterator>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace ffxiv_framegen
{
	namespace
	{
		std::wstring lower_wide(std::wstring value)
		{
			std::transform(
				value.begin(), value.end(), value.begin(),
				[](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
			return value;
		}

		std::string lower_narrow(std::string value)
		{
			std::transform(
				value.begin(), value.end(), value.begin(),
				[](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return value;
		}

		bool module_loaded(const wchar_t *name)
		{
			return name != nullptr && GetModuleHandleW(name) != nullptr;
		}

		std::string version_of(const std::filesystem::path &path)
		{
			const std::wstring wide = path.wstring();
			DWORD ignored = 0;
			const DWORD bytes = GetFileVersionInfoSizeW(wide.c_str(), &ignored);
			if (bytes == 0)
				return "no version resource";
			std::vector<std::uint8_t> buffer(bytes);
			if (!GetFileVersionInfoW(wide.c_str(), 0, bytes, buffer.data()))
				return "unreadable version";
			VS_FIXEDFILEINFO *info = nullptr;
			UINT info_size = 0;
			if (!VerQueryValueW(
					buffer.data(), L"\\", reinterpret_cast<void **>(&info), &info_size) ||
			    info == nullptr)
				return "no fixed version";
			std::ostringstream text;
			text << HIWORD(info->dwFileVersionMS) << '.' << LOWORD(info->dwFileVersionMS) << '.'
			     << HIWORD(info->dwFileVersionLS) << '.' << LOWORD(info->dwFileVersionLS);
			return text.str();
		}

		RuntimeFile inspect_file(const std::filesystem::path &directory, const char *name)
		{
			RuntimeFile file;
			file.name = name;
			const std::filesystem::path path = directory / std::filesystem::path(name);
			std::error_code ec;
			file.exists = std::filesystem::is_regular_file(path, ec);
			if (file.exists)
			{
				file.size = std::filesystem::file_size(path, ec);
				file.version = version_of(path);
			}
			return file;
		}
	}

	std::filesystem::path module_path(void *module)
	{
		std::vector<wchar_t> buffer(1024);
		for (;;)
		{
			const DWORD length =
				GetModuleFileNameW(static_cast<HMODULE>(module), buffer.data(),
				                   static_cast<DWORD>(buffer.size()));
			if (length == 0)
				return {};
			if (length + 1 < buffer.size())
				return std::filesystem::path(std::wstring(buffer.data(), length));
			buffer.resize(buffer.size() * 2);
		}
	}

	std::string file_version_string(const std::filesystem::path &path)
	{
		return version_of(path);
	}

	ModulePresence detect_modules()
	{
		ModulePresence modules;
		modules.renodx_dlss5 = module_loaded(L"renodx-dlss5.addon64");
		modules.dlss5_bridge = module_loaded(L"dlss5-bridge.addon64");
		modules.lightwarden = module_loaded(L"Lightwarden.addon64");
		modules.sodium_nr = module_loaded(L"SodiumNR.dll");
		modules.sodium_dlssg = module_loaded(L"SodiumDlssg.dll");
		modules.sodium_streamline_host = module_loaded(L"SodiumStreamlineHost.dll");
		modules.streamline_interposer = module_loaded(L"sl.interposer.dll");
		modules.nvngx_dlssg = module_loaded(L"nvngx_dlssg.dll");
		modules.nvngx_dlss = module_loaded(L"nvngx_dlss.dll");
		modules.reshade = module_loaded(L"dxgi.dll");
		return modules;
	}

	MarkerInfo detect_marker(const std::filesystem::path &directory, const wchar_t *name)
	{
		MarkerInfo marker;
		if (name == nullptr)
			return marker;
		const std::filesystem::path path = directory / name;
		std::error_code ec;
		if (!std::filesystem::is_regular_file(path, ec))
			return marker;
		marker.exists = true;
		std::ifstream input(path, std::ios::binary);
		std::string token;
		if (input.is_open())
			input >> token;
		marker.value = token;
		const std::string normalized = lower_narrow(token);
		marker.enabled = !(normalized == "0" || normalized == "off" || normalized == "false" ||
		                   normalized == "no" || normalized == "tripped");
		return marker;
	}

	RuntimeCheck inspect_runtime(const std::filesystem::path &directory)
	{
		RuntimeCheck check;
		check.directory = directory;
		check.inspected = true;
		static constexpr const char *kRequired[] = {
			"sl.interposer.dll",
			"sl.common.dll",
			"sl.reflex.dll",
			"sl.pcl.dll",
			"sl.dlss_g.dll",
			"nvngx_dlssg.dll",
		};
		for (const char *name : kRequired)
		{
			RuntimeFile file = inspect_file(directory, name);
			if (!file.exists)
				check.missing.push_back(name);
			check.files.push_back(std::move(file));
		}
		check.complete = check.missing.empty();
		return check;
	}

	Environment build_environment(void *addon_module, const Config &config)
	{
		Environment environment;
		environment.executable = module_path(nullptr);
		environment.game_dir = environment.executable.parent_path();
		environment.addon_dir = module_path(addon_module).parent_path();
		environment.is_ffxiv =
			lower_wide(environment.executable.filename().wstring()) == L"ffxiv_dx11.exe";
		environment.executable_version = version_of(environment.executable);
		environment.config_path = choose_config_path(environment.addon_dir);
		environment.log_path = choose_log_path(environment.addon_dir);
		if (config.runtime_dir.is_absolute())
			environment.runtime_dir = config.runtime_dir;
		else
			environment.runtime_dir = environment.addon_dir / config.runtime_dir;

		const auto reshade_dll = environment.game_dir / L"dxgi.dll";
		environment.reshade_version = version_of(reshade_dll);
		if (environment.log_path.parent_path() != environment.addon_dir)
			environment.output_dir_note =
				"Add-on directory is not writable; configuration/log use LOCALAPPDATA.";

		refresh_environment(environment, config);
		return environment;
	}

	void refresh_environment(Environment &environment, const Config &config)
	{
		environment.modules = detect_modules();
		environment.lightwarden_hdr_marker =
			detect_marker(environment.game_dir, L"Lightwarden-backbuffer.txt");
		environment.lightwarden_dlss_marker =
			detect_marker(environment.game_dir, L"Lightwarden-dlss-probe.txt");

		if (config.runtime_dir.is_absolute())
			environment.runtime_dir = config.runtime_dir;
		else
			environment.runtime_dir = environment.addon_dir / config.runtime_dir;
		environment.private_runtime = inspect_runtime(environment.runtime_dir);
		environment.game_runtime = inspect_runtime(environment.game_dir);
	}

	std::vector<std::string> environment_summary(const Environment &environment)
	{
		std::vector<std::string> lines;
		lines.push_back("Executable: " + environment.executable.string());
		lines.push_back("FFXIV process: " + std::string(environment.is_ffxiv ? "yes" : "no"));
		lines.push_back("Executable version: " + environment.executable_version);
		lines.push_back("ReShade dxgi.dll version: " + environment.reshade_version);
		lines.push_back("Add-on directory: " + environment.addon_dir.string());
		lines.push_back("Private runtime directory: " + environment.runtime_dir.string());
		lines.push_back(
			std::string("Private runtime complete: ") +
			(environment.private_runtime.complete ? "yes" : "no"));
		for (const auto &file : environment.private_runtime.files)
		{
			std::ostringstream line;
			line << "  " << file.name << ": ";
			if (file.exists)
				line << file.size << " bytes, version " << file.version;
			else
				line << "MISSING";
			lines.push_back(line.str());
		}
		lines.push_back("Lightwarden module: " +
		                std::string(environment.modules.lightwarden ? "loaded" : "not loaded"));
		lines.push_back(
			"Lightwarden HDR marker: " +
			std::string(environment.lightwarden_hdr_marker.exists
			                ? (environment.lightwarden_hdr_marker.enabled ? "enabled"
			                                                               : "disabled")
			                : "absent"));
		lines.push_back(
			"Lightwarden DLSS marker: " +
			std::string(environment.lightwarden_dlss_marker.exists
			                ? (environment.lightwarden_dlss_marker.enabled ? "enabled"
			                                                                : "disabled")
			                : "absent"));
		lines.push_back(
			"RenoDX DLSS5 NR add-on: " +
			std::string(environment.modules.renodx_dlss5 ? "loaded" : "not loaded"));
		lines.push_back(
			"dlss5-bridge add-on: " +
			std::string(environment.modules.dlss5_bridge ? "loaded" : "not loaded"));
		lines.push_back(
			"SodiumNR: " + std::string(environment.modules.sodium_nr ? "loaded" : "not loaded"));
		lines.push_back(
			"SodiumDlssg: " +
			std::string(environment.modules.sodium_dlssg ? "loaded" : "not loaded"));
		lines.push_back(
			"SodiumStreamlineHost: " +
			std::string(environment.modules.sodium_streamline_host ? "loaded" : "not loaded"));
		lines.push_back(
			"Streamline interposer already loaded: " +
			std::string(environment.modules.streamline_interposer ? "yes" : "no"));
		lines.push_back(
			"nvngx_dlssg loaded: " +
			std::string(environment.modules.nvngx_dlssg ? "yes" : "no"));
		lines.push_back(
			"nvngx_dlss loaded: " +
			std::string(environment.modules.nvngx_dlss ? "yes" : "no"));
		return lines;
	}
}
