#pragma once

#include <aggregation/ProcessAggregator.h>
#include <cache/DnsCache.h>
#include <hash/HashUtils.h>
#include <manager/FlowManager.h>
#include <time/TimeUtils.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

namespace netscope::presentation
{
	struct ConsoleStatusSnapshot
	{
		uint64_t uptimeMs = 0;
		bool captureDegraded = false;
		uint64_t userspaceDrops = 0;
		uint64_t kernelDrops = 0;
		const char* persistenceHealth = "HEALTHY";
		uint32_t ipcClients = 0;
	};

	class ConsoleReporter
	{
	public:
		explicit ConsoleReporter(ProcessAggregator& processAggregator, flow::FlowManager& flowManager, const hostname::DnsCache* dnsCache = nullptr);

		~ConsoleReporter();

		void InitializeSession();
		void RestoreTerminal();
		void Report(const ConsoleStatusSnapshot& status = {});

		std::string RenderFrame(const ConsoleStatusSnapshot& status = {}, size_t maxProcessRows = 15, bool showFlows = false, bool ansi = false);

	private:
		struct ProcessRateKey
		{
			pid_t pid = 0;
			uint64_t startTime = 0;

			bool operator==(const ProcessRateKey& other) const
			{
				return pid == other.pid && startTime == other.startTime;
			}
		};

		struct ProcessRateKeyHash
		{
			size_t operator()(const ProcessRateKey& k) const noexcept
			{
				size_t seed = 0;
				netscope::HashCombine(seed, k.pid);
				netscope::HashCombine(seed, k.startTime);
				return seed;
			}
		};

		struct PrevSample
		{
			uint64_t uploadBytes = 0;
			uint64_t downloadBytes = 0;
		};

		struct RenderedProcess
		{
			flow::ProcessView view;
			uint64_t upRate = 0;
			uint64_t downRate = 0;
		};

		ProcessAggregator& m_processAggregator;
		flow::FlowManager& m_flowManager;
		const hostname::DnsCache* m_dnsCache = nullptr;

		std::unordered_map<ProcessRateKey, PrevSample, ProcessRateKeyHash> m_prevStats;
		std::unordered_map<uint32_t, std::string> m_ifaceCache;
		Steady_TimePoint m_lastReportTime{};
		bool m_hasLastReport = false;
		std::atomic<bool> m_altScreenActive{ false };

		const std::string& ResolveIfaceName(uint32_t ifindex);
		static std::string FormatDuration(uint64_t uptimeMs);
		static std::string TruncateText(const std::string& text, size_t maxLen);
	};
}