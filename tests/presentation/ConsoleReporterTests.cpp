#include <gtest/gtest.h>

#include <config/Config.h>
#include <time/TimeUtils.h>
#include <event/NetworkEvent.h>
#include <tracker/IBpfTracker.h>
#include <ProcessManager.h>
#include <manager/FlowManager.h>
#include <pipeline/ProcessingContext.h>
#include <cache/DnsCache.h>
#include <aggregation/ProcessAggregator.h>
#include <console/ConsoleReporter.h>
#include <model/IPAddress.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
	using namespace netscope;

	class DummyTracker : public IBpfTracker
	{
	public:
		bool TrackPid(uint32_t pid) const override
		{
			std::lock_guard lock(m_mtx);
			m_tracked.push_back(pid);
			return true;
		}

		void UntrackPid(uint32_t pid) const override
		{
			std::lock_guard lock(m_mtx);
			m_untracked.push_back(pid);
		}

		size_t TrackCount(uint32_t pid) const
		{
			std::lock_guard lock(m_mtx);
			return static_cast<size_t>(std::count(m_tracked.begin(), m_tracked.end(), pid));
		}

		size_t UntrackCount(uint32_t pid) const
		{
			std::lock_guard lock(m_mtx);
			return static_cast<size_t>(std::count(m_untracked.begin(), m_untracked.end(), pid));
		}

	private:
		mutable std::mutex m_mtx;
		mutable std::vector<uint32_t> m_tracked;
		mutable std::vector<uint32_t> m_untracked;
	};

	class ScopedChild
	{
	public:
		~ScopedChild() { Stop(); }

		bool Spawn()
		{
			int fds[2]{ -1, -1 };
			if (::pipe(fds) != 0) return false;
			pid_t pid = ::fork();
			if (pid < 0)
			{
				::close(fds[0]);
				::close(fds[1]);
				return false;
			}
			if (pid == 0)
			{
				::close(fds[1]);
				char ch = 0;
				while (::read(fds[0], &ch, 1) > 0) {}
				::close(fds[0]);
				::_exit(0);
			}
			::close(fds[0]);
			m_writeFd = fds[1];
			m_pid = static_cast<uint32_t>(pid);
			return true;
		}

		void Stop()
		{
			if (m_writeFd != -1)
			{
				::close(m_writeFd);
				m_writeFd = -1;
			}
			if (m_pid > 0)
			{
				int status = 0;
				::waitpid(static_cast<pid_t>(m_pid), &status, 0);
				m_pid = 0;
			}
		}

		uint32_t Pid() const { return m_pid; }

	private:
		uint32_t m_pid = 0;
		int m_writeFd = -1;
	};

	flow::IPAddress MakeIPv4(const char* ip)
	{
		uint32_t raw = 0;
		EXPECT_EQ(::inet_pton(AF_INET, ip, &raw), 1);
		return flow::IPAddress::IPv4(raw);
	}

	NetworkEvent MakePacket(uint32_t pid, const char* dstIp, uint16_t srcPort, uint16_t dstPort, uint64_t bytes, uint32_t ifindex)
	{
		NetworkEvent ev{};
		ev.pid = pid;
		ev.tid = pid;
		ev.bytes = bytes;
		ev.type = NetworkEventType::PACKET;
		ev.direction = Direction::OUTGOING;
		ev.protocol = flow::Protocol::TCP;
		ev.family = flow::AddressFamily::IPv4;
		ev.sourceAddress = MakeIPv4("127.0.0.1");
		ev.destinationAddress = MakeIPv4(dstIp);
		ev.sourcePort = srcPort;
		ev.destinationPort = dstPort;
		ev.ifindex = ifindex;
		return ev;
	}
}

TEST(ConsoleReporterTest, ProcessAggregatorUsesReadOnlyLookupAndPreservesExitedName)
{
	Config::Initialize(Config{});

	ScopedChild child;
	ASSERT_TRUE(child.Spawn());
	const uint32_t childPid = child.Pid();

	DummyTracker tracker;
	process::ProcessManager procMgr(tracker);
	flow::FlowManager flowMgr;

	{
		NetworkEvent ev1 = MakePacket(childPid, "140.82.121.4", 41001, 443, 512, 1);
		processing::ProcessingContext ctx1(ev1);
		procMgr.Process(ctx1);
		flowMgr.Process(ctx1);

		ASSERT_TRUE(ctx1.process.has_value());
		EXPECT_EQ(tracker.TrackCount(childPid), 1u);
	}

	// Process exits cleanly
	child.Stop();
	{
		NetworkEvent exitEv{};
		exitEv.type = NetworkEventType::PROCESS_EXITED;
		exitEv.pid = childPid;
		processing::ProcessingContext exitCtx(exitEv);
		procMgr.Process(exitCtx);
		flowMgr.Process(exitCtx);
		EXPECT_EQ(tracker.UntrackCount(childPid), 1u);
	}

	// Aggregation must NOT invoke Resolve() / TrackPid() and must keep real cached name & valid ifindex
	ProcessAggregator aggregator(procMgr);
	auto flows = flowMgr.GetSnapshot();
	auto views = aggregator.Aggregate(flows);

	EXPECT_EQ(tracker.TrackCount(childPid), 1u);
	ASSERT_EQ(views.size(), 1u);
	EXPECT_EQ(views[0].pid, static_cast<pid_t>(childPid));
	EXPECT_TRUE(views[0].exited);
	EXPECT_NE(views[0].processName, "[Terminated]");
	EXPECT_FALSE(views[0].processName.empty());
	EXPECT_EQ(views[0].ifindex, 1u);
	EXPECT_EQ(views[0].closeConnections, 1u);
}

TEST(ConsoleReporterTest, ConsoleReporterRendersRatesSortingInterfacesAndFlows)
{
	Config::Initialize(Config{});

	ScopedChild p1;
	ScopedChild p2;
	ASSERT_TRUE(p1.Spawn());
	ASSERT_TRUE(p2.Spawn());

	DummyTracker tracker;
	process::ProcessManager procMgr(tracker);
	flow::FlowManager flowMgr;
	ProcessAggregator aggregator(procMgr);

	hostname::DnsCache dnsCache;
	dnsCache.Insert(MakeIPv4("140.82.121.4"), "github.com", hostname::ResolutionSource::SNI, Seconds(60));

	uint32_t validIf = ::if_nametoindex("lo");
	if (validIf == 0) validIf = 1;
	char ifBuf[IF_NAMESIZE]{};
	std::string expectedIf = (::if_indextoname(validIf, ifBuf) != nullptr) ? std::string(ifBuf) : std::to_string(validIf);

	presentation::ConsoleReporter reporter(aggregator, flowMgr, &dnsCache);

	presentation::ConsoleStatusSnapshot status{};
	status.uptimeMs = 65000;
	status.captureDegraded = true;
	status.userspaceDrops = 2;
	status.kernelDrops = 1;
	status.persistenceHealth = "RETRYING";
	status.ipcClients = 2;

	// Initial traffic: p2 has larger total than p1
	{
		NetworkEvent ev1 = MakePacket(p1.Pid(), "140.82.121.4", 42001, 443, 1024, validIf);
		processing::ProcessingContext c1(ev1);
		procMgr.Process(c1);
		flowMgr.Process(c1);

		NetworkEvent ev2 = MakePacket(p2.Pid(), "8.8.8.8", 42002, 53, 4096, validIf);
		processing::ProcessingContext c2(ev2);
		procMgr.Process(c2);
		flowMgr.Process(c2);
	}

	const std::string frame1 = reporter.RenderFrame(status, 15, /*showFlows=*/true, /*ansi=*/false);
	EXPECT_NE(frame1.find("NetScope Lite | Uptime 00:01:05 | Procs: 2 | Flows: 2 act, 0 idl"), std::string::npos);
	EXPECT_NE(frame1.find("DEGRADED(u=2,k=1)"), std::string::npos);
	EXPECT_NE(frame1.find("DB: RETRYING | IPC: 2"), std::string::npos);
	EXPECT_NE(frame1.find("IFACE"), std::string::npos);
	EXPECT_NE(frame1.find(expectedIf), std::string::npos);
	EXPECT_NE(frame1.find("github.com:443"), std::string::npos);

	// Tick 2: p1 sends new burst while p2 is idle -> p1 must sort above p2 by active throughput
	std::this_thread::sleep_for(Milliseconds(100));
	{
		NetworkEvent ev1More = MakePacket(p1.Pid(), "140.82.121.4", 42001, 443, 65536, validIf);
		processing::ProcessingContext c1b(ev1More);
		procMgr.Process(c1b);
		flowMgr.Process(c1b);
	}

	const std::string frame2 = reporter.RenderFrame(status, 15, /*showFlows=*/false, /*ansi=*/false);
	EXPECT_EQ(frame2.find("Top Active Flows:"), std::string::npos);

	const auto tableSep = frame2.find("----");
	ASSERT_NE(tableSep, std::string::npos);
	const auto posP1 = frame2.find(std::to_string(p1.Pid()), tableSep);
	const auto posP2 = frame2.find(std::to_string(p2.Pid()), tableSep);
	ASSERT_NE(posP1, std::string::npos);
	ASSERT_NE(posP2, std::string::npos);
	EXPECT_LT(posP1, posP2);
	EXPECT_TRUE(frame2.find("KB/s") != std::string::npos || frame2.find("MB/s") != std::string::npos);
}
