#pragma once

#include <model/ProcessInfo.h>
#include <model/ProcessResult.h>
#include <pipeline/IContextProcessor.h>
#include <pipeline/ILifecycleProcessor.h>
#include <tracker/IBpfTracker.h>

#include <config/Config.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <string>

namespace netscope::process
{
	struct ProcessStat
	{
		uint32_t pid = 0;
		uint32_t parentPid = 0;
		uint64_t startTime = 0;
	};

	struct ProcessResolution
	{
		ProcessResult primary;
		std::vector<ProcessInfo> newlyDiscoveredAncestors;
	};

	struct ProcProbe
	{
		std::function<std::optional<ProcessStat>(uint32_t pid)> readStat;
		std::function<std::optional<std::string>(uint32_t pid)> readComm;
		std::function<std::string(uint32_t pid)> readExePath;
		std::function<std::optional<uint32_t>(uint32_t pid)> readUid;
	};

	enum class ProcessState
	{
		TERMINATED,
		RUNNING,
		UNKNOWN,
		IGNORED
	};

	struct CachedProcess
	{
		ProcessInfo process;
		ProcessState state;
		std::chrono::steady_clock::time_point lastAccess;
		std::chrono::steady_clock::time_point lastVerified;
		bool trackedInBpf = false;

		bool CanEvict(Steady_TimePoint now) const
		{
			return (now - lastAccess) >= Config::Get().processEvictionTimeout;
		}
	};

	struct CachedProcessSnapshot
	{
		ProcessInfo info;
		ProcessState state = ProcessState::UNKNOWN;
		bool trackedInBpf = false;
	};

	class ProcessManager :	public processing::IContextProcessor,
							public processing::ILifecycleProcessor
	{
	public:
		// Up to 8 accepted same-executable ancestors above the packet-emitting leaf.
		static constexpr size_t kMaxAncestorHops = 8;

		explicit ProcessManager(IBpfTracker& tracker);
		ProcessManager(IBpfTracker& tracker, ProcProbe probe);

		void Process(processing::ProcessingContext& context) override;

		// Inherited via ILifecycleProcessor
		void Process(processing::LifecycleContext& context) override;
		void CleanUpExpired(Steady_TimePoint now) override;

		std::vector<ProcessInfo> GetProcesses() const;
		std::optional<ProcessResult> Resolve(uint32_t pid);
		std::optional<ProcessResolution> ResolveWithLineage(uint32_t pid);
		std::optional<CachedProcessSnapshot> TryGetCached(uint32_t pid) const;

		static uint64_t GetBootTimeSeconds();
		static std::optional<ProcessStat> ParseProcessStatLine(const std::string& line, uint64_t bootTimeSeconds, long ticksPerSec);
		static std::optional<ProcessStat> ReadProcessStat(uint32_t pid);
		static std::optional<uint64_t> ReadProcessStartTime(uint32_t pid);
		static std::optional<uint32_t> ReadProcessUid(uint32_t pid);
		static std::optional<ProcessInfo> ReadProcessInfo(uint32_t pid);
		void SeedRecoveredProcesses(const std::vector<ProcessInfo>& recovered);

	private:
		IBpfTracker& m_tracker;
		ProcProbe m_probe;

		static bool IsPidDirectory(const std::string& name);
		static std::optional<std::string> ReadProcessComm(uint32_t pid);
		static std::string ReadProcessExePath(uint32_t pid);
		static bool SameExecutable(const ProcessInfo& child, const ProcessInfo& parent);
		static bool IsIgnoredProcess(const ProcessInfo& info);
		std::optional<ProcessResult> ResolveInternal(uint32_t pid, std::vector<ProcessInfo>* outNewlyDiscoveredAncestors);
		void MarkTerminated(uint32_t pid, processing::ProcessingContext& context);

		std::unordered_map<uint32_t, CachedProcess> m_cache;

		mutable std::mutex m_mutex;
	};
}