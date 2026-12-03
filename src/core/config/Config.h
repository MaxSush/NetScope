#pragma once

#include <string>
#include <time/TimeUtils.h>
#include <unordered_set>
#include <optional>

namespace netscope
{
	struct Config
	{
	public:
		static void Initialize(Config config)
		{
			s_instance.emplace(std::move(config));
		}

		static const Config& Get()
		{
			return s_instance.value();
		}

	public:
		// GENERAL
		std::string databasePath = "netscope.db";
		std::string bpfObjectPath = "packet_monitor.bpf.o";
		std::string hostnameBpfObjectPath = "hostname_capture.bpf.o";
		std::string logLevel = "info";
		std::string logFilePath = "logs/netscope.log";
		size_t logMaxSizeMb = 10;
		size_t logMaxFiles = 3;
		size_t rawQueueCapacity = 65536;
		Milliseconds shutdownDrainTimeout{ 5000 };

		// FLOW LIFECYCLE
		Seconds flowIdleTimeout{ 30 };
		Seconds flowTcpIdleHardTimeout{ 600 };
		Seconds flowUdpIdleCloseTimeout{ 60 };
		Seconds flowEvictionTimeout{ 60 };

		// PROCESS
		Seconds processEvictionTimeout{ 60 };
		std::unordered_set<std::string> ignoredProcesses;

		// PERSISTENCE
		size_t persistenceBatchSize = 1000;
		Milliseconds persistenceBatchDelay{ 1000 };
		size_t persistenceQueueCapacity = 100000;
		Seconds persistenceDegradedTimeout{ 300 };

		// RETENTION
		uint32_t retentionHours = 0;
		uint32_t hourlyRetentionDays = 7;
		uint32_t dailyRetentionDays = 365;
		Seconds retentionCheckInterval{ 3600 };

		// LIFECYCLE SCHEDULER
		Seconds lifecycleInterval{ 5 };

		// DISPLAY
		Seconds reportInterval{ 1 };
		bool consoleEnabled = false;
		bool consoleShowFlows = true;
		size_t consoleMaxRows = 15;

		// IPC
		std::string socketPath = "/run/netscope/netscope.sock";
		size_t ipcQueueCapacity = 16384;
		Seconds heartbeatInterval{ 5 };

	private:
		static std::optional<Config> s_instance;
	};

	inline std::optional<Config> Config::s_instance;
}