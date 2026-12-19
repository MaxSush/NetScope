#include "ConfigLoader.h"

#include <cerrno>
#include <cstdlib>
#include <filesystem>
#include <limits>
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
					LOG_WARN("[core] Skipping config file kind={} path='{}' error='{}'", kind, path, ec.message());
				}
				else if (warnIfMissing)
				{
					LOG_WARN("[core] Override config file not found; using defaults path='{}'", path);
				}
				return false;
			}

			if (!exists)
			{
				if (warnIfMissing)
				{
					LOG_WARN("[core] Override config file not found; using defaults path='{}'", path);
				}
				return false;
			}

			return true;
		}

		std::string ResolveUserConfigPath(const std::optional<std::string>& userConfigPath)
		{
			if (userConfigPath.has_value())
			{
				return *userConfigPath;
			}

			const char* xdgConfig = std::getenv("XDG_CONFIG_HOME");
			if (xdgConfig && *xdgConfig != '\0')
			{
				return std::string(xdgConfig) + "/netscope/netscope-config.toml";
			}

			const char* home = std::getenv("HOME");
			if (home && *home != '\0')
			{
				return std::string(home) + "/.config/netscope/netscope-config.toml";
			}

			return {};
		}

		std::string NormalizeAbsoluteConfigPath(const std::string& path)
		{
			std::error_code absEc;
			const fs::path absPath = fs::absolute(path, absEc);
			return (absEc ? fs::path(path) : absPath).lexically_normal().string();
		}

		std::optional<std::string> ReadStringField(
			const toml::table& tbl,
			const char* section,
			const char* key,
			std::string& out,
			bool allowEmpty,
			bool strict,
			const std::string& filePath)
		{
			auto node = tbl[section][key];
			if (!node)
			{
				return std::nullopt;
			}
			auto val = node.value<std::string>();
			if (!val)
			{
				if (strict)
				{
					return std::string("Invalid '[") + section + "]." + key + "' in '" + filePath + "': expected string";
				}
				return std::nullopt;
			}
			if (!allowEmpty && val->empty())
			{
				if (strict)
				{
					return std::string("Invalid '[") + section + "]." + key + "' in '" + filePath + "': must not be empty";
				}
				return std::nullopt;
			}
			out = *val;
			return std::nullopt;
		}

		template <typename AssignFn>
		std::optional<std::string> ReadIntField(
			const toml::table& tbl,
			const char* section,
			const char* key,
			int64_t minAllowed,
			int64_t maxAllowed,
			bool strict,
			const std::string& filePath,
			AssignFn&& assign)
		{
			auto node = tbl[section][key];
			if (!node)
			{
				return std::nullopt;
			}
			auto val = node.value<int64_t>();
			if (!val || !node.is_integer())
			{
				if (strict)
				{
					return std::string("Invalid '[") + section + "]." + key + "' in '" + filePath + "': expected integer";
				}
				return std::nullopt;
			}
			if (*val < minAllowed || *val > maxAllowed)
			{
				if (strict)
				{
					return std::string("Invalid '[") + section + "]." + key + "' in '" + filePath +
						"': value " + std::to_string(*val) + " out of range [" +
						std::to_string(minAllowed) + ", " + std::to_string(maxAllowed) + "]";
				}
				return std::nullopt;
			}
			assign(*val);
			return std::nullopt;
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
			LOG_INFO("[core] Loading config kind={} path='{}'", kind, path);
			ApplyFile(config, path);
			config.loadedConfigPath = NormalizeAbsoluteConfigPath(path);
		};

		if (!systemConfigPath.empty())
		{
			tryApply(systemConfigPath, "system");
		}

		const std::string resolvedUserPath = ResolveUserConfigPath(userConfigPath);
		if (!resolvedUserPath.empty())
		{
			tryApply(resolvedUserPath, "user");
		}

		if (overridePath.has_value())
		{
			tryApply(overridePath.value(), "override", /*warnIfMissing=*/true);
		}

		return config;
	}

	Expected<Config, std::string> ConfigLoader::LoadStrict(
		const std::optional<std::string>& overridePath,
		const std::string& systemConfigPath,
		const std::optional<std::string>& userConfigPath)
	{
		Config config;

		auto applyOptional = [&config](const std::string& path, const char* kind) -> std::optional<std::string>
		{
			if (!ShouldLoadConfigFile(path, kind, /*warnIfMissing=*/false))
			{
				return std::nullopt;
			}
			LOG_INFO("[core] Loading config kind={} path='{}'", kind, path);
			if (auto err = TryApplyFile(config, path, /*strict=*/true))
			{
				return err;
			}
			config.loadedConfigPath = NormalizeAbsoluteConfigPath(path);
			return std::nullopt;
		};

		if (!systemConfigPath.empty())
		{
			if (auto err = applyOptional(systemConfigPath, "system"))
			{
				return *err;
			}
		}

		const std::string resolvedUserPath = ResolveUserConfigPath(userConfigPath);
		if (!resolvedUserPath.empty())
		{
			if (auto err = applyOptional(resolvedUserPath, "user"))
			{
				return *err;
			}
		}

		if (overridePath.has_value())
		{
			const std::string& path = overridePath.value();
			if (path.empty())
			{
				return std::string("Explicit configuration file path cannot be empty");
			}

			std::error_code ec;
			const fs::file_status st = fs::status(path, ec);
			if (ec)
			{
				if (ec == std::make_error_code(std::errc::no_such_file_or_directory))
				{
					return std::string("Configuration file not found: '") + path + "'";
				}
				return std::string("Cannot access configuration file '") + path + "': " + ec.message();
			}
			if (!fs::exists(st))
			{
				return std::string("Configuration file not found: '") + path + "'";
			}
			if (!fs::is_regular_file(st))
			{
				return std::string("Configuration path is not a regular file: '") + path + "'";
			}

			LOG_INFO("[core] Loading config kind=override path='{}'", path);
			if (auto err = TryApplyFile(config, path, /*strict=*/true))
			{
				return *err;
			}
			config.loadedConfigPath = NormalizeAbsoluteConfigPath(path);
		}

		return config;
	}

	void ConfigLoader::ApplyFile(Config& config, const std::string& path)
	{
		if (auto err = TryApplyFile(config, path, /*strict=*/false))
		{
			LOG_ERROR("[core] Failed to apply config path='{}' error='{}'", path, *err);
		}
	}

	std::optional<std::string> ConfigLoader::TryApplyFile(Config& config, const std::string& path, bool strict)
	{
		try
		{
			auto tbl = toml::parse_file(path);
			constexpr int64_t kMaxInt64 = std::numeric_limits<int64_t>::max();
			constexpr int64_t kMaxU32 = static_cast<int64_t>(std::numeric_limits<uint32_t>::max());

			// GENERAL
			if (auto err = ReadStringField(tbl, "general", "database_path", config.databasePath, false, strict, path)) return err;
			if (auto err = ReadStringField(tbl, "general", "bpf_object_path", config.bpfObjectPath, false, strict, path)) return err;
			if (auto err = ReadStringField(tbl, "general", "hostname_bpf_object_path", config.hostnameBpfObjectPath, false, strict, path)) return err;
			if (auto err = ReadStringField(tbl, "general", "log_level", config.logLevel, false, strict, path)) return err;
			if (auto err = ReadStringField(tbl, "general", "log_file", config.logFilePath, true, strict, path)) return err;
			if (auto err = ReadIntField(tbl, "general", "log_max_size_mb", 1, kMaxInt64, strict, path,
				[&](int64_t v) { config.logMaxSizeMb = static_cast<size_t>(v); })) return err;
			if (auto err = ReadIntField(tbl, "general", "log_max_files", 1, kMaxInt64, strict, path,
				[&](int64_t v) { config.logMaxFiles = static_cast<size_t>(v); })) return err;
			if (auto err = ReadIntField(tbl, "general", "raw_queue_capacity", 1, kMaxInt64, strict, path,
				[&](int64_t v) { config.rawQueueCapacity = static_cast<size_t>(v); })) return err;
			if (auto err = ReadIntField(tbl, "general", "shutdown_drain_timeout_ms", 1, kMaxInt64, strict, path,
				[&](int64_t v) { config.shutdownDrainTimeout = Milliseconds(v); })) return err;
			if (auto err = ReadIntField(tbl, "general", "health_log_interval_secs", 0, kMaxInt64, strict, path,
				[&](int64_t v) { config.healthLogInterval = Seconds(v); })) return err;

			// FLOW
			if (auto err = ReadIntField(tbl, "flow", "idle_timeout_secs", 0, kMaxInt64, strict, path,
				[&](int64_t v) { config.flowIdleTimeout = Seconds(v); })) return err;
			if (auto err = ReadIntField(tbl, "flow", "tcp_idle_hard_timeout_secs", 0, kMaxInt64, strict, path,
				[&](int64_t v) { config.flowTcpIdleHardTimeout = Seconds(v); })) return err;
			if (auto err = ReadIntField(tbl, "flow", "udp_idle_close_timeout_secs", 0, kMaxInt64, strict, path,
				[&](int64_t v) { config.flowUdpIdleCloseTimeout = Seconds(v); })) return err;
			if (auto err = ReadIntField(tbl, "flow", "eviction_timeout_secs", 0, kMaxInt64, strict, path,
				[&](int64_t v) { config.flowEvictionTimeout = Seconds(v); })) return err;

			// PROCESS
			if (auto err = ReadIntField(tbl, "process", "eviction_timeout_secs", 0, kMaxInt64, strict, path,
				[&](int64_t v) { config.processEvictionTimeout = Seconds(v); })) return err;

			if (auto ignoredNode = tbl["process"]["ignored_processes"])
			{
				if (auto arr = ignoredNode.as_array())
				{
					std::unordered_set<std::string> parsedIgnored;
					for (const auto& elem : *arr)
					{
						if (auto str = elem.value<std::string>())
						{
							parsedIgnored.insert(*str);
						}
						else if (strict)
						{
							return std::string("Invalid '[process].ignored_processes' element in '") + path + "': expected string";
						}
					}
					config.ignoredProcesses = std::move(parsedIgnored);
				}
				else if (strict)
				{
					return std::string("Invalid '[process].ignored_processes' in '") + path + "': expected array of strings";
				}
			}

			// PERSISTENCE
			if (auto err = ReadIntField(tbl, "persistence", "batch_size", 1, kMaxInt64, strict, path,
				[&](int64_t v) { config.persistenceBatchSize = static_cast<size_t>(v); })) return err;
			if (auto err = ReadIntField(tbl, "persistence", "batch_delay_ms", 0, kMaxInt64, strict, path,
				[&](int64_t v) { config.persistenceBatchDelay = Milliseconds(v); })) return err;
			if (auto err = ReadIntField(tbl, "persistence", "queue_capacity", 1, kMaxInt64, strict, path,
				[&](int64_t v) { config.persistenceQueueCapacity = static_cast<size_t>(v); })) return err;
			if (auto err = ReadIntField(tbl, "persistence", "degraded_timeout_secs", 1, kMaxInt64, strict, path,
				[&](int64_t v) { config.persistenceDegradedTimeout = Seconds(v); })) return err;

			// RETENTION
			if (auto err = ReadIntField(tbl, "retention", "retention_hours", 0, kMaxU32, strict, path,
				[&](int64_t v) { config.retentionHours = static_cast<uint32_t>(v); })) return err;
			if (auto err = ReadIntField(tbl, "retention", "hourly_retention_days", 0, kMaxU32, strict, path,
				[&](int64_t v) { config.hourlyRetentionDays = static_cast<uint32_t>(v); })) return err;
			if (auto err = ReadIntField(tbl, "retention", "daily_retention_days", 0, kMaxU32, strict, path,
				[&](int64_t v) { config.dailyRetentionDays = static_cast<uint32_t>(v); })) return err;
			if (auto err = ReadIntField(tbl, "retention", "check_interval_secs", 1, kMaxInt64, strict, path,
				[&](int64_t v) { config.retentionCheckInterval = Seconds(v); })) return err;

			// LIFECYCLE
			if (auto err = ReadIntField(tbl, "lifecycle", "interval_secs", 1, kMaxInt64, strict, path,
				[&](int64_t v) { config.lifecycleInterval = Seconds(v); })) return err;

			// IPC
			if (auto err = ReadStringField(tbl, "ipc", "socket_path", config.socketPath, false, strict, path)) return err;
			if (auto err = ReadIntField(tbl, "ipc", "queue_capacity", 1, kMaxInt64, strict, path,
				[&](int64_t v) { config.ipcQueueCapacity = static_cast<size_t>(v); })) return err;
			if (auto err = ReadIntField(tbl, "ipc", "heartbeat_interval_secs", 1, kMaxInt64, strict, path,
				[&](int64_t v) { config.heartbeatInterval = Seconds(v); })) return err;

			return std::nullopt;
		}
		catch (const toml::parse_error& err)
		{
			return std::string("Failed to parse config file '") + path + "': " + err.what();
		}
	}
}
