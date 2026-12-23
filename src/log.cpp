#include "ffxiv_framegen/log.hpp"

#include <windows.h>

#include <cstdio>
#include <fstream>
#include <mutex>
#include <string>

namespace ffxiv_framegen
{
	namespace
	{
		std::mutex g_log_mutex;
		std::ofstream g_log_file;
		std::filesystem::path g_log_path;
		LogMirror g_log_mirror = nullptr;

		const char *level_text(LogLevel level)
		{
			switch (level)
			{
			case LogLevel::error:
				return "ERROR";
			case LogLevel::warning:
				return "WARN";
			case LogLevel::debug:
				return "DEBUG";
			default:
				return "INFO";
			}
		}

		void write_line(LogLevel level, std::string_view message)
		{
			std::string line;
			SYSTEMTIME local{};
			GetLocalTime(&local);
			char prefix[96]{};
			std::snprintf(
				prefix, sizeof(prefix), "%04u-%02u-%02u %02u:%02u:%02u.%03u [%lu] %-5s ",
				local.wYear, local.wMonth, local.wDay, local.wHour, local.wMinute, local.wSecond,
				local.wMilliseconds, GetCurrentThreadId(), level_text(level));
			line.append(prefix);
			line.append(message.data(), message.size());
			line.push_back('\n');

			{
				std::lock_guard lock(g_log_mutex);
				if (g_log_file.is_open())
				{
					g_log_file.write(line.data(), static_cast<std::streamsize>(line.size()));
					g_log_file.flush();
				}
				OutputDebugStringA(line.c_str());
			}

			LogMirror mirror = nullptr;
			{
				std::lock_guard lock(g_log_mutex);
				mirror = g_log_mirror;
			}
			if (mirror != nullptr)
			{
				std::string mirror_message(prefix);
				mirror_message.append(message.data(), message.size());
				mirror(level, mirror_message.c_str());
			}
		}
	}

	void open_log(const std::filesystem::path &path)
	{
		std::lock_guard lock(g_log_mutex);
		if (g_log_file.is_open())
			g_log_file.close();
		g_log_path = path;
		const auto parent = path.parent_path();
		if (!parent.empty())
		{
			std::error_code ec;
			std::filesystem::create_directories(parent, ec);
		}
		std::error_code ec;
		const auto size = std::filesystem::file_size(path, ec);
		if (!ec && size > 4u * 1024u * 1024u)
		{
			std::filesystem::path old_path = path;
			old_path += L".old";
			std::filesystem::remove(old_path, ec);
			std::filesystem::rename(path, old_path, ec);
		}
		g_log_file.open(path, std::ios::binary | std::ios::app);
	}

	void close_log()
	{
		std::lock_guard lock(g_log_mutex);
		if (g_log_file.is_open())
		{
			g_log_file.flush();
			g_log_file.close();
		}
	}

	void set_log_mirror(LogMirror mirror)
	{
		std::lock_guard lock(g_log_mutex);
		g_log_mirror = mirror;
	}

	void log_info(std::string_view message)
	{
		write_line(LogLevel::info, message);
	}

	void log_warn(std::string_view message)
	{
		write_line(LogLevel::warning, message);
	}

	void log_error(std::string_view message)
	{
		write_line(LogLevel::error, message);
	}

	void log_debug(std::string_view message)
	{
		write_line(LogLevel::debug, message);
	}

	std::filesystem::path log_path()
	{
		std::lock_guard lock(g_log_mutex);
		return g_log_path;
	}
}
