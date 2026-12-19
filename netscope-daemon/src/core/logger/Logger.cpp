#include "Logger.h"
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>

namespace
{
	constexpr const char* kConsolePattern = "[%Y-%m-%d %H:%M:%S][%^%l%$]%v";
	constexpr const char* kFilePattern = "[%Y-%m-%d %H:%M:%S][%l]%v";

	bool g_quietConsole = false;
	spdlog::sink_ptr g_consoleSink;
	spdlog::sink_ptr g_fileSink;

	std::optional<spdlog::level::level_enum> ParseLogLevel(const std::string& level)
	{
		std::string lower = level;
		std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c)
			{
				return static_cast<char>(std::tolower(c));
			});

		if (lower == "trace") return spdlog::level::trace;
		if (lower == "debug") return spdlog::level::debug;
		if (lower == "info") return spdlog::level::info;
		if (lower == "warn" || lower == "warning") return spdlog::level::warn;
		if (lower == "err" || lower == "error") return spdlog::level::err;
		if (lower == "critical") return spdlog::level::critical;
		if (lower == "off") return spdlog::level::off;
		return std::nullopt;
	}
}

namespace netscope
{
	void Logger::Initialize()
	{
		spdlog::drop("netscope");
		auto logger = spdlog::stderr_color_mt("netscope");
		logger->set_pattern(kConsolePattern);

#ifndef NDEBUG
		logger->set_level(spdlog::level::trace);
#else
		logger->set_level(spdlog::level::info);
#endif // !NDEBUG

		g_quietConsole = false;
		g_consoleSink = logger->sinks().empty() ? nullptr : logger->sinks().front();
		g_fileSink.reset();

		spdlog::set_default_logger(logger);
	}

	void Logger::Configure(
		const std::string& logFilePath,
		size_t maxSizeMb,
		size_t maxFiles,
		const std::string& logLevel,
		bool quietConsole)
	{
		auto parsed = ParseLogLevel(logLevel);
		const spdlog::level::level_enum targetLevel = parsed.value_or(spdlog::level::info);

		auto consoleSink = std::make_shared<spdlog::sinks::stderr_color_sink_mt>();
		consoleSink->set_pattern(kConsolePattern);
		if (quietConsole)
		{
			consoleSink->set_level(targetLevel == spdlog::level::off ? spdlog::level::off : spdlog::level::err);
		}
		else
		{
			consoleSink->set_level(targetLevel);
		}

		std::vector<spdlog::sink_ptr> sinks{ consoleSink };
		spdlog::sink_ptr fileSink;
		std::string fileOpenError;

		if (!logFilePath.empty())
		{
			try
			{
				std::error_code ec;
				const auto parentDir = std::filesystem::path(logFilePath).parent_path();
				if (!parentDir.empty())
				{
					std::filesystem::create_directories(parentDir, ec);
				}

				const size_t safeMb = std::max<size_t>(1, maxSizeMb);
				const size_t safeFiles = std::max<size_t>(1, maxFiles);
				const size_t maxBytes = safeMb * 1024ULL * 1024ULL;

				// Appends to existing log on restart (rotate_on_open defaults to false)
				auto rotating = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(logFilePath, maxBytes, safeFiles);
				rotating->set_pattern(kFilePattern);
				rotating->set_level(targetLevel);
				fileSink = rotating;
				sinks.push_back(std::move(rotating));
			}
			catch (const spdlog::spdlog_ex& ex)
			{
				fileOpenError = ex.what();
			}
		}

		g_quietConsole = quietConsole;
		g_consoleSink = consoleSink;
		g_fileSink = std::move(fileSink);

		auto logger = std::make_shared<spdlog::logger>("netscope", sinks.begin(), sinks.end());
		logger->set_level(targetLevel);
		logger->flush_on(spdlog::level::info);

		spdlog::drop("netscope");
		spdlog::register_logger(logger);
		spdlog::set_default_logger(logger);

		if (!parsed.has_value())
		{
			LOG_WARN("[core] Unknown log_level; using default requested='{}' effective=info", logLevel);
		}
		if (!fileOpenError.empty())
		{
			LOG_WARN("[core] Failed to open log file; continuing with stderr logging path='{}' error='{}'",
				logFilePath, fileOpenError);
		}
	}

	void Logger::SetLevel(const std::string& level)
	{
		auto parsed = ParseLogLevel(level);
		if (!parsed.has_value())
		{
			LOG_WARN("[core] Unknown log_level; keeping current level requested='{}'", level);
			return;
		}

		if (g_consoleSink)
		{
			if (g_quietConsole)
			{
				g_consoleSink->set_level(*parsed == spdlog::level::off ? spdlog::level::off : spdlog::level::err);
			}
			else
			{
				g_consoleSink->set_level(*parsed);
			}
		}
		if (g_fileSink)
		{
			g_fileSink->set_level(*parsed);
		}

		if (auto logger = spdlog::default_logger())
		{
			logger->set_level(*parsed);
		}
		else
		{
			spdlog::set_level(*parsed);
		}
	}

	void Logger::Shutdown()
	{
		if (auto logger = spdlog::default_logger())
		{
			logger->flush();
		}
		g_consoleSink.reset();
		g_fileSink.reset();
		g_quietConsole = false;
		spdlog::shutdown();
	}
}
