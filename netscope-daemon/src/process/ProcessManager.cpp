#include "ProcessManager.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <limits>
#include <logger/Logger.h>
#include <mutex>
#include <set>
#include <sstream>
#include <string_view>
#include <sys/stat.h>
#include <system_error>
#include <unistd.h>
#include <utility>

#include <pipeline/LifecycleContext.h>

namespace fs = std::filesystem;

namespace netscope::process
{
	namespace
	{
		template <typename UInt>
		std::optional<UInt> ParseStrictUnsigned(std::string_view sv)
		{
			if (sv.empty())
			{
				return std::nullopt;
			}
			for (unsigned char ch : sv)
			{
				if (ch < '0' || ch > '9')
				{
					return std::nullopt;
				}
			}
			UInt value = 0;
			auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), value, 10);
			if (ec != std::errc{} || ptr != sv.data() + sv.size())
			{
				return std::nullopt;
			}
			return value;
		}
	}

	ProcessManager::ProcessManager(IBpfTracker& tracker)
		: ProcessManager(tracker, ProcProbe{})
	{
	}

	ProcessManager::ProcessManager(IBpfTracker& tracker, ProcProbe probe)
		: m_tracker(tracker),
		  m_probe(std::move(probe))
	{
		const bool hasCustomProbe = static_cast<bool>(
			m_probe.readStat || m_probe.readComm || m_probe.readExePath);
		if (!m_probe.readStat)
		{
			m_probe.readStat = &ProcessManager::ReadProcessStat;
		}
		if (!m_probe.readComm)
		{
			m_probe.readComm = &ProcessManager::ReadProcessComm;
		}
		if (!m_probe.readExePath)
		{
			m_probe.readExePath = &ProcessManager::ReadProcessExePath;
		}
		if (!m_probe.readUid)
		{
			if (hasCustomProbe)
			{
				// Fail closed on fake-proc probes that omit readUid instead of hitting host /proc.
				m_probe.readUid = [](uint32_t) -> std::optional<uint32_t> { return std::nullopt; };
			}
			else
			{
				m_probe.readUid = &ProcessManager::ReadProcessUid;
			}
		}
	}

	void ProcessManager::Process(processing::ProcessingContext& context)
	{
		switch (context.input.type)
		{
		case NetworkEventType::PACKET:
		{
			context.newlyDiscoveredAncestors.clear();
			auto resolved = ResolveInternal(context.input.pid, &context.newlyDiscoveredAncestors);
			if (resolved && resolved->change == ProcessChange::IGNORED)
			{
				context.drop = true;
				context.process = std::nullopt;
				context.newlyDiscoveredAncestors.clear();
			}
			else
			{
				context.process = std::move(resolved);
			}
			break;
		}
		case NetworkEventType::PROCESS_EXITED:
			MarkTerminated(context.input.pid, context);
			break;
		default:
			break;
		}
	}

	void ProcessManager::Process(processing::LifecycleContext& context)
	{
		std::vector<std::pair<uint32_t, uint64_t>> activePids;
		{
			std::lock_guard lock(m_mutex);
			activePids.reserve(m_cache.size());
			for (const auto& [pid, cached] : m_cache)
			{
				if (cached.state == ProcessState::TERMINATED || cached.state == ProcessState::IGNORED)
				{
					continue;
				}
				activePids.emplace_back(pid, cached.process.start_time);
			}
		}

		// Inspect /proc outside m_mutex so slow proc reads never stall PacketDispatcher.
		std::vector<std::pair<uint32_t, uint64_t>> exitedPids;
		for (const auto& [pid, expectedStart] : activePids)
		{
			auto liveStat = m_probe.readStat(pid);
			if (!liveStat || liveStat->startTime != expectedStart)
			{
				exitedPids.emplace_back(pid, expectedStart);
			}
		}

		if (exitedPids.empty())
		{
			return;
		}

		const int64_t exitTimeMs = ToUnixMilliseconds(System_Clock::now());
		size_t terminatedCount = 0;
		{
			std::lock_guard lock(m_mutex);
			for (const auto& [pid, expectedStart] : exitedPids)
			{
				auto it = m_cache.find(pid);
				if (it == m_cache.end())
				{
					continue;
				}
				auto& cached = it->second;
				if (cached.state == ProcessState::TERMINATED ||
					cached.state == ProcessState::IGNORED ||
					cached.process.start_time != expectedStart)
				{
					continue;
				}

				cached.state = ProcessState::TERMINATED;
				cached.lastAccess = context.now;
				cached.process.end_time = exitTimeMs;
				if (cached.trackedInBpf)
				{
					// trace_process_exit may have already deleted the map entry; clear flag unconditionally.
					m_tracker.UntrackPid(pid);
					cached.trackedInBpf = false;
				}

				context.exitedProcess.push_back(ProcessResult{ std::ref(cached.process), ProcessChange::EXITED });
				++terminatedCount;
			}
		}

		if (terminatedCount > 0)
		{
			LOG_DEBUG("[process] Lifecycle sweep marked exited processes count={}", terminatedCount);
		}
	}

	void ProcessManager::CleanUpExpired(Steady_TimePoint now)
	{
		size_t evictedCount = 0;
		size_t remainingCount = 0;
		{
			std::lock_guard lock(m_mutex);
			for (auto it = m_cache.begin(); it != m_cache.end();)
			{
				if ((it->second.state == ProcessState::TERMINATED || it->second.state == ProcessState::IGNORED) && it->second.CanEvict(now))
				{
					it = m_cache.erase(it);
					++evictedCount;
				}
				else
				{
					++it;
				}
			}
			remainingCount = m_cache.size();
		}

		if (evictedCount > 0)
		{
			LOG_DEBUG("[process] Evicted expired process entries count={} remaining={}", evictedCount, remainingCount);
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
		return CachedProcessSnapshot{ it->second.process, it->second.state, it->second.trackedInBpf };
	}

	std::optional<ProcessResult> ProcessManager::Resolve(uint32_t pid)
	{
		return ResolveInternal(pid, nullptr);
	}

	std::optional<ProcessResolution> ProcessManager::ResolveWithLineage(uint32_t pid)
	{
		std::vector<ProcessInfo> ancestors;
		auto primary = ResolveInternal(pid, &ancestors);
		if (!primary)
		{
			return std::nullopt;
		}
		return ProcessResolution{ *primary, std::move(ancestors) };
	}

	std::optional<ProcessResult> ProcessManager::ResolveInternal(
		uint32_t pid,
		std::vector<ProcessInfo>* outNewlyDiscoveredAncestors)
	{
		if (outNewlyDiscoveredAncestors)
		{
			outNewlyDiscoveredAncestors->clear();
		}

		const auto now = std::chrono::steady_clock::now();
		std::unique_lock lock(m_mutex);

		auto it = m_cache.find(pid);
		if (it != m_cache.end())
		{
			if (it->second.state == ProcessState::TERMINATED)
			{
				// PID may have been reused before cache eviction: discard stale terminated entry
				m_cache.erase(it);
			}
			else
			{
				if ((now - it->second.lastVerified) >= Seconds(1))
				{
					const uint64_t expectedStart = it->second.process.start_time;
					lock.unlock();
					auto liveStat = m_probe.readStat(pid);
					lock.lock();

					it = m_cache.find(pid);
					if (it != m_cache.end() && it->second.state == ProcessState::TERMINATED)
					{
						if (!liveStat || liveStat->startTime == expectedStart)
						{
							return std::nullopt;
						}
						m_cache.erase(it);
						it = m_cache.end();
					}
					else if (it != m_cache.end())
					{
						if (!liveStat || liveStat->startTime != it->second.process.start_time)
						{
							m_cache.erase(it);
							it = m_cache.end();
						}
						else
						{
							it->second.lastVerified = now;
						}
					}
				}

				if (it != m_cache.end())
				{
					it->second.lastAccess = now;
					if (it->second.state == ProcessState::IGNORED)
					{
						return ProcessResult{ std::ref(it->second.process), ProcessChange::IGNORED };
					}
					if (!it->second.trackedInBpf)
					{
						it->second.trackedInBpf = m_tracker.TrackPid(pid);
					}
					return ProcessResult{ std::ref(it->second.process), ProcessChange::EXISTING };
				}
			}
		}

		lock.unlock();

		auto leafStat = m_probe.readStat(pid);
		if (!leafStat)
		{
			return std::nullopt;
		}
		auto leafComm = m_probe.readComm(pid);
		if (!leafComm)
		{
			return std::nullopt;
		}

		ProcessInfo leafInfo{};
		leafInfo.pid = pid;
		leafInfo.start_time = leafStat->startTime;
		leafInfo.name = std::move(*leafComm);
		leafInfo.exe_path = m_probe.readExePath(pid);
		leafInfo.parent_pid = 0;
		leafInfo.parent_start_time = 0;
		leafInfo.uid = m_probe.readUid(pid);

		if (IsIgnoredProcess(leafInfo))
		{
			lock.lock();
			auto existingIt = m_cache.find(pid);
			if (existingIt != m_cache.end())
			{
				if (existingIt->second.state != ProcessState::TERMINATED &&
					existingIt->second.process.start_time == leafInfo.start_time)
				{
					existingIt->second.lastAccess = now;
					return ProcessResult{
						std::ref(existingIt->second.process),
						existingIt->second.state == ProcessState::IGNORED ? ProcessChange::IGNORED : ProcessChange::EXISTING
					};
				}
				m_cache.erase(existingIt);
			}

			auto [resIt, inserted] = m_cache.emplace(pid,
				CachedProcess
				{
					std::move(leafInfo),
					ProcessState::IGNORED,
					now,
					now,
					false
				}
			);
			(void)inserted;
			return ProcessResult{ std::ref(resIt->second.process), ProcessChange::IGNORED };
		}

		std::vector<ProcessInfo> chain;
		chain.reserve(kMaxAncestorHops + 1);
		chain.push_back(std::move(leafInfo));

		std::set<std::pair<uint32_t, uint64_t>> visited;
		visited.emplace(chain[0].pid, chain[0].start_time);

		uint32_t curParentPid = leafStat->parentPid;
		size_t hops = 0;

		while (curParentPid != 0 && hops < kMaxAncestorHops && !chain.back().exe_path.empty())
		{
			auto parentStat = m_probe.readStat(curParentPid);
			if (!parentStat)
			{
				break;
			}
			if (parentStat->startTime > chain.back().start_time)
			{
				break;
			}
			if (!visited.emplace(curParentPid, parentStat->startTime).second)
			{
				break;
			}

			std::optional<ProcessInfo> cachedParent;
			bool cachedIgnored = false;
			{
				std::lock_guard cacheLock(m_mutex);
				auto cachedIt = m_cache.find(curParentPid);
				if (cachedIt != m_cache.end() &&
					cachedIt->second.state != ProcessState::TERMINATED &&
					cachedIt->second.process.start_time == parentStat->startTime)
				{
					cachedParent = cachedIt->second.process;
					cachedIgnored = (cachedIt->second.state == ProcessState::IGNORED);
					if (!cachedIgnored)
					{
						cachedIt->second.lastAccess = now;
						cachedIt->second.lastVerified = now;
					}
				}
			}

			if (cachedParent.has_value())
			{
				if (cachedIgnored || IsIgnoredProcess(*cachedParent) || !SameExecutable(chain.back(), *cachedParent))
				{
					break;
				}
				chain.back().parent_pid = cachedParent->pid;
				chain.back().parent_start_time = cachedParent->start_time;
				break;
			}

			auto parentComm = m_probe.readComm(curParentPid);
			if (!parentComm)
			{
				break;
			}

			ProcessInfo parentInfo{};
			parentInfo.pid = curParentPid;
			parentInfo.start_time = parentStat->startTime;
			parentInfo.name = std::move(*parentComm);
			parentInfo.exe_path = m_probe.readExePath(curParentPid);
			parentInfo.parent_pid = 0;
			parentInfo.parent_start_time = 0;
			parentInfo.uid = m_probe.readUid(curParentPid);

			if (IsIgnoredProcess(parentInfo) || !SameExecutable(chain.back(), parentInfo))
			{
				break;
			}

			chain.back().parent_pid = parentInfo.pid;
			chain.back().parent_start_time = parentInfo.start_time;
			chain.push_back(std::move(parentInfo));

			curParentPid = parentStat->parentPid;
			++hops;
		}

		lock.lock();

		// Commit newly discovered ancestors in root-to-child order without BPF tracking.
		for (size_t idx = chain.size() - 1; idx > 0; --idx)
		{
			ProcessInfo& anc = chain[idx];
			auto ancIt = m_cache.find(anc.pid);
			if (ancIt != m_cache.end())
			{
				if (ancIt->second.state != ProcessState::TERMINATED &&
					ancIt->second.process.start_time == anc.start_time)
				{
					ancIt->second.lastAccess = now;
					continue;
				}
				m_cache.erase(ancIt);
			}

			if (outNewlyDiscoveredAncestors)
			{
				outNewlyDiscoveredAncestors->push_back(anc);
			}
			m_cache.emplace(anc.pid,
				CachedProcess
				{
					std::move(anc),
					ProcessState::RUNNING,
					now,
					now,
					false
				}
			);
		}

		ProcessInfo& leaf = chain[0];
		auto leafIt = m_cache.find(pid);
		if (leafIt != m_cache.end())
		{
			if (leafIt->second.state != ProcessState::TERMINATED &&
				leafIt->second.process.start_time == leaf.start_time)
			{
				leafIt->second.lastAccess = now;
				if (leafIt->second.state == ProcessState::IGNORED)
				{
					return ProcessResult{ std::ref(leafIt->second.process), ProcessChange::IGNORED };
				}
				if (!leafIt->second.trackedInBpf)
				{
					leafIt->second.trackedInBpf = m_tracker.TrackPid(pid);
				}
				return ProcessResult{ std::ref(leafIt->second.process), ProcessChange::EXISTING };
			}
			m_cache.erase(leafIt);
		}

		const bool tracked = m_tracker.TrackPid(pid);
		auto [resIt, inserted] = m_cache.emplace(pid,
			CachedProcess
			{
				std::move(leaf),
				ProcessState::RUNNING,
				now,
				now,
				tracked
			}
		);
		(void)inserted;

		const auto& discovered = resIt->second.process;
		const size_t ancestorCount = outNewlyDiscoveredAncestors ? outNewlyDiscoveredAncestors->size() : 0;
		LOG_DEBUG("[process] Discovered process pid={} name='{}' parent_pid={} uid={} ancestors={} tracked_bpf={}",
			discovered.pid,
			discovered.name,
			discovered.parent_pid,
			discovered.uid.has_value() ? std::to_string(*discovered.uid) : std::string("none"),
			ancestorCount,
			tracked);

		return ProcessResult{ std::ref(resIt->second.process), ProcessChange::STARTED };
	}

	void ProcessManager::SeedRecoveredProcesses(const std::vector<ProcessInfo>& recovered)
	{
		size_t trackedCount = 0;
		size_t ignoredCount = 0;
		size_t alreadyCachedCount = 0;
		{
			std::lock_guard lock(m_mutex);
			const auto now = Steady_Clock::now();
			const auto& ignored = Config::Get().ignoredProcesses;

			for (const auto& proc : recovered)
			{
				if (m_cache.find(proc.pid) != m_cache.end())
				{
					++alreadyCachedCount;
					continue;
				}

				if (ignored.count(proc.name))
				{
					m_cache.emplace(proc.pid, CachedProcess{ proc, ProcessState::IGNORED, now, now, false });
					++ignoredCount;
				}
				else
				{
					const bool tracked = m_tracker.TrackPid(proc.pid);
					m_cache.emplace(proc.pid, CachedProcess{ proc, ProcessState::RUNNING, now, now, tracked });
					++trackedCount;
				}
			}
		}

		LOG_DEBUG("[process] Seeded recovered processes total={} tracked={} ignored={} already_cached={}",
			recovered.size(), trackedCount, ignoredCount, alreadyCachedCount);
	}

	bool ProcessManager::IsPidDirectory(const std::string& name)
	{
		return !name.empty() && std::all_of(name.begin(), name.end(), ::isdigit);
	}

	std::optional<ProcessStat> ProcessManager::ParseProcessStatLine(
		const std::string& line,
		uint64_t bootTimeSeconds,
		long ticksPerSec)
	{
		if (ticksPerSec <= 0 || bootTimeSeconds == 0)
		{
			return std::nullopt;
		}

		const auto lpos = line.find('(');
		const auto rpos = line.rfind(')');
		if (lpos == std::string::npos || rpos == std::string::npos || lpos == 0 || rpos <= lpos)
		{
			return std::nullopt;
		}
		if (line[lpos - 1] != ' ' || rpos + 2 > line.size() || line[rpos + 1] != ' ')
		{
			return std::nullopt;
		}

		std::string_view pidSlice(line.data(), lpos - 1);
		while (!pidSlice.empty() && pidSlice.front() == ' ')
		{
			pidSlice.remove_prefix(1);
		}
		while (!pidSlice.empty() && pidSlice.back() == ' ')
		{
			pidSlice.remove_suffix(1);
		}

		auto pid = ParseStrictUnsigned<uint32_t>(pidSlice);
		if (!pid || *pid == 0)
		{
			return std::nullopt;
		}

		std::istringstream iss(line.substr(rpos + 2));

		std::string stateStr;
		if (!(iss >> stateStr) || stateStr.size() != 1 || std::isdigit(static_cast<unsigned char>(stateStr[0])))
		{
			return std::nullopt;
		}

		std::string ppidStr;
		if (!(iss >> ppidStr))
		{
			return std::nullopt;
		}
		auto ppid = ParseStrictUnsigned<uint32_t>(ppidStr);
		if (!ppid)
		{
			return std::nullopt;
		}

		std::string temp;
		for (int i = 2; i < 19; ++i)
		{
			if (!(iss >> temp))
			{
				return std::nullopt;
			}
		}

		std::string startStr;
		if (!(iss >> startStr))
		{
			return std::nullopt;
		}
		auto rawTicks = ParseStrictUnsigned<uint64_t>(startStr);
		if (!rawTicks)
		{
			return std::nullopt;
		}

		const uint64_t tps = static_cast<uint64_t>(ticksPerSec);
		const uint64_t startMs =
			bootTimeSeconds * 1000ULL +
			(*rawTicks / tps) * 1000ULL +
			((*rawTicks % tps) * 1000ULL) / tps;

		return ProcessStat{ *pid, *ppid, startMs };
	}

	std::optional<ProcessStat> ProcessManager::ReadProcessStat(uint32_t pid)
	{
		if (pid == 0)
		{
			return std::nullopt;
		}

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

		auto parsed = ParseProcessStatLine(line, GetBootTimeSeconds(), sysconf(_SC_CLK_TCK));
		if (!parsed || parsed->pid != pid)
		{
			return std::nullopt;
		}
		return parsed;
	}

	std::optional<uint64_t> ProcessManager::ReadProcessStartTime(uint32_t pid)
	{
		auto stat = ReadProcessStat(pid);
		if (!stat)
		{
			return std::nullopt;
		}
		return stat->startTime;
	}

	std::optional<uint32_t> ProcessManager::ReadProcessUid(uint32_t pid)
	{
		if (pid == 0)
		{
			return std::nullopt;
		}
		struct stat st {};
		const std::string procDir = "/proc/" + std::to_string(pid);
		if (::stat(procDir.c_str(), &st) != 0)
		{
			return std::nullopt;
		}
		return static_cast<uint32_t>(st.st_uid);
	}

	std::optional<std::string> ProcessManager::ReadProcessComm(uint32_t pid)
	{
		std::ifstream commFile("/proc/" + std::to_string(pid) + "/comm");
		std::string name;
		if (!commFile || !std::getline(commFile, name))
		{
			return std::nullopt;
		}
		return name;
	}

	std::string ProcessManager::ReadProcessExePath(uint32_t pid)
	{
		std::error_code ec;
		auto exePath = fs::read_symlink("/proc/" + std::to_string(pid) + "/exe", ec);
		if (!ec)
		{
			return exePath.string();
		}
		return {};
	}

	bool ProcessManager::SameExecutable(const ProcessInfo& child, const ProcessInfo& parent)
	{
		return !child.exe_path.empty() && child.exe_path == parent.exe_path;
	}

	bool ProcessManager::IsIgnoredProcess(const ProcessInfo& info)
	{
		return Config::Get().ignoredProcesses.count(info.name) > 0;
	}

	std::optional<ProcessInfo> ProcessManager::ReadProcessInfo(uint32_t pid)
	{
		// Read start_time first so short-lived exiting processes fail cleanly
		auto startTime = ReadProcessStartTime(pid);
		if (!startTime)
		{
			return std::nullopt;
		}

		auto comm = ReadProcessComm(pid);
		if (!comm)
		{
			return std::nullopt;
		}

		ProcessInfo info{};
		info.pid = pid;
		info.start_time = *startTime;
		info.name = std::move(*comm);
		info.exe_path = ReadProcessExePath(pid);
		info.uid = ReadProcessUid(pid);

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
		if (it->second.trackedInBpf)
		{
			m_tracker.UntrackPid(pid);
			it->second.trackedInBpf = false;
		}

		context.process = ProcessResult{ std::ref(it->second.process), ProcessChange::EXITED };
		LOG_DEBUG("[process] Process exited pid={} name='{}'", pid, it->second.process.name);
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
				if (cachedBtime == 0)
				{
					LOG_WARN("[process] Failed to read system boot time (btime) from /proc/stat");
				}
			});
		return cachedBtime;
	}
}

