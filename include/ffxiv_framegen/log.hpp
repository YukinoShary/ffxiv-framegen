#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace ffxiv_framegen
{
	enum class LogLevel
	{
		error = 1,
		warning = 2,
		info = 3,
		debug = 4,
	};

	using LogMirror = void (*)(LogLevel level, const char *message);

	void open_log(const std::filesystem::path &path);
	void close_log();
	void set_log_mirror(LogMirror mirror);
	void log_info(std::string_view message);
	void log_warn(std::string_view message);
	void log_error(std::string_view message);
	void log_debug(std::string_view message);
	std::filesystem::path log_path();
}
