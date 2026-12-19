#include <gtest/gtest.h>

#include <ProcessManager.h>
#include <activity/DomainEvent.h>
#include <config/Config.h>
#include <coordinator/NetworkCoordinator.h>
#include <event/IOrderedEventSubscriber.h>
#include <event/NetworkEvent.h>
#include <manager/FlowManager.h>
#include <model/Flow.h>
#include <model/FlowSnapshot.h>
#include <net/InterfaceResolver.h>
#include <pipeline/LifecycleContext.h>
#include <pipeline/ProcessingContext.h>
#include <pipeline/ProcessingPipeline.h>
#include <time/TimeUtils.h>
#include <tracker/IBpfTracker.h>

#include <arpa/inet.h>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace
{
	using namespace netscope;
	using namespace netscope::processing;

	class Stage2DummyTracker : public IBpfTracker
	{
	public:
		bool TrackPid(uint32_t) const override { return true; }
		void UntrackPid(uint32_t) const override {}
	};

	class RecordingSubscriber : public core::IOrderedEventSubscriber
	{
	public:
		void OnOrderedEvent(const SequencedEvent& event) override
		{
			std::lock_guard lock(m_mutex);
			m_events.push_back(event);
		}

		std::vector<SequencedEvent> TakeEvents()
		{
			std::lock_guard lock(m_mutex);
			std::vector<SequencedEvent> out = std::move(m_events);
			m_events.clear();
			return out;
		}

	private:
		std::mutex m_mutex;
		std::vector<SequencedEvent> m_events;
	};

	struct FakeProcNode
	{
		uint32_t pid = 0;
		uint32_t ppid = 0;
		uint64_t startTime = 0;
		std::string comm;
		std::string exePath;
		std::optional<uint32_t> uid = 0;
	};

	process::ProcProbe MakeFakeProbe(std::unordered_map<uint32_t, FakeProcNode>& nodes, std::mutex& mtx)
	{
		process::ProcProbe probe{};
		probe.readStat = [&](uint32_t pid) -> std::optional<process::ProcessStat>
		{
			std::lock_guard lock(mtx);
			auto it = nodes.find(pid);
			if (it == nodes.end()) return std::nullopt;
			return process::ProcessStat{ it->second.pid, it->second.ppid, it->second.startTime };
		};
		probe.readComm = [&](uint32_t pid) -> std::optional<std::string>
		{
			std::lock_guard lock(mtx);
			auto it = nodes.find(pid);
			if (it == nodes.end()) return std::nullopt;
			return it->second.comm;
		};
		probe.readExePath = [&](uint32_t pid) -> std::string
		{
			std::lock_guard lock(mtx);
			auto it = nodes.find(pid);
			if (it == nodes.end()) return {};
			return it->second.exePath;
		};
		probe.readUid = [&](uint32_t pid) -> std::optional<uint32_t>
		{
			std::lock_guard lock(mtx);
			auto it = nodes.find(pid);
			if (it == nodes.end()) return std::nullopt;
			return it->second.uid;
		};
		return probe;
	}

	flow::IPAddress MakeIPv4(const char* dotted)
	{
		uint32_t raw = 0;
		EXPECT_EQ(inet_pton(AF_INET, dotted, &raw), 1);
		return flow::IPAddress::IPv4(raw);
	}

	NetworkEvent MakePacketEvent(uint32_t pid, uint16_t srcPort, uint64_t bytes = 128)
	{
		NetworkEvent ev{};
		ev.pid = pid;
		ev.tid = pid;
		ev.bytes = bytes;
		ev.type = NetworkEventType::PACKET;
		ev.protocol = flow::Protocol::TCP;
		ev.direction = Direction::OUTGOING;
		ev.family = flow::AddressFamily::IPv4;
		ev.sourcePort = srcPort;
		ev.destinationPort = 443;
		ev.sourceAddress = MakeIPv4("10.0.0.2");
		ev.destinationAddress = MakeIPv4("93.184.216.34");
		ev.ifindex = 2;
		return ev;
	}

	class NetworkCoordinatorHierarchyTest : public ::testing::Test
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

	TEST_F(NetworkCoordinatorHierarchyTest, PublishesRootToChildDiscoveriesBeforeFlowCreatedAndAvoidsDuplicates)
	{
		std::mutex mtx;
		std::unordered_map<uint32_t, FakeProcNode> world = {
			{ 1000, { 1000, 1, 50, "systemd", "/usr/lib/systemd/systemd" } },
			{ 5000, { 5000, 1000, 100, "spotify", "/usr/share/spotify/spotify" } },
			{ 5050, { 5050, 5000, 200, "spotify", "/usr/share/spotify/spotify" } },
			{ 5120, { 5120, 5050, 300, "spotify", "/usr/share/spotify/spotify" } },
			{ 5145, { 5145, 5050, 350, "spotify", "/usr/share/spotify/spotify" } }
		};

		Stage2DummyTracker tracker;
		process::ProcessManager procMgr(tracker, MakeFakeProbe(world, mtx));
		flow::FlowManager flowMgr;
		NetworkCoordinator coord;
		RecordingSubscriber sub;
		coord.SubscribeOrdered(sub);

		ProcessingPipeline pipeline(coord);
		pipeline.AddStage(procMgr);
		pipeline.AddStage(flowMgr);

		// 1. Child C (5120) discovers A (5000) -> B (5050) -> C (5120) then FlowCreated(5120)
		pipeline.Process(MakePacketEvent(5120, 41001, 256));
		auto evs1 = sub.TakeEvents();
		ASSERT_EQ(evs1.size(), 4u);

		EXPECT_EQ(evs1[0].seq, 1u);
		ASSERT_TRUE(std::holds_alternative<ProcessDiscoveredEvent>(evs1[0].event));
		EXPECT_EQ(std::get<ProcessDiscoveredEvent>(evs1[0].event).processInfo.pid, 5000u);
		EXPECT_EQ(std::get<ProcessDiscoveredEvent>(evs1[0].event).processInfo.parent_pid, 0u);

		EXPECT_EQ(evs1[1].seq, 2u);
		ASSERT_TRUE(std::holds_alternative<ProcessDiscoveredEvent>(evs1[1].event));
		EXPECT_EQ(std::get<ProcessDiscoveredEvent>(evs1[1].event).processInfo.pid, 5050u);
		EXPECT_EQ(std::get<ProcessDiscoveredEvent>(evs1[1].event).processInfo.parent_pid, 5000u);

		EXPECT_EQ(evs1[2].seq, 3u);
		ASSERT_TRUE(std::holds_alternative<ProcessDiscoveredEvent>(evs1[2].event));
		EXPECT_EQ(std::get<ProcessDiscoveredEvent>(evs1[2].event).processInfo.pid, 5120u);
		EXPECT_EQ(std::get<ProcessDiscoveredEvent>(evs1[2].event).processInfo.parent_pid, 5050u);

		EXPECT_EQ(evs1[3].seq, 4u);
		ASSERT_TRUE(std::holds_alternative<FlowCreatedEvent>(evs1[3].event));
		EXPECT_EQ(std::get<FlowCreatedEvent>(evs1[3].event).flowSnapshot.pid, 5120u);
		EXPECT_EQ(std::get<FlowCreatedEvent>(evs1[3].event).process.pid, 5120u);
		EXPECT_EQ(std::get<FlowCreatedEvent>(evs1[3].event).process.parent_pid, 5050u);

		// 2. Second packet on 5120 emits ONLY FlowUpdated (preserving process_start_time & uid)
		pipeline.Process(MakePacketEvent(5120, 41001, 128));
		auto evs2 = sub.TakeEvents();
		ASSERT_EQ(evs2.size(), 1u);
		EXPECT_EQ(evs2[0].seq, 5u);
		ASSERT_TRUE(std::holds_alternative<FlowUpdatedEvent>(evs2[0].event));
		EXPECT_EQ(std::get<FlowUpdatedEvent>(evs2[0].event).flowSnapshot.process_start_time, 300u);
		EXPECT_EQ(std::get<FlowUpdatedEvent>(evs2[0].event).flowSnapshot.uid, std::optional<uint32_t>(0u));

		// 3. Sibling 5145 under cached 5050 emits ONLY ProcessDiscovered(5145) + FlowCreated(5145)
		pipeline.Process(MakePacketEvent(5145, 41002, 512));
		auto evs3 = sub.TakeEvents();
		ASSERT_EQ(evs3.size(), 2u);
		EXPECT_EQ(evs3[0].seq, 6u);
		ASSERT_TRUE(std::holds_alternative<ProcessDiscoveredEvent>(evs3[0].event));
		EXPECT_EQ(std::get<ProcessDiscoveredEvent>(evs3[0].event).processInfo.pid, 5145u);
		EXPECT_EQ(std::get<ProcessDiscoveredEvent>(evs3[0].event).processInfo.parent_pid, 5050u);

		EXPECT_EQ(evs3[1].seq, 7u);
		ASSERT_TRUE(std::holds_alternative<FlowCreatedEvent>(evs3[1].event));
		EXPECT_EQ(std::get<FlowCreatedEvent>(evs3[1].event).flowSnapshot.pid, 5145u);

		// 4. Silent ancestor 5000 later generates traffic -> no duplicate ProcessDiscovered(5000)
		pipeline.Process(MakePacketEvent(5000, 41003, 64));
		auto evs4 = sub.TakeEvents();
		ASSERT_EQ(evs4.size(), 1u);
		EXPECT_EQ(evs4[0].seq, 8u);
		ASSERT_TRUE(std::holds_alternative<FlowCreatedEvent>(evs4[0].event));
		EXPECT_EQ(std::get<FlowCreatedEvent>(evs4[0].event).flowSnapshot.pid, 5000u);
	}

	TEST_F(NetworkCoordinatorHierarchyTest, PublishesProcessDiscoveredBeforeFlowUpdatedAndFlowResumed)
	{
		NetworkCoordinator coord;
		RecordingSubscriber sub;
		coord.SubscribeOrdered(sub);

		process::ProcessInfo parent{};
		parent.pid = 7000;
		parent.start_time = 100;
		parent.name = "chrome";
		parent.exe_path = "/opt/google/chrome/chrome";

		process::ProcessInfo child{};
		child.pid = 7010;
		child.start_time = 200;
		child.parent_pid = 7000;
		child.parent_start_time = 100;
		child.name = "chrome";
		child.exe_path = "/opt/google/chrome/chrome";

		// Verify FlowChange::UPDATED case
		{
			NetworkEvent ev = MakePacketEvent(7010, 42001, 100);
			flow::FlowSnapshot snap(ev);
			snap.flow_id = 1;
			snap.key = flow::FlowKey::Create(snap.source, snap.destination, snap.protocol);
			snap.state = flow::FlowState::ACTIVE;

			ProcessingContext ctx(ev);
			ctx.newlyDiscoveredAncestors = { parent };
			ctx.process = process::ProcessResult{ std::cref(child), process::ProcessChange::STARTED };
			ctx.flow = flow::FlowResult{ snap, flow::FlowChange::UPDATED };
			coord.Coordinate(ctx);

			auto evs = sub.TakeEvents();
			ASSERT_EQ(evs.size(), 3u);
			ASSERT_TRUE(std::holds_alternative<ProcessDiscoveredEvent>(evs[0].event));
			EXPECT_EQ(std::get<ProcessDiscoveredEvent>(evs[0].event).processInfo.pid, 7000u);
			ASSERT_TRUE(std::holds_alternative<ProcessDiscoveredEvent>(evs[1].event));
			EXPECT_EQ(std::get<ProcessDiscoveredEvent>(evs[1].event).processInfo.pid, 7010u);
			ASSERT_TRUE(std::holds_alternative<FlowUpdatedEvent>(evs[2].event));
			EXPECT_LT(evs[0].seq, evs[1].seq);
			EXPECT_LT(evs[1].seq, evs[2].seq);
		}

		// Verify FlowChange::RESUMED case
		{
			NetworkEvent ev = MakePacketEvent(7010, 42002, 200);
			flow::FlowSnapshot snap(ev);
			snap.flow_id = 2;
			snap.key = flow::FlowKey::Create(snap.source, snap.destination, snap.protocol);
			snap.state = flow::FlowState::ACTIVE;

			ProcessingContext ctx(ev);
			ctx.newlyDiscoveredAncestors = { parent };
			ctx.process = process::ProcessResult{ std::cref(child), process::ProcessChange::STARTED };
			ctx.flow = flow::FlowResult{ snap, flow::FlowChange::RESUMED };
			coord.Coordinate(ctx);

			auto evs = sub.TakeEvents();
			ASSERT_EQ(evs.size(), 3u);
			ASSERT_TRUE(std::holds_alternative<ProcessDiscoveredEvent>(evs[0].event));
			EXPECT_EQ(std::get<ProcessDiscoveredEvent>(evs[0].event).processInfo.pid, 7000u);
			ASSERT_TRUE(std::holds_alternative<ProcessDiscoveredEvent>(evs[1].event));
			EXPECT_EQ(std::get<ProcessDiscoveredEvent>(evs[1].event).processInfo.pid, 7010u);
			ASSERT_TRUE(std::holds_alternative<FlowUpdatedEvent>(evs[2].event));
			EXPECT_LT(evs[0].seq, evs[1].seq);
			EXPECT_LT(evs[1].seq, evs[2].seq);
		}
	}

	TEST_F(NetworkCoordinatorHierarchyTest, ResolvesUnresolvedUdpIfindexBeforePublishingToCoordinator)
	{
		std::mutex mtx;
		std::unordered_map<uint32_t, FakeProcNode> world = {
			{ 11417, { 11417, 1, 100, "firefox", "/usr/bin/firefox" } }
		};
		Stage2DummyTracker tracker;
		process::ProcessManager procMgr(tracker, MakeFakeProbe(world, mtx));

		int probeCalls = 0;
		flow::InterfaceResolver resolver([&](const flow::IPAddress& dst) -> uint32_t
			{
				++probeCalls;
				EXPECT_EQ(dst, MakeIPv4("34.54.185.247"));
				return 2u;
			});
		flow::FlowManager flowMgr(std::move(resolver));

		NetworkCoordinator coord;
		RecordingSubscriber sub;
		coord.SubscribeOrdered(sub);

		ProcessingPipeline pipeline(coord);
		pipeline.AddStage(procMgr);
		pipeline.AddStage(flowMgr);

		NetworkEvent udpOut{};
		udpOut.pid = 11417;
		udpOut.tid = 11417;
		udpOut.bytes = 1200;
		udpOut.type = NetworkEventType::PACKET;
		udpOut.protocol = flow::Protocol::UDP;
		udpOut.direction = Direction::OUTGOING;
		udpOut.family = flow::AddressFamily::IPv4;
		udpOut.sourceAddress = MakeIPv4("0.0.0.0");
		udpOut.destinationAddress = MakeIPv4("34.54.185.247");
		udpOut.sourcePort = 43149;
		udpOut.destinationPort = 443;
		udpOut.ifindex = 0;

		pipeline.Process(udpOut);
		auto evs1 = sub.TakeEvents();
		ASSERT_EQ(evs1.size(), 2u);
		ASSERT_TRUE(std::holds_alternative<FlowCreatedEvent>(evs1[1].event));
		EXPECT_EQ(std::get<FlowCreatedEvent>(evs1[1].event).flowSnapshot.ifindex, 2u);
		EXPECT_EQ(probeCalls, 1);

		NetworkEvent udpIn = udpOut;
		udpIn.direction = Direction::INCOMMING;
		udpIn.bytes = 640;
		pipeline.Process(udpIn);
		auto evs2 = sub.TakeEvents();
		ASSERT_EQ(evs2.size(), 1u);
		ASSERT_TRUE(std::holds_alternative<FlowUpdatedEvent>(evs2[0].event));
		EXPECT_EQ(std::get<FlowUpdatedEvent>(evs2[0].event).flowSnapshot.ifindex, 2u);
		EXPECT_EQ(probeCalls, 1);
	}

	TEST_F(NetworkCoordinatorHierarchyTest, InterfaceResolverGuardsUnspecifiedAndDoesNotCacheZeroFailures)
	{
		flow::InterfaceResolver kernelResolver;
		EXPECT_EQ(kernelResolver.ResolveRoute(MakeIPv4("0.0.0.0")), 0u);
		EXPECT_EQ(kernelResolver.ResolveRoute(flow::IPAddress::IPv6(std::array<uint8_t, 16>{})), 0u);
		EXPECT_GT(kernelResolver.ResolveRoute(MakeIPv4("127.0.0.1")), 0u);

		int calls = 0;
		flow::InterfaceResolver retryResolver([&](const flow::IPAddress&) -> uint32_t
			{
				++calls;
				return calls == 1 ? 0u : 7u;
			});

		const auto dst = MakeIPv4("34.54.185.247");
		EXPECT_EQ(retryResolver.ResolveRoute(dst), 0u);
		EXPECT_EQ(retryResolver.ResolveRoute(dst), 7u);
		EXPECT_EQ(retryResolver.ResolveRoute(dst), 7u);
		EXPECT_EQ(calls, 2);
	}

	TEST_F(NetworkCoordinatorHierarchyTest, InterfaceResolverExpiresCachedRoutesAfterTtl)
	{
		Steady_TimePoint fakeNow = Steady_Clock::now();
		uint32_t activeIfindex = 2u;
		int probeCalls = 0;

		flow::InterfaceResolver resolver(
			[&](const flow::IPAddress&) -> uint32_t
			{
				++probeCalls;
				return activeIfindex;
			},
			Seconds(30),
			[&]() { return fakeNow; });

		const auto dst = MakeIPv4("1.1.1.1");
		EXPECT_EQ(resolver.ResolveRoute(dst), 2u);
		EXPECT_EQ(probeCalls, 1);

		// Before TTL expires, mid-run route change still hits cache.
		activeIfindex = 9u;
		fakeNow += Seconds(29);
		EXPECT_EQ(resolver.ResolveRoute(dst), 2u);
		EXPECT_EQ(probeCalls, 1);

		// At TTL boundary (30s), stale route expires and resolves to new VPN interface 9.
		fakeNow += Seconds(1);
		EXPECT_EQ(resolver.ResolveRoute(dst), 9u);
		EXPECT_EQ(probeCalls, 2);

		// Explicit Refresh() invalidates immediately even before TTL.
		activeIfindex = 12u;
		resolver.Refresh();
		EXPECT_EQ(resolver.ResolveRoute(dst), 12u);
		EXPECT_EQ(probeCalls, 3);
	}

	TEST_F(NetworkCoordinatorHierarchyTest, InterfaceResolverResolvesLocalSourceAndMulticastFallbacks)
	{
		flow::InterfaceResolver kernelResolver;

		const auto mdns6 = flow::IPAddress::FromString("ff02::fb");
		ASSERT_TRUE(mdns6.has_value());

		// Known local source address resolves immediately even when destination is link-local multicast.
		const uint32_t loIdx = kernelResolver.ResolveRoute(MakeIPv4("127.0.0.1"), *mdns6);
		EXPECT_GT(loIdx, 0u);
		EXPECT_EQ(kernelResolver.Resolve(loIdx), "lo");

		// Unspecified source falls back to active non-loopback interface/route for multicast/link-local targets
		// when at least one non-loopback UP interface exists on the host.
		const auto linkLocal6 = flow::IPAddress::FromString("fe80::1");
		const auto mdns4 = flow::IPAddress::FromString("224.0.0.251");
		ASSERT_TRUE(linkLocal6.has_value());
		ASSERT_TRUE(mdns4.has_value());

		const uint32_t fallbackIdx = kernelResolver.ResolveRoute(*mdns6);
		if (fallbackIdx != 0u)
		{
			EXPECT_NE(kernelResolver.Resolve(fallbackIdx), "unknown");
			EXPECT_NE(kernelResolver.Resolve(fallbackIdx), "lo");
			EXPECT_GT(kernelResolver.ResolveRoute(*linkLocal6), 0u);
			EXPECT_GT(kernelResolver.ResolveRoute(*mdns4), 0u);
		}
	}

	TEST_F(NetworkCoordinatorHierarchyTest, ResolvesRouteOncePerFlowEvenOnFailureAndUpgradesToExact)
	{
		std::mutex mtx;
		std::unordered_map<uint32_t, FakeProcNode> world = {
			{ 12001, { 12001, 1, 100, "avahi-daemon", "/usr/sbin/avahi-daemon" } }
		};
		Stage2DummyTracker tracker;
		process::ProcessManager procMgr(tracker, MakeFakeProbe(world, mtx));

		int probeCalls = 0;
		flow::InterfaceResolver resolver([&](const flow::IPAddress&) -> uint32_t
			{
				++probeCalls;
				return probeCalls == 1 ? 0u : 5u;
			});
		flow::FlowManager flowMgr(std::move(resolver));

		NetworkCoordinator coord;
		RecordingSubscriber sub;
		coord.SubscribeOrdered(sub);

		ProcessingPipeline pipeline(coord);
		pipeline.AddStage(procMgr);
		pipeline.AddStage(flowMgr);

		NetworkEvent udpPkt{};
		udpPkt.pid = 12001;
		udpPkt.tid = 12001;
		udpPkt.bytes = 90;
		udpPkt.type = NetworkEventType::PACKET;
		udpPkt.protocol = flow::Protocol::UDP;
		udpPkt.direction = Direction::OUTGOING;
		udpPkt.family = flow::AddressFamily::IPv4;
		udpPkt.sourceAddress = MakeIPv4("0.0.0.0");
		udpPkt.destinationAddress = MakeIPv4("34.54.185.247");
		udpPkt.sourcePort = 5353;
		udpPkt.destinationPort = 5353;
		udpPkt.ifindex = 0;

		pipeline.Process(udpPkt);
		auto evs1 = sub.TakeEvents();
		ASSERT_EQ(evs1.size(), 2u);
		ASSERT_TRUE(std::holds_alternative<FlowCreatedEvent>(evs1[1].event));
		const auto& snap1 = std::get<FlowCreatedEvent>(evs1[1].event).flowSnapshot;
		EXPECT_EQ(snap1.ifindex, 0u);
		EXPECT_EQ(snap1.interfaceAttribution, flow::InterfaceAttribution::UNKNOWN);
		EXPECT_TRUE(snap1.routeResolutionAttempted);
		EXPECT_EQ(probeCalls, 1);

		// Subsequent unresolved packets on the same flow must not re-probe every packet.
		pipeline.Process(udpPkt);
		pipeline.Process(udpPkt);
		auto evs2 = sub.TakeEvents();
		ASSERT_EQ(evs2.size(), 2u);
		ASSERT_TRUE(std::holds_alternative<FlowUpdatedEvent>(evs2[1].event));
		const auto& snap2 = std::get<FlowUpdatedEvent>(evs2[1].event).flowSnapshot;
		EXPECT_EQ(snap2.ifindex, 0u);
		EXPECT_EQ(snap2.interfaceAttribution, flow::InterfaceAttribution::UNKNOWN);
		EXPECT_TRUE(snap2.routeResolutionAttempted);
		EXPECT_EQ(probeCalls, 1);

		// Later exact kernel attribution upgrades the flow without userspace probing.
		udpPkt.ifindex = 3;
		pipeline.Process(udpPkt);
		auto evs3 = sub.TakeEvents();
		ASSERT_EQ(evs3.size(), 1u);
		ASSERT_TRUE(std::holds_alternative<FlowUpdatedEvent>(evs3[0].event));
		const auto& snap3 = std::get<FlowUpdatedEvent>(evs3[0].event).flowSnapshot;
		EXPECT_EQ(snap3.ifindex, 3u);
		EXPECT_EQ(snap3.interfaceAttribution, flow::InterfaceAttribution::EXACT);
		EXPECT_TRUE(snap3.HasExactInterface());
		EXPECT_FALSE(snap3.HasInferredInterface());
		EXPECT_EQ(probeCalls, 1);
	}

	TEST_F(NetworkCoordinatorHierarchyTest, PreservesExactVsInferredInterfaceAttributionAndPrecedence)
	{
		std::mutex mtx;
		std::unordered_map<uint32_t, FakeProcNode> world = {
			{ 12002, { 12002, 1, 100, "firefox", "/usr/bin/firefox" } }
		};
		Stage2DummyTracker tracker;
		process::ProcessManager procMgr(tracker, MakeFakeProbe(world, mtx));

		int probeCalls = 0;
		flow::InterfaceResolver resolver([&](const flow::IPAddress&) -> uint32_t
			{
				++probeCalls;
				return 2u;
			});
		flow::FlowManager flowMgr(std::move(resolver));

		NetworkCoordinator coord;
		RecordingSubscriber sub;
		coord.SubscribeOrdered(sub);

		ProcessingPipeline pipeline(coord);
		pipeline.AddStage(procMgr);
		pipeline.AddStage(flowMgr);

		// Flow 1: unresolved kernel ifindex -> userspace inferred attribution -> upgraded to exact later.
		NetworkEvent inferredFlowEv = MakePacketEvent(12002, 41001, 200);
		inferredFlowEv.protocol = flow::Protocol::UDP;
		inferredFlowEv.ifindex = 0;

		pipeline.Process(inferredFlowEv);
		auto evs1 = sub.TakeEvents();
		ASSERT_EQ(evs1.size(), 2u);
		ASSERT_TRUE(std::holds_alternative<FlowCreatedEvent>(evs1[1].event));
		const auto& inferredSnap = std::get<FlowCreatedEvent>(evs1[1].event).flowSnapshot;
		EXPECT_EQ(inferredSnap.ifindex, 2u);
		EXPECT_EQ(inferredSnap.interfaceAttribution, flow::InterfaceAttribution::INFERRED);
		EXPECT_TRUE(inferredSnap.HasInferredInterface());
		EXPECT_FALSE(inferredSnap.HasExactInterface());
		EXPECT_EQ(probeCalls, 1);

		inferredFlowEv.ifindex = 4;
		pipeline.Process(inferredFlowEv);
		auto evs2 = sub.TakeEvents();
		ASSERT_EQ(evs2.size(), 1u);
		ASSERT_TRUE(std::holds_alternative<FlowUpdatedEvent>(evs2[0].event));
		const auto& upgradedSnap = std::get<FlowUpdatedEvent>(evs2[0].event).flowSnapshot;
		EXPECT_EQ(upgradedSnap.ifindex, 4u);
		EXPECT_EQ(upgradedSnap.interfaceAttribution, flow::InterfaceAttribution::EXACT);
		EXPECT_TRUE(upgradedSnap.HasExactInterface());
		EXPECT_EQ(probeCalls, 1);

		// Flow 2: exact kernel ifindex on creation -> subsequent ifindex=0 keeps EXACT and never probes.
		NetworkEvent exactFlowEv = MakePacketEvent(12002, 41002, 300);
		exactFlowEv.protocol = flow::Protocol::UDP;
		exactFlowEv.ifindex = 5;

		pipeline.Process(exactFlowEv);
		auto evs3 = sub.TakeEvents();
		ASSERT_EQ(evs3.size(), 1u);
		ASSERT_TRUE(std::holds_alternative<FlowCreatedEvent>(evs3[0].event));
		const auto& exactCreated = std::get<FlowCreatedEvent>(evs3[0].event).flowSnapshot;
		EXPECT_EQ(exactCreated.ifindex, 5u);
		EXPECT_EQ(exactCreated.interfaceAttribution, flow::InterfaceAttribution::EXACT);
		EXPECT_EQ(probeCalls, 1);

		exactFlowEv.ifindex = 0;
		pipeline.Process(exactFlowEv);
		auto evs4 = sub.TakeEvents();
		ASSERT_EQ(evs4.size(), 1u);
		ASSERT_TRUE(std::holds_alternative<FlowUpdatedEvent>(evs4[0].event));
		const auto& exactKept = std::get<FlowUpdatedEvent>(evs4[0].event).flowSnapshot;
		EXPECT_EQ(exactKept.ifindex, 5u);
		EXPECT_EQ(exactKept.interfaceAttribution, flow::InterfaceAttribution::EXACT);
		EXPECT_EQ(probeCalls, 1);

		// Direct Flow guard: inferred ifindex must never overwrite an exact kernel ifindex.
		flow::FlowKey key = flow::FlowKey::Create(
			flow::Endpoint{ exactFlowEv.sourceAddress, exactFlowEv.sourcePort },
			flow::Endpoint{ exactFlowEv.destinationAddress, exactFlowEv.destinationPort },
			exactFlowEv.protocol);
		exactFlowEv.ifindex = 5;
		flow::Flow directFlow(exactFlowEv, key);
		directFlow.SetInferredIfIndex(9u);
		EXPECT_EQ(directFlow.IfIndex(), 5u);
		EXPECT_EQ(directFlow.GetInterfaceAttribution(), flow::InterfaceAttribution::EXACT);
	}
}
