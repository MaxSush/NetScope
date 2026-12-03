#pragma once

#include <model/ProcessInfo.h>
#include <pipeline/IContextProcessor.h>
#include <pipeline/ILifecycleProcessor.h>
#include <tracker/IBpfTracker.h>

#include <config/Config.h>

#include <optional>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <string>

namespace netscope::process
{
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

		bool CanEvict(Steady_TimePoint now) const
		{
			return (now - lastAccess) >= Config::Get().processEvictionTimeout;
		}
	};

	struct CachedProcessSnapshot
	{
		ProcessInfo info;
		ProcessState state = ProcessState::UNKNOWN;
	};

	class ProcessManager :	public processing::IContextProcessor,
							public processing::ILifecycleProcessor
	{
	public:
		explicit ProcessManager(IBpfTracker& tracker);

		void Process(processing::ProcessingContext& context) override;

		// Inherited via ILifecycleProcessor
		void Process(processing::LifecycleContext& context) override;
		void CleanUpExpired(Steady_TimePoint now) override;

		std::vector<ProcessInfo> GetProcesses() const;
		std::optional<ProcessResult> Resolve(uint32_t pid);
		std::optional<CachedProcessSnapshot> TryGetCached(uint32_t pid) const;

		static uint64_t GetBootTimeSeconds();
		static std::optional<uint64_t> ReadProcessStartTime(uint32_t pid);
		static std::optional<ProcessInfo> ReadProcessInfo(uint32_t pid);
		void SeedRecoveredProcesses(const std::vector<ProcessInfo>& recovered);

	private:
		IBpfTracker& m_tracker;

		static bool IsPidDirectory(const std::string& name);
		void MarkTerminated(uint32_t pid, processing::ProcessingContext& context);

		std::unordered_map<uint32_t, CachedProcess> m_cache;

		mutable std::mutex m_mutex;
	};
}