#include "ProcessManager.h"

#include <filesystem>
#include <fstream>
#include <algorithm>
#include <mutex>
#include <sstream>
#include <utility>
#include <unistd.h>

#include <pipeline/LifecycleContext.h>

namespace fs = std::filesystem;

namespace netscope::process
{
	ProcessManager::ProcessManager(IBpfTracker& tracker)
		: m_tracker(tracker)
	{
	}

	void ProcessManager::Process(processing::ProcessingContext& context)
	{
		switch (context.input.type)
		{
		case NetworkEventType::PACKET:
			context.process = Resolve(context.input.pid);
			if (context.process && context.process->change == ProcessChange::IGNORED)
			{
				context.drop = true;
				context.process = std::nullopt;
			}
			break;
		case NetworkEventType::PROCESS_EXITED:
			MarkTerminated(context.input.pid, context);
			break;
		default:
			break;
		}
	}

	void ProcessManager::Process(processing::LifecycleContext& context)
	{
		std::lock_guard lock(m_mutex);

		for (auto& [pid, cached] : m_cache)
		{
			if (cached.state == ProcessState::TERMINATED || cached.state == ProcessState::IGNORED)
			{
				continue;
			}

			auto liveStartTime = ReadProcessStartTime(pid);

			if (!liveStartTime || *liveStartTime != cached.process.start_time)
			{
				cached.state = ProcessState::TERMINATED;
				cached.lastAccess = context.now;
				cached.process.end_time = ToUnixMilliseconds(System_Clock::now());
				m_tracker.UntrackPid(pid);

				context.exitedProcess.push_back(ProcessResult{ std::ref(cached.process), ProcessChange::EXITED });
			}
		}
	}

	void ProcessManager::CleanUpExpired(Steady_TimePoint now)
	{
		std::lock_guard lock(m_mutex);
		for (auto it = m_cache.begin(); it != m_cache.end();)
		{
			if ((it->second.state == ProcessState::TERMINATED || it->second.state == ProcessState::IGNORED) && it->second.CanEvict(now))
			{
				it = m_cache.erase(it);
			}
			else
			{
				++it;
			}
		}
	}

	std::vector<ProcessInfo> ProcessManager::GetProcesses() const
	{
		std::vector<ProcessInfo> processes;

		for (const auto& entry : fs::directory_iterator("/proc"))
		{
			if (!entry.is_directory())
			{
				continue;
			}

			std::string name = entry.path().filename().string();
			if (!IsPidDirectory(name))
			{
				continue;
			}

			uint32_t pid = static_cast<uint32_t>(std::stoul(name));
			auto proc = ReadProcessInfo(pid);
			if (proc)
			{
				processes.push_back(*proc);
			}
		}

		return processes;
	}

	std::optional<CachedProcessSnapshot> ProcessManager::TryGetCached(uint32_t pid) const
	{
		std::lock_guard lock(m_mutex);
		auto it = m_cache.find(pid);
		if (it == m_cache.end())
		{
			return std::nullopt;
		}
		return CachedProcessSnapshot{ it->second.process, it->second.state };
	}

	std::optional<ProcessResult> ProcessManager::Resolve(uint32_t pid)
	{
		auto now = std::chrono::steady_clock::now();
		std::lock_guard lock(m_mutex);

		auto it = m_cache.find(pid);
		if (it != m_cache.end())
		{
			if (it->second.state == ProcessState::TERMINATED)
			{
				// PID may have been reused before cache eviction: discard stale terminated entry
				m_cache.erase(it);
				it = m_cache.end();	
			}
			else
			{
				if ((now - it->second.lastVerified) >= Seconds(1))
				{
					auto liveStart = ReadProcessStartTime(pid);
					if (!liveStart || *liveStart != it->second.process.start_time)
					{
						m_cache.erase(it);
						it = m_cache.end();
					}
					else
					{
						it->second.lastVerified = now;
					}
				}

				if (it != m_cache.end())
				{
					it->second.lastAccess = now;
					if (it->second.state == ProcessState::IGNORED)
					{
						return ProcessResult{ std::ref(it->second.process), ProcessChange::IGNORED };
					}
					return ProcessResult{ std::ref(it->second.process), ProcessChange::EXISTING };
				}
			}
		}

		auto process = ReadProcessInfo(pid);
		if (!process)
		{
			return std::nullopt;
		}

		if (Config::Get().ignoredProcesses.count(process->name))
		{
			auto res = m_cache.emplace(pid,
				CachedProcess
				{
					*process,
					ProcessState::IGNORED,
					now,
					now
				}
			);
			return ProcessResult{ std::ref(res.first->second.process), ProcessChange::IGNORED };
		}

		auto res = m_cache.emplace(pid,
			CachedProcess
			{
				*process,
				ProcessState::RUNNING,
				now,
				now
			}
		);
		m_tracker.TrackPid(pid);

		return ProcessResult{ std::ref(res.first->second.process), ProcessChange::STARTED };
	}

	void ProcessManager::SeedRecoveredProcesses(const std::vector<ProcessInfo>& recovered)
	{
		std::lock_guard lock(m_mutex);
		const auto now = Steady_Clock::now();
		const auto& ignored = Config::Get().ignoredProcesses;

		for (const auto& proc : recovered)
		{
			if (m_cache.find(proc.pid) != m_cache.end())
			{
				continue;
			}

			if (ignored.count(proc.name))
			{
				m_cache.emplace(proc.pid, CachedProcess{ proc, ProcessState::IGNORED, now, now });
			}
			else
			{
				m_cache.emplace(proc.pid, CachedProcess{ proc, ProcessState::RUNNING, now, now });
				m_tracker.TrackPid(proc.pid);
			}
		}
	}

	bool ProcessManager::IsPidDirectory(const std::string& name)
	{
		return !name.empty() && std::all_of(name.begin(), name.end(), ::isdigit);
	}

	std::optional<uint64_t> ProcessManager::ReadProcessStartTime(uint32_t pid)
	{
		std::ifstream statFile("/proc/" + std::to_string(pid) + "/stat");
		if (!statFile)
		{
			return std::nullopt;
		}

		std::string line;
		if (!std::getline(statFile, line))
		{
			return std::nullopt;
		}

		auto pos = line.rfind(')');
		if (pos == std::string::npos || pos + 2 >= line.size())
 		{
			return std::nullopt;
		}

		std::istringstream iss(line.substr(pos + 2));
		std::string temp;
		for (int i = 0; i < 19; ++i)
		{
			if (!(iss >> temp))
			{
				return std::nullopt;
 			}
 		}

		uint64_t rawTicks = 0;
		if (!(iss >> rawTicks))
		{
			return std::nullopt;
		}

		long ticksPerSec = sysconf(_SC_CLK_TCK);
		uint64_t bootTime = GetBootTimeSeconds();
		if (ticksPerSec <= 0 || bootTime == 0)
		{
			return std::nullopt;
		}

		// Epoch milliseconds without 1-second truncation
		return bootTime * 1000ULL + (rawTicks * 1000ULL) / static_cast<uint64_t>(ticksPerSec);
	}

	std::optional<ProcessInfo> ProcessManager::ReadProcessInfo(uint32_t pid)
	{
		// Read start_time first so short-lived exiting processes fail cleanly
		auto startTime = ReadProcessStartTime(pid);
		if (!startTime)
		{
			return std::nullopt;
		}

		std::string procPath = "/proc/" + std::to_string(pid);
		ProcessInfo info{};
		info.pid = pid;
		info.start_time = *startTime;

		{
			std::ifstream commFile(procPath + "/comm");
			if (!commFile || !std::getline(commFile, info.name))
			{
				return std::nullopt;
			}
		}

		{
			std::error_code ec;
			auto exePath = fs::read_symlink(procPath + "/exe", ec);
			if (!ec)
			{
				info.exe_path = exePath.string();
			}
		}

 		return info;
	}

	void ProcessManager::MarkTerminated(uint32_t pid, processing::ProcessingContext& context)
	{
		std::lock_guard lock(m_mutex);

		auto it = m_cache.find(pid);
		if (it == m_cache.end())
		{
			return;
		}

		if (it->second.state == ProcessState::TERMINATED)
		{
			return;
		}

		it->second.state = ProcessState::TERMINATED;
		it->second.lastAccess = Steady_Clock::now();
		it->second.process.end_time = ToUnixMilliseconds(System_Clock::now());
		m_tracker.UntrackPid(pid);

		context.process = ProcessResult{ std::ref(it->second.process), ProcessChange::EXITED };
	}

	uint64_t ProcessManager::GetBootTimeSeconds()
	{
		static std::once_flag once;
		static uint64_t cachedBtime = 0;
		std::call_once(once, []()
			{
				std::ifstream stat("/proc/stat");
				std::string line;
				while (std::getline(stat, line))
				{
					if (line.rfind("btime ", 0) == 0)
					{
						uint64_t btime = 0;
						std::istringstream iss(line.substr(6));
						if (iss >> btime)
						{
							cachedBtime = btime;
						}
						break;
					}
				}
			});
		return cachedBtime;
	}
}

