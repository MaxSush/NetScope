
#include "Logger.h"
#include <spdlog/sinks/stdout_color_sinks.h>

#include <algorithm>
#include <cctype>

namespace netscope
{
	void Logger::Initialize()
	{
		auto logger = spdlog::stderr_color_mt("netscope");
		logger->set_pattern("[%H:%M:%S] [%^%l%$] %v");

#ifndef NDEBUG
		logger->set_level(spdlog::level::trace);
#else
		logger->set_level(spdlog::level::info);
#endif // !NDEBUG

		spdlog::set_default_logger(logger);
	}

	void Logger::SetLevel(const std::string& level)
	{
		std::string lower = level;
		std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c)
			{
				return static_cast<char>(std::tolower(c));
			});

		spdlog::level::level_enum parsed;
		if (lower == "trace") parsed = spdlog::level::trace;
		else if (lower == "debug") parsed = spdlog::level::debug;
		else if (lower == "info") parsed = spdlog::level::info;
		else if (lower == "warn" || lower == "warning") parsed = spdlog::level::warn;
		else if (lower == "err" || lower == "error") parsed = spdlog::level::err;
		else if (lower == "critical") parsed = spdlog::level::critical;
		else if (lower == "off") parsed = spdlog::level::off;
		else
		{
			spdlog::warn("Unknown log_level '{}'; keeping current log level", level);
			return;
		}

		spdlog::set_level(parsed);
	}
}
