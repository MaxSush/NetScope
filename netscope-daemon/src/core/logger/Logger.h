#pragma once

#include <spdlog/spdlog.h>
#include <cstddef>
#include <string>

namespace netscope
{
	class Logger
	{
	public:
		static void Initialize();
		static void Configure(
			const std::string& logFilePath,
			size_t maxSizeMb,
			size_t maxFiles,
			const std::string& logLevel,
			bool quietConsole = false);
		static void SetLevel(const std::string& level);
		static void Shutdown();
	private:
	};
}

#define LOG_TRACE(...) spdlog::trace(__VA_ARGS__)
#define LOG_DEBUG(...) spdlog::debug(__VA_ARGS__)
#define LOG_INFO(...)  spdlog::info(__VA_ARGS__)
#define LOG_WARN(...)  spdlog::warn(__VA_ARGS__)
#define LOG_ERROR(...) spdlog::error(__VA_ARGS__)
#define LOG_CRITICAL(...) spdlog::critical(__VA_ARGS__)