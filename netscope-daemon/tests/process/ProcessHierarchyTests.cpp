#include <gtest/gtest.h>

#include <ProcessManager.h>
#include <config/Config.h>
#include <event/NetworkEvent.h>
#include <model/FlowResult.h>
#include <pipeline/LifecycleContext.h>
#include <pipeline/ProcessingContext.h>
#include <time/TimeUtils.h>
#include <tracker/IBpfTracker.h>

#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace
{
	using namespace netscope;
	using namespace netscope::process;

	class ControllableBpfTracker : public IBpfTracker
	{
	public:
		bool TrackPid(uint32_t pid) const override
		{
			std::lock_guard lock(m_mutex);
			m_trackedCalls.push_back(pid);
			return m_trackShouldSucceed.load(std::memory_order_acquire);
		}

		void UntrackPid(uint32_t pid) const override
		{
			std::lock_guard lock(m_mutex);
			m_untrackedCalls.push_back(pid);
		}

		void SetTrackResult(bool succeed)
		{
			m_trackShouldSucceed.store(succeed, std::memory_order_release);
		}

		size_t TrackCount(uint32_t pid) const
		{
			std::lock_guard lock(m_mutex);
			return static_cast<size_t>(std::count(m_trackedCalls.begin(), m_trackedCalls.end(), pid));
		}

		size_t UntrackCount(uint32_t pid) const
		{
			std::lock_guard lock(m_mutex);
			return static_cast<size_t>(std::count(m_untrackedCalls.begin(), m_untrackedCalls.end(), pid));
		}

	private:
		mutable std::mutex m_mutex;
		mutable std::vector<uint32_t> m_trackedCalls;
		mutable std::vector<uint32_t> m_untrackedCalls;
		std::atomic<bool> m_trackShouldSucceed{ true };
	};

	struct FakeProcEntry
	{
		uint32_t pid = 0;
		uint32_t ppid = 0;
		uint64_t startTime = 0;
		std::string comm;
		std::string exePath;
		bool hideComm = false;
		std::optional<uint32_t> uid = 0;
	};

	class FakeProcWorld
	{
	public:
		void Set(FakeProcEntry entry)
		{
			std::lock_guard lock(m_mutex);
			m_entries[entry.pid] = std::move(entry);
		}

		void Remove(uint32_t pid)
		{
			std::lock_guard lock(m_mutex);
			m_entries.erase(pid);
		}

		void SetHookOnStat(std::function<void(uint32_t)> hook)
		{
			std::lock_guard lock(m_mutex);
			m_statHook = std::move(hook);
		}

		ProcProbe MakeProbe()
		{
			ProcProbe probe{};
			probe.readStat = [this](uint32_t pid) -> std::optional<ProcessStat>
			{
				std::function<void(uint32_t)> hook;
				std::optional<ProcessStat> out;
				{
					std::lock_guard lock(m_mutex);
					++m_statReads[pid];
					hook = m_statHook;
					auto it = m_entries.find(pid);
					if (it != m_entries.end())
					{
						out = ProcessStat{ it->second.pid, it->second.ppid, it->second.startTime };
					}
				}
				if (hook)
				{
					hook(pid);
				}
				return out;
			};
			probe.readComm = [this](uint32_t pid) -> std::optional<std::string>
			{
				std::lock_guard lock(m_mutex);
				++m_commReads[pid];
				auto it = m_entries.find(pid);
				if (it == m_entries.end() || it->second.hideComm)
				{
					return std::nullopt;
				}
				return it->second.comm;
			};
			probe.readExePath = [this](uint32_t pid) -> std::string
			{
				std::lock_guard lock(m_mutex);
				++m_exeReads[pid];
				auto it = m_entries.find(pid);
				if (it == m_entries.end())
				{
					return {};
				}
				return it->second.exePath;
			};
			probe.readUid = [this](uint32_t pid) -> std::optional<uint32_t>
			{
				std::lock_guard lock(m_mutex);
				auto it = m_entries.find(pid);
				if (it == m_entries.end())
				{
					return std::nullopt;
				}
				return it->second.uid;
			};
			return probe;
		}

		size_t StatReads(uint32_t pid) const
		{
			std::lock_guard lock(m_mutex);
			auto it = m_statReads.find(pid);
			return it != m_statReads.end() ? it->second : 0u;
		}

		size_t CommReads(uint32_t pid) const
		{
			std::lock_guard lock(m_mutex);
			auto it = m_commReads.find(pid);
			return it != m_commReads.end() ? it->second : 0u;
		}

		size_t ExeReads(uint32_t pid) const
		{
			std::lock_guard lock(m_mutex);
			auto it = m_exeReads.find(pid);
			return it != m_exeReads.end() ? it->second : 0u;
		}

	private:
		mutable std::mutex m_mutex;
		std::unordered_map<uint32_t, FakeProcEntry> m_entries;
		std::unordered_map<uint32_t, size_t> m_statReads;
		std::unordered_map<uint32_t, size_t> m_commReads;
		std::unordered_map<uint32_t, size_t> m_exeReads;
		std::function<void(uint32_t)> m_statHook;
	};

	class ProcessHierarchyTest : public ::testing::Test
	{
	protected:
		void SetUp() override
		{
			Config::Initialize(Config{});
		}

		void TearDown() override
		{
			Config::Initialize(Config{});
		}
	};

	TEST_F(ProcessHierarchyTest, ParseProcessStatLineHandlesCommWithSpacesAndParensAndZeroPpid)
	{
		// Fields: 1(pid) 2(comm) 3(S) 4(ppid) 5..21(17 fields) 22(starttime)
		const std::string line =
			"5120 (Web (Content) Worker) S 5000 5000 1000 0 -1 4194304 10 0 0 0 1 2 0 0 20 0 4 0 250 12345";
		auto parsed = ProcessManager::ParseProcessStatLine(line, 1000ULL, 100L);
		ASSERT_TRUE(parsed.has_value());
		EXPECT_EQ(parsed->pid, 5120u);
		EXPECT_EQ(parsed->parentPid, 5000u);
		EXPECT_EQ(parsed->startTime, 1002500ULL);

		const std::string initLine =
			"1 (systemd) S 0 1 1 0 -1 4194304 10 0 0 0 1 2 0 0 20 0 1 0 12 12345";
		auto parsedInit = ProcessManager::ParseProcessStatLine(initLine, 1000ULL, 100L);
		ASSERT_TRUE(parsedInit.has_value());
		EXPECT_EQ(parsedInit->pid, 1u);
		EXPECT_EQ(parsedInit->parentPid, 0u);
		EXPECT_EQ(parsedInit->startTime, 1000120ULL);
	}

	TEST_F(ProcessHierarchyTest, ParseProcessStatLineRejectsMalformedTruncatedAndNonNumericInputs)
	{
		// Missing / swapped parens or missing space delimiter
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("5120 spotify S 5000 1 2 3", 1000ULL, 100L).has_value());
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("5120 )spotify( S 5000 1", 1000ULL, 100L).has_value());
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("5120(spotify) S 5000", 1000ULL, 100L).has_value());
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("5120 (spotify)S 5000", 1000ULL, 100L).has_value());

		// Zero or negative/non-numeric pid
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("0 (bad) S 1 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 100", 1000ULL, 100L).has_value());
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("-5 (bad) S 1 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 100", 1000ULL, 100L).has_value());
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("5a (bad) S 1 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 100", 1000ULL, 100L).has_value());

		// Bad state field
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("5120 (spotify) 5 5000 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 100", 1000ULL, 100L).has_value());
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("5120 (spotify) SS 5000 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 100", 1000ULL, 100L).has_value());

		// Negative or non-numeric ppid
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("5120 (spotify) S -1 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 100", 1000ULL, 100L).has_value());
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("5120 (spotify) S 50x 1 1 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 100", 1000ULL, 100L).has_value());

		// Truncated (< 22 fields)
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("5120 (spotify) S 5000 5000 1000", 1000ULL, 100L).has_value());

		// Non-numeric / negative starttime
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("5120 (spotify) S 5000 5000 1000 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 -99", 1000ULL, 100L).has_value());
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine("5120 (spotify) S 5000 5000 1000 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 99xyz", 1000ULL, 100L).has_value());

		// Invalid system parameters
		const std::string valid = "5120 (spotify) S 5000 5000 1000 0 -1 0 0 0 0 0 0 0 0 0 20 0 1 0 250";
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine(valid, 0ULL, 100L).has_value());
		EXPECT_FALSE(ProcessManager::ParseProcessStatLine(valid, 1000ULL, 0L).has_value());
	}

	TEST_F(ProcessHierarchyTest, DiscoversSameExeHierarchyRootToChildAndReusesCachedAncestors)
	{
		FakeProcWorld world;
		world.Set({ 1000, 1, 50, "systemd", "/usr/lib/systemd/systemd" });
		world.Set({ 5000, 1000, 100, "spotify", "/usr/share/spotify/spotify" });
		world.Set({ 5050, 5000, 200, "spotify", "/usr/share/spotify/spotify" });
		world.Set({ 5120, 5050, 300, "spotify", "/usr/share/spotify/spotify" });
		world.Set({ 5145, 5050, 350, "spotify", "/usr/share/spotify/spotify" });

		ControllableBpfTracker tracker;
		ProcessManager procMgr(tracker, world.MakeProbe());

		auto resC1 = procMgr.ResolveWithLineage(5120);
		ASSERT_TRUE(resC1.has_value());
		EXPECT_EQ(resC1->primary.change, ProcessChange::STARTED);
		EXPECT_EQ(resC1->primary.GetProcess().pid, 5120u);
		EXPECT_EQ(resC1->primary.GetProcess().parent_pid, 5050u);
		EXPECT_EQ(resC1->primary.GetProcess().parent_start_time, 200u);

		// Ancestors returned in root-to-child order: 5000 (A) -> 5050 (B)
		ASSERT_EQ(resC1->newlyDiscoveredAncestors.size(), 2u);
		EXPECT_EQ(resC1->newlyDiscoveredAncestors[0].pid, 5000u);
		EXPECT_EQ(resC1->newlyDiscoveredAncestors[0].parent_pid, 0u);
		EXPECT_EQ(resC1->newlyDiscoveredAncestors[0].parent_start_time, 0u);
		EXPECT_EQ(resC1->newlyDiscoveredAncestors[1].pid, 5050u);
		EXPECT_EQ(resC1->newlyDiscoveredAncestors[1].parent_pid, 5000u);
		EXPECT_EQ(resC1->newlyDiscoveredAncestors[1].parent_start_time, 100u);

		// Only leaf 5120 was added to BPF tracking; silent ancestors keep trackedInBpf=false
		EXPECT_EQ(tracker.TrackCount(5120), 1u);
		EXPECT_EQ(tracker.TrackCount(5050), 0u);
		EXPECT_EQ(tracker.TrackCount(5000), 0u);
		ASSERT_TRUE(procMgr.TryGetCached(5000).has_value());
		EXPECT_FALSE(procMgr.TryGetCached(5000)->trackedInBpf);
		ASSERT_TRUE(procMgr.TryGetCached(5050).has_value());
		EXPECT_FALSE(procMgr.TryGetCached(5050)->trackedInBpf);
		ASSERT_TRUE(procMgr.TryGetCached(5120).has_value());
		EXPECT_TRUE(procMgr.TryGetCached(5120)->trackedInBpf);

		// Sibling 5145 reuses cached 5050 after verifying live start_time without re-climbing 5000 or duplicating ancestors
		const size_t statReads5000Before = world.StatReads(5000);
		const size_t commReads5050Before = world.CommReads(5050);
		auto resC2 = procMgr.ResolveWithLineage(5145);
		ASSERT_TRUE(resC2.has_value());
		EXPECT_EQ(resC2->primary.GetProcess().parent_pid, 5050u);
		EXPECT_EQ(resC2->primary.GetProcess().parent_start_time, 200u);
		EXPECT_TRUE(resC2->newlyDiscoveredAncestors.empty());
		EXPECT_EQ(world.StatReads(5000), statReads5000Before);
		EXPECT_EQ(world.CommReads(5050), commReads5050Before);
	}

	TEST_F(ProcessHierarchyTest, StopsAtMismatchedOrUnreadableExeWithoutCommFallback)
	{
		FakeProcWorld world;
		world.Set({ 100, 1, 10, "bash", "/usr/bin/bash" });
		world.Set({ 200, 100, 20, "curl", "/usr/bin/curl" });
		// Same comm "worker", but unreadable exe_path on child/parent -> must NOT fallback to comm matching
		world.Set({ 300, 1, 30, "worker", "" });
		world.Set({ 301, 300, 40, "worker", "" });
		world.Set({ 400, 1, 50, "worker", "/usr/bin/worker" });
		world.Set({ 401, 400, 60, "worker", "" });

		ControllableBpfTracker tracker;
		ProcessManager procMgr(tracker, world.MakeProbe());

		auto diffExe = procMgr.ResolveWithLineage(200);
		ASSERT_TRUE(diffExe.has_value());
		EXPECT_EQ(diffExe->primary.GetProcess().parent_pid, 0u);
		EXPECT_EQ(diffExe->primary.GetProcess().parent_start_time, 0u);
		EXPECT_TRUE(diffExe->newlyDiscoveredAncestors.empty());

		auto bothEmpty = procMgr.ResolveWithLineage(301);
		ASSERT_TRUE(bothEmpty.has_value());
		EXPECT_EQ(bothEmpty->primary.GetProcess().parent_pid, 0u);
		EXPECT_EQ(bothEmpty->primary.GetProcess().parent_start_time, 0u);
		EXPECT_TRUE(bothEmpty->newlyDiscoveredAncestors.empty());

		auto childEmpty = procMgr.ResolveWithLineage(401);
		ASSERT_TRUE(childEmpty.has_value());
		EXPECT_EQ(childEmpty->primary.GetProcess().parent_pid, 0u);
		EXPECT_EQ(childEmpty->primary.GetProcess().parent_start_time, 0u);
		EXPECT_TRUE(childEmpty->newlyDiscoveredAncestors.empty());
	}

	TEST_F(ProcessHierarchyTest, StopsAtIgnoredAncestorBoundaryWithoutClimbingAbove)
	{
		Config cfg{};
		cfg.ignoredProcesses.insert("ignored-helper");
		Config::Initialize(cfg);

		FakeProcWorld world;
		world.Set({ 10, 1, 10, "app", "/opt/app/bin" });
		world.Set({ 20, 10, 20, "ignored-helper", "/opt/app/bin" });
		world.Set({ 30, 20, 30, "app", "/opt/app/bin" });

		ControllableBpfTracker tracker;
		ProcessManager procMgr(tracker, world.MakeProbe());

		auto res = procMgr.ResolveWithLineage(30);
		ASSERT_TRUE(res.has_value());
		EXPECT_EQ(res->primary.change, ProcessChange::STARTED);
		EXPECT_EQ(res->primary.GetProcess().parent_pid, 0u);
		EXPECT_EQ(res->primary.GetProcess().parent_start_time, 0u);
		EXPECT_TRUE(res->newlyDiscoveredAncestors.empty());
		EXPECT_FALSE(procMgr.TryGetCached(10).has_value());
	}

	TEST_F(ProcessHierarchyTest, EnforcesMaxDepthEightAncestorsAndNineTotalNodes)
	{
		FakeProcWorld world;
		// Chain 1 -> 2 -> 3 -> 4 -> 5 -> 6 -> 7 -> 8 -> 9 -> 10 -> 11 (leaf)
		for (uint32_t pid = 1; pid <= 11; ++pid)
		{
			world.Set({ pid, pid - 1, pid * 10ULL, "node", "/opt/app/node" });
		}

		ControllableBpfTracker tracker;
		ProcessManager procMgr(tracker, world.MakeProbe());

		auto res = procMgr.ResolveWithLineage(11);
		ASSERT_TRUE(res.has_value());
		ASSERT_EQ(res->newlyDiscoveredAncestors.size(), ProcessManager::kMaxAncestorHops); // 8
		EXPECT_EQ(res->newlyDiscoveredAncestors.front().pid, 3u);
		EXPECT_EQ(res->newlyDiscoveredAncestors.front().parent_pid, 0u);
		EXPECT_EQ(res->newlyDiscoveredAncestors.front().parent_start_time, 0u);
		EXPECT_EQ(res->newlyDiscoveredAncestors.back().pid, 10u);
		EXPECT_EQ(res->primary.GetProcess().parent_pid, 10u);
		EXPECT_FALSE(procMgr.TryGetCached(2).has_value());
		EXPECT_FALSE(procMgr.TryGetCached(1).has_value());
	}

	TEST_F(ProcessHierarchyTest, RejectsStaleCachedAncestorWhenPidIsReusedAndGuardsCycles)
	{
		FakeProcWorld world;
		world.Set({ 500, 1, 100, "spotify", "/usr/share/spotify/spotify" });
		world.Set({ 900, 500, 400, "spotify", "/usr/share/spotify/spotify" });

		ControllableBpfTracker tracker;
		ProcessManager procMgr(tracker, world.MakeProbe());

		// Cache A (pid=500, start=100)
		ASSERT_TRUE(procMgr.Resolve(500).has_value());

		// A dies and OS reuses pid=500 for new process B (start=300, same exe) before 1s cache verification elapsed.
		// Even though 100 <= 400, live start=300 != 100, so C must link to (500, 300), never stale (500, 100).
		world.Set({ 500, 1, 300, "spotify", "/usr/share/spotify/spotify" });

		auto resC = procMgr.ResolveWithLineage(900);
		ASSERT_TRUE(resC.has_value());
		EXPECT_EQ(resC->primary.GetProcess().parent_pid, 500u);
		EXPECT_EQ(resC->primary.GetProcess().parent_start_time, 300u);
		ASSERT_EQ(resC->newlyDiscoveredAncestors.size(), 1u);
		EXPECT_EQ(resC->newlyDiscoveredAncestors[0].start_time, 300u);

		// Different-exe reused PID stops cleanly with (0, 0)
		world.Set({ 550, 1, 100, "spotify", "/usr/share/spotify/spotify" });
		ASSERT_TRUE(procMgr.Resolve(550).has_value());
		world.Set({ 550, 1, 300, "curl", "/usr/bin/curl" });
		world.Set({ 901, 550, 400, "spotify", "/usr/share/spotify/spotify" });
		auto resDiffReuse = procMgr.ResolveWithLineage(901);
		ASSERT_TRUE(resDiffReuse.has_value());
		EXPECT_EQ(resDiffReuse->primary.GetProcess().parent_pid, 0u);
		EXPECT_EQ(resDiffReuse->primary.GetProcess().parent_start_time, 0u);
		EXPECT_TRUE(resDiffReuse->newlyDiscoveredAncestors.empty());

		// Parent start time > child start time must also stop cleanly
		world.Set({ 700, 1, 9999, "spotify", "/usr/share/spotify/spotify" });
		world.Set({ 701, 700, 500, "spotify", "/usr/share/spotify/spotify" });
		auto resFutureParent = procMgr.ResolveWithLineage(701);
		ASSERT_TRUE(resFutureParent.has_value());
		EXPECT_EQ(resFutureParent->primary.GetProcess().parent_pid, 0u);

		// Self-loop / cycle guard via (pid, start_time)
		world.Set({ 800, 800, 600, "spotify", "/usr/share/spotify/spotify" });
		auto resSelfLoop = procMgr.ResolveWithLineage(800);
		ASSERT_TRUE(resSelfLoop.has_value());
		EXPECT_EQ(resSelfLoop->primary.GetProcess().parent_pid, 0u);
	}

	TEST_F(ProcessHierarchyTest, HandlesParentDisappearingMidInspectionWithoutFailingChild)
	{
		FakeProcWorld world;
		world.Set({ 500, 1, 100, "spotify", "/usr/share/spotify/spotify", /*hideComm=*/true });
		world.Set({ 502, 500, 300, "spotify", "/usr/share/spotify/spotify" });

		ControllableBpfTracker tracker;
		ProcessManager procMgr(tracker, world.MakeProbe());

		auto res = procMgr.ResolveWithLineage(502);
		ASSERT_TRUE(res.has_value());
		EXPECT_EQ(res->primary.change, ProcessChange::STARTED);
		EXPECT_EQ(res->primary.GetProcess().parent_pid, 0u);
		EXPECT_EQ(res->primary.GetProcess().parent_start_time, 0u);
		EXPECT_TRUE(res->newlyDiscoveredAncestors.empty());
	}

	TEST_F(ProcessHierarchyTest, LazyBpfTrackingRetriesOnFailureAndUntracksOnceOnExit)
	{
		FakeProcWorld world;
		world.Set({ 5000, 1, 100, "spotify", "/usr/share/spotify/spotify" });
		world.Set({ 5050, 5000, 200, "spotify", "/usr/share/spotify/spotify" });
		world.Set({ 5120, 5050, 300, "spotify", "/usr/share/spotify/spotify" });

		ControllableBpfTracker tracker;
		ProcessManager procMgr(tracker, world.MakeProbe());

		// 1. Discover A (5000) and B (5050) as zero-socket ancestors via child C (5120)
		auto resC = procMgr.ResolveWithLineage(5120);
		ASSERT_TRUE(resC.has_value());
		ASSERT_TRUE(procMgr.TryGetCached(5000).has_value());
		EXPECT_FALSE(procMgr.TryGetCached(5000)->trackedInBpf);
		EXPECT_EQ(tracker.TrackCount(5000), 0u);

		// 2. A later emits traffic while TrackPid fails -> trackedInBpf remains false for retry
		tracker.SetTrackResult(false);
		auto resA1 = procMgr.Resolve(5000);
		ASSERT_TRUE(resA1.has_value());
		EXPECT_EQ(resA1->change, ProcessChange::EXISTING);
		EXPECT_EQ(tracker.TrackCount(5000), 1u);
		EXPECT_FALSE(procMgr.TryGetCached(5000)->trackedInBpf);

		// 3. TrackPid succeeds on retry -> trackedInBpf becomes true
		tracker.SetTrackResult(true);
		auto resA2 = procMgr.Resolve(5000);
		ASSERT_TRUE(resA2.has_value());
		EXPECT_EQ(resA2->change, ProcessChange::EXISTING);
		EXPECT_EQ(tracker.TrackCount(5000), 2u);
		EXPECT_TRUE(procMgr.TryGetCached(5000)->trackedInBpf);

		// 4. Subsequent packets for A do not call TrackPid again
		auto resA3 = procMgr.Resolve(5000);
		ASSERT_TRUE(resA3.has_value());
		EXPECT_EQ(tracker.TrackCount(5000), 2u);

		// 5. A exits via PROCESS_EXITED, and B exits without ever having generated traffic -> lifecycle scan runs too
		world.Remove(5000);
		world.Remove(5050);

		NetworkEvent exitEv{};
		exitEv.type = NetworkEventType::PROCESS_EXITED;
		exitEv.pid = 5000;
		processing::ProcessingContext exitCtx(exitEv);
		procMgr.Process(exitCtx);
		ASSERT_TRUE(exitCtx.process.has_value());
		EXPECT_EQ(exitCtx.process->change, ProcessChange::EXITED);
		EXPECT_EQ(tracker.UntrackCount(5000), 1u);
		EXPECT_FALSE(procMgr.TryGetCached(5000)->trackedInBpf);

		// Lifecycle scan runs afterwards: must NOT double-untrack 5000, and must NOT call UntrackPid on zero-socket 5050
		processing::LifecycleContext lifeCtx(Steady_Clock::now());
		procMgr.Process(lifeCtx);
		EXPECT_EQ(tracker.UntrackCount(5000), 1u);
		EXPECT_EQ(tracker.UntrackCount(5050), 0u);
		EXPECT_EQ(lifeCtx.exitedProcess.size(), 1u);
		EXPECT_EQ(lifeCtx.exitedProcess[0].GetProcess().pid, 5050u);

		// Reverse exit order for 5120: lifecycle scan detects exit first, then late PROCESS_EXITED arrives -> UntrackPid once
		world.Remove(5120);
		processing::LifecycleContext lifeCtx2(Steady_Clock::now());
		procMgr.Process(lifeCtx2);
		EXPECT_EQ(tracker.UntrackCount(5120), 1u);
		EXPECT_FALSE(procMgr.TryGetCached(5120)->trackedInBpf);

		NetworkEvent lateExitEv{};
		lateExitEv.type = NetworkEventType::PROCESS_EXITED;
		lateExitEv.pid = 5120;
		processing::ProcessingContext lateExitCtx(lateExitEv);
		procMgr.Process(lateExitCtx);
		EXPECT_FALSE(lateExitCtx.process.has_value());
		EXPECT_EQ(tracker.UntrackCount(5120), 1u);
	}

	TEST_F(ProcessHierarchyTest, DoesNotHoldCacheMutexAcrossProcReads)
	{
		FakeProcWorld world;
		world.Set({ 100, 1, 10, "app", "/opt/app" });
		world.Set({ 101, 100, 20, "app", "/opt/app" });

		ControllableBpfTracker tracker;
		ProcessManager procMgr(tracker, world.MakeProbe());

		bool reentrantProbeSucceeded = false;
		world.SetHookOnStat([&](uint32_t pid)
			{
				if (pid == 100)
				{
					// Would deadlock immediately if m_mutex were held during /proc ancestor reads
					EXPECT_FALSE(procMgr.TryGetCached(999999).has_value());
					reentrantProbeSucceeded = true;
				}
			});

		ASSERT_TRUE(procMgr.Resolve(101).has_value());
		EXPECT_TRUE(reentrantProbeSucceeded);
	}

	TEST_F(ProcessHierarchyTest, PopulatesProcessingContextWithOrderedAncestorsAndDropsIgnored)
	{
		Config cfg{};
		cfg.ignoredProcesses.insert("noisy");
		Config::Initialize(cfg);

		FakeProcWorld world;
		world.Set({ 10, 1, 10, "app", "/opt/app" });
		world.Set({ 20, 10, 20, "app", "/opt/app" });
		world.Set({ 30, 1, 30, "noisy", "/opt/noisy" });

		ControllableBpfTracker tracker;
		ProcessManager procMgr(tracker, world.MakeProbe());

		NetworkEvent ev{};
		ev.type = NetworkEventType::PACKET;
		ev.pid = 20;
		processing::ProcessingContext ctx(ev);
		procMgr.Process(ctx);

		EXPECT_FALSE(ctx.drop);
		ASSERT_TRUE(ctx.process.has_value());
		EXPECT_EQ(ctx.process->GetProcess().pid, 20u);
		ASSERT_EQ(ctx.newlyDiscoveredAncestors.size(), 1u);
		EXPECT_EQ(ctx.newlyDiscoveredAncestors[0].pid, 10u);

		NetworkEvent ignoredEv{};
		ignoredEv.type = NetworkEventType::PACKET;
		ignoredEv.pid = 30;
		processing::ProcessingContext ignoredCtx(ignoredEv);
		procMgr.Process(ignoredCtx);

		EXPECT_TRUE(ignoredCtx.drop);
		EXPECT_FALSE(ignoredCtx.process.has_value());
		EXPECT_TRUE(ignoredCtx.newlyDiscoveredAncestors.empty());
	}

	TEST_F(ProcessHierarchyTest, LiveProcReadProcessStatMatchesWrapperAndParentPid)
	{
		int pipeFds[2]{};
		ASSERT_EQ(pipe(pipeFds), 0);

		pid_t pid = fork();
		ASSERT_GE(pid, 0);
		if (pid == 0)
		{
			close(pipeFds[1]);
			char ch = 0;
			ssize_t r = read(pipeFds[0], &ch, 1);
			(void)r;
			close(pipeFds[0]);
			_exit(0);
		}

		close(pipeFds[0]);
		const uint32_t childPid = static_cast<uint32_t>(pid);
		auto stat = ProcessManager::ReadProcessStat(childPid);
		auto startOnly = ProcessManager::ReadProcessStartTime(childPid);
		auto uid = ProcessManager::ReadProcessUid(childPid);
		auto fullInfo = ProcessManager::ReadProcessInfo(childPid);

		close(pipeFds[1]);
		int status = 0;
		waitpid(pid, &status, 0);

		ASSERT_TRUE(stat.has_value());
		ASSERT_TRUE(startOnly.has_value());
		ASSERT_TRUE(uid.has_value());
		ASSERT_TRUE(fullInfo.has_value());
		EXPECT_EQ(stat->pid, childPid);
		EXPECT_EQ(stat->parentPid, static_cast<uint32_t>(getpid()));
		EXPECT_EQ(stat->startTime, *startOnly);
		EXPECT_EQ(*uid, static_cast<uint32_t>(::geteuid()));
		EXPECT_EQ(fullInfo->uid, uid);
	}

	TEST_F(ProcessHierarchyTest, ResolvesUidDeterministicallyAndKeepsFailedUidProbeUnknown)
	{
		FakeProcWorld world;
		world.Set({ 100, 1, 10, "sshd", "/usr/sbin/sshd", false, 0u });
		world.Set({ 101, 100, 20, "sshd", "/usr/sbin/sshd", false, 1000u });
		world.Set({ 102, 1, 30, "opaque", "/usr/bin/opaque", false, std::nullopt });

		ControllableBpfTracker tracker;
		ProcessManager procMgr(tracker, world.MakeProbe());

		auto resChild = procMgr.ResolveWithLineage(101);
		ASSERT_TRUE(resChild.has_value());
		EXPECT_EQ(resChild->primary.GetProcess().uid, std::optional<uint32_t>(1000u));
		ASSERT_EQ(resChild->newlyDiscoveredAncestors.size(), 1u);
		EXPECT_EQ(resChild->newlyDiscoveredAncestors[0].uid, std::optional<uint32_t>(0u));

		// Failed/unavailable UID probe must stay std::nullopt (unknown), never default to root (0).
		auto resUnknown = procMgr.ResolveWithLineage(102);
		ASSERT_TRUE(resUnknown.has_value());
		EXPECT_FALSE(resUnknown->primary.GetProcess().uid.has_value());
	}
}
