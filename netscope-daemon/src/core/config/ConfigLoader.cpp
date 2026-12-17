#include "ConfigLoader.h"

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <system_error>
#include <logger/Logger.h>
#include <toml++/toml.h>

namespace fs = std::filesystem;

namespace netscope
{
	namespace
	{
		bool ShouldLoadConfigFile(const std::string& path, const char* kind, bool warnIfMissing)
		{
			std::error_code ec;
			const bool exists = fs::exists(path, ec);
			if (ec)
			{
				if (ec != std::make_error_code(std::errc::no_such_file_or_directory))
				{
					LOG_WARN("Skipping {} config '{}': {}", kind, path, ec.message());
				}
				else if (warnIfMissing)
				{
					LOG_WARN("Override config file not found: '{}'; using existing/default config", path);
				}
				return false;
			}

			if (!exists)
			{
				if (warnIfMissing)
				{
					LOG_WARN("Override config file not found: '{}'; using existing/default config", path);
				}
				return false;
			}

			return true;
		}
	}

	Config ConfigLoader::Load(
		const std::optional<std::string>& overridePath,
		const std::string& systemConfigPath,
		const std::optional<std::string>& userConfigPath)
	{
		Config config;
		auto tryApply = [&config](const std::string& path, const char* kind, bool warnIfMissing = false)
		{
			if (!ShouldLoadConfigFile(path, kind, warnIfMissing))
			{
				return;
			}
			LOG_INFO("Loading {} config: {}", kind, path);
			ApplyFile(config, path);
			std::error_code absEc;
			const fs::path absPath = fs::absolute(path, absEc);
			config.loadedConfigPath = (absEc ? fs::path(path) : absPath).lexically_normal().string();
		};

		// SYSTEM-WIDE CONFIG
		if (!systemConfigPath.empty())
		{
			tryApply(systemConfigPath, "system");
		}

		// PER-USER CONFIG
		std::string resolvedUserPath;
		if (userConfigPath.has_value())
		{
			resolvedUserPath = *userConfigPath;
		}
		else
		{
			const char* xdgConfig = std::getenv("XDG_CONFIG_HOME");
			if (xdgConfig && *xdgConfig != '\0')
			{
				resolvedUserPath = std::string(xdgConfig) + "/netscope/netscope-config.toml";
			}
			else
			{
				const char* home = std::getenv("HOME");
				if (home && *home != '\0')
				{
					resolvedUserPath = std::string(home) + "/.config/netscope/netscope-config.toml";
				}
			}
		}

		if (!resolvedUserPath.empty())
		{
			tryApply(resolvedUserPath, "user");
		}

		// CLI OVERRIDE
		if (overridePath.has_value())
		{
			tryApply(overridePath.value(), "override", /*warnIfMissing=*/true);
		}

		return config;
	}

	void ConfigLoader::ApplyFile(Config& config, const std::string& path)
	{
		try
		{
			auto tbl = toml::parse_file(path);

			// GENERAL
			if (auto v = tbl["general"]["database_path"].value<std::string>())
			{
				config.databasePath = *v;
			}
			if (auto v = tbl["general"]["bpf_object_path"].value<std::string>())
			{
				config.bpfObjectPath = *v;
			}
			if (auto v = tbl["general"]["hostname_bpf_object_path"].value<std::string>())
			{
				config.hostnameBpfObjectPath = *v;
			}
			if (auto v = tbl["general"]["log_level"].value<std::string>())
			{
				config.logLevel = *v;
			}
			if (auto v = tbl["general"]["log_file"].value<std::string>())
			{
				config.logFilePath = *v;
			}
			if (auto v = tbl["general"]["log_max_size_mb"].value<int64_t>())
			{
				if (*v > 0)
				{
					config.logMaxSizeMb = static_cast<size_t>(*v);
				}
			}
			if (auto v = tbl["general"]["log_max_files"].value<int64_t>())
			{
				if (*v > 0)
				{
					config.logMaxFiles = static_cast<size_t>(*v);
				}
			}
			if (auto v = tbl["general"]["raw_queue_capacity"].value<int64_t>())
			{
				if (*v > 0) 
				{
					config.rawQueueCapacity = static_cast<size_t>(*v);
				}
			}
			if (auto v = tbl["general"]["shutdown_drain_timeout_ms"].value<int64_t>())
			{
				if (*v > 0) 
				{
					config.shutdownDrainTimeout = Milliseconds(*v);
				}
			}

			// FLOW
			if (auto v = tbl["flow"]["idle_timeout_secs"].value<int64_t>())
			{
				config.flowIdleTimeout = Seconds(*v);
			}
			if (auto v = tbl["flow"]["tcp_idle_hard_timeout_secs"].value<int64_t>())
			{
				config.flowTcpIdleHardTimeout = Seconds(*v);
			}
			if (auto v = tbl["flow"]["udp_idle_close_timeout_secs"].value<int64_t>())
			{
				config.flowUdpIdleCloseTimeout = Seconds(*v);
			}
			if (auto v = tbl["flow"]["eviction_timeout_secs"].value<int64_t>())
			{
				config.flowEvictionTimeout = Seconds(*v);
			}

			// PROCESS
			if (auto v = tbl["process"]["eviction_timeout_secs"].value<int64_t>())
			{
				config.processEvictionTimeout = Seconds(*v);
			}
			if (auto arr = tbl["process"]["ignored_processes"].as_array())
			{
				config.ignoredProcesses.clear();
				for (const auto& elem : *arr)
				{
					if (auto str = elem.value<std::string>())
					{
						config.ignoredProcesses.insert(*str);
					}
				}
			}

			// PERSISTENCE
			if (auto v = tbl["persistence"]["batch_size"].value<int64_t>())
			{
				config.persistenceBatchSize = static_cast<size_t>(*v);
			}
			if (auto v = tbl["persistence"]["batch_delay_ms"].value<int64_t>())
			{
				config.persistenceBatchDelay = Milliseconds(*v);
			}
			if (auto v = tbl["persistence"]["queue_capacity"].value<int64_t>())
			{
				if (*v > 0) 
				{
					config.persistenceQueueCapacity = static_cast<size_t>(*v);
				}
			}
			if (auto v = tbl["persistence"]["degraded_timeout_secs"].value<int64_t>())
			{
				if (*v > 0) 
				{
					config.persistenceDegradedTimeout = Seconds(*v);
				}
			}

			// RETENTION
			if (auto v = tbl["retention"]["retention_hours"].value<int64_t>())
			{
				config.retentionHours = static_cast<uint32_t>(*v);
			}
			if (auto v = tbl["retention"]["hourly_retention_days"].value<int64_t>())
			{
				config.hourlyRetentionDays = static_cast<uint32_t>(*v);
			}
			if (auto v = tbl["retention"]["daily_retention_days"].value<int64_t>())
			{
				config.dailyRetentionDays = static_cast<uint32_t>(*v);
			}
			if (auto v = tbl["retention"]["check_interval_secs"].value<int64_t>())
			{
				if (*v > 0) 
				{
					config.retentionCheckInterval = Seconds(*v);
				}
			}

			// LIFECYCLE
			if (auto v = tbl["lifecycle"]["interval_secs"].value<int64_t>())
			{
				config.lifecycleInterval = Seconds(*v);
			}

			// IPC
			if (auto v = tbl["ipc"]["socket_path"].value<std::string>())
			{
				config.socketPath = *v;
			}

			if (auto v = tbl["ipc"]["queue_capacity"].value<int64_t>())
			{
				config.ipcQueueCapacity = static_cast<size_t>(*v);
			}

			if (auto v = tbl["ipc"]["heartbeat_interval_secs"].value<int64_t>())
			{
				config.heartbeatInterval = Seconds(*v);
			}
		}
		catch (toml::parse_error& err)
		{
			LOG_ERROR("Failed to parse config file '{}' : {}", path, err.what());
			// Continue without error [only log error]
		}
	}
}
