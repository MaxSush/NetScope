#include <gtest/gtest.h>

#include <config/Config.h>
#include <time/TimeUtils.h>
#include <activity/DomainEvent.h>
#include <model/IPAddress.h>
#include <cache/DnsCache.h>
#include <resolver/RdnsResolver.h>
#include <coordinator/NetworkCoordinator.h>
#include <database/SQLiteDatabase.h>
#include <schema/SchemaManager.h>
#include <persistence/PersistenceService.h>
#include <repository/AppStateRepository.h>
#include <protocol/WireProtocol.h>
#include <mapper/IpcMapper.h>
#include <connection/ReplayBuffer.h>
#include <server/IpcStreamServer.h>
#include <pipeline/LifecycleContext.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace
{
	using namespace netscope;
	using namespace netscope::ipc;

	struct DecodedFrame
	{
		uint32_t payloadLength = 0;
		uint8_t frameType = 0;
		std::vector<uint8_t> body;
	};

	struct DecodedDaemonHello
	{
		uint64_t instanceId = 0;
		uint16_t protocolVersion = 0;
		uint16_t schemaVersion = 0;
		uint32_t daemonPid = 0;
		uint64_t uptimeMs = 0;
		uint64_t currentSeq = 0;
		uint32_t activeFlowCount = 0;
	};

	struct DecodedFlowDelta
	{
		uint64_t seq = 0;
		uint8_t changeType = 0;
		uint64_t flowId = 0;
		uint32_t pid = 0;
		uint64_t processStartTime = 0;
		flow::IPAddress srcAddr;
		uint16_t srcPort = 0;
		flow::IPAddress dstAddr;
		uint16_t dstPort = 0;
		uint8_t protocol = 0;
		uint64_t uploadBytes = 0;
		uint64_t downloadBytes = 0;
		uint64_t uploadPackets = 0;
		uint64_t downloadPackets = 0;
		uint64_t firstSeenMs = 0;
		uint64_t lastSeenMs = 0;
		uint8_t state = 0;
		uint8_t closeReason = 0;
		std::string hostname;
		uint32_t ifindex = 0;
	};

	struct DecodedProcessEvent
	{
		uint64_t seq = 0;
		uint8_t changeType = 0;
		uint32_t pid = 0;
		uint64_t startTime = 0;
		uint64_t endTime = 0;
		uint32_t parentPid = 0;
		uint64_t parentStartTime = 0;
		std::string name;
		std::string exePath;
	};

	flow::IPAddress MakeIPv4(const char* dotted)
	{
		uint32_t raw = 0;
		EXPECT_EQ(inet_pton(AF_INET, dotted, &raw), 1);
		return flow::IPAddress::IPv4(raw);
	}

	flow::IPAddress MakeIPv6(const char* addrStr)
	{
		std::array<uint8_t, 16> raw{};
		EXPECT_EQ(inet_pton(AF_INET6, addrStr, raw.data()), 1);
		return flow::IPAddress::IPv6(raw);
	}

	NetworkEvent MakePacketEvent(uint32_t pid, const char* dstIp, uint16_t srcPort, uint16_t dstPort, uint64_t bytes)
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
		ev.destinationPort = dstPort;
		ev.sourceAddress = MakeIPv4("10.0.0.2");
		ev.destinationAddress = MakeIPv4(dstIp);
		ev.ifindex = 2;
		return ev;
	}

	processing::FlowCreatedEvent MakeFlowCreated(uint64_t flowId, uint32_t pid, uint16_t srcPort, uint64_t bytes)
	{
		NetworkEvent ev = MakePacketEvent(pid, "93.184.216.34", srcPort, 443, bytes);
		flow::FlowSnapshot snap(ev);
		snap.flow_id = flowId;
		snap.key = flow::FlowKey::Create(snap.source, snap.destination, snap.protocol);
		snap.firstSeen = System_Clock::now();
		snap.lastSeen = snap.firstSeen;
		snap.statistics.uploadBytes = bytes;
		snap.statistics.uploadPackets = 1;
		snap.state = flow::FlowState::ACTIVE;

		process::ProcessInfo proc{};
		proc.pid = pid;
		proc.start_time = 1700000000000ULL + pid;
		proc.name = "curl";
		proc.exe_path = "/usr/bin/curl";

		return processing::FlowCreatedEvent{ std::move(snap), std::move(proc) };
	}

	processing::FlowUpdatedEvent MakeFlowUpdated(uint64_t flowId, uint32_t pid, uint16_t srcPort, uint64_t totalBytes)
	{
		NetworkEvent ev = MakePacketEvent(pid, "93.184.216.34", srcPort, 443, totalBytes);
		flow::FlowSnapshot snap(ev);
		snap.flow_id = flowId;
		snap.key = flow::FlowKey::Create(snap.source, snap.destination, snap.protocol);
		snap.firstSeen = System_Clock::now();
		snap.lastSeen = snap.firstSeen;
		snap.statistics.uploadBytes = totalBytes;
		snap.statistics.uploadPackets = 2;
		snap.state = flow::FlowState::ACTIVE;

		return processing::FlowUpdatedEvent{ std::move(snap) };
	}

	bool ReadExact(int fd, uint8_t* dst, size_t len)
	{
		size_t offset = 0;
		while (offset < len)
		{
			ssize_t n = recv(fd, dst + offset, len - offset, 0);
			if (n > 0)
			{
				offset += static_cast<size_t>(n);
			}
			else if (n == 0)
			{
				return false; // EOF
			}
			else
			{
				if (errno == EINTR) continue;
				return false;
			}
		}
		return true;
	}

	bool SendAll(int fd, const std::vector<uint8_t>& bytes)
	{
		size_t offset = 0;
		while (offset < bytes.size())
		{
			ssize_t n = send(fd, bytes.data() + offset, bytes.size() - offset, MSG_NOSIGNAL);
			if (n > 0)
			{
				offset += static_cast<size_t>(n);
			}
			else if (n == -1 && errno == EINTR)
			{
				continue;
			}
			else
			{
				return false;
			}
		}
		return true;
	}

	std::optional<DecodedFrame> ReadFrame(int fd)
	{
		uint8_t hdr[5]{};
		if (!ReadExact(fd, hdr, 5))
		{
			return std::nullopt;
		}

		uint32_t payloadLen =
			static_cast<uint32_t>(hdr[0]) |
			(static_cast<uint32_t>(hdr[1]) << 8) |
			(static_cast<uint32_t>(hdr[2]) << 16) |
			(static_cast<uint32_t>(hdr[3]) << 24);

		if (payloadLen < 1 || payloadLen > MAX_PAYLOAD_SIZE)
		{
			return std::nullopt;
		}

		DecodedFrame frame;
		frame.payloadLength = payloadLen;
		frame.frameType = hdr[4];
		frame.body.resize(payloadLen - 1);

		if (!frame.body.empty() && !ReadExact(fd, frame.body.data(), frame.body.size()))
		{
			return std::nullopt;
		}

		return frame;
	}

	std::vector<uint8_t> BuildClientHello(uint16_t protoVersion, uint64_t fromSeq)
	{
		ByteWriter w;
		w.WriteU16(protoVersion);
		w.WriteU64(fromSeq);
		w.PrependFrameHeader(FrameType::CLIENT_HELLO);
		return w.TakeData();
	}

	std::optional<DecodedDaemonHello> DecodeDaemonHello(const DecodedFrame& f)
	{
		if (f.frameType != FrameType::DAEMON_HELLO) return std::nullopt;
		ByteReader r(f.body.data(), f.body.size());
		DecodedDaemonHello h{};
		auto instanceId = r.ReadU64();
		auto proto = r.ReadU16();
		auto schema = r.ReadU16();
		auto pid = r.ReadU32();
		auto uptime = r.ReadU64();
		auto curSeq = r.ReadU64();
		auto active = r.ReadU32();
		if (!instanceId || !proto || !schema || !pid || !uptime || !curSeq || !active || r.Remaining() != 0)
		{
			return std::nullopt;
		}
		h.instanceId = *instanceId;
		h.protocolVersion = *proto;
		h.schemaVersion = *schema;
		h.daemonPid = *pid;
		h.uptimeMs = *uptime;
		h.currentSeq = *curSeq;
		h.activeFlowCount = *active;
		return h;
	}

	std::optional<DecodedFlowDelta> DecodeFlowDelta(const DecodedFrame& f)
	{
		if (f.frameType != FrameType::FLOW_DELTA) return std::nullopt;
		ByteReader r(f.body.data(), f.body.size());
		DecodedFlowDelta d{};
		auto seq = r.ReadU64();
		auto changeType = r.ReadU8();
		auto flowId = r.ReadU64();
		auto pid = r.ReadU32();
		auto startTime = r.ReadU64();
		auto srcAddr = r.ReadIPAddress();
		auto srcPort = r.ReadU16();
		auto dstAddr = r.ReadIPAddress();
		auto dstPort = r.ReadU16();
		auto proto = r.ReadU8();
		auto upBytes = r.ReadU64();
		auto downBytes = r.ReadU64();
		auto upPkts = r.ReadU64();
		auto downPkts = r.ReadU64();
		auto firstSeen = r.ReadU64();
		auto lastSeen = r.ReadU64();
		auto state = r.ReadU8();
		auto closeReason = r.ReadU8();
		auto hostname = r.ReadString();
		auto ifindex = r.ReadU32();

		if (!seq || !changeType || !flowId || !pid || !startTime ||
			!srcAddr || !srcPort || !dstAddr || !dstPort || !proto ||
			!upBytes || !downBytes || !upPkts || !downPkts ||
			!firstSeen || !lastSeen || !state || !closeReason ||
			!hostname || !ifindex || r.Remaining() != 0)
		{
			return std::nullopt;
		}

		d.seq = *seq;
		d.changeType = *changeType;
		d.flowId = *flowId;
		d.pid = *pid;
		d.processStartTime = *startTime;
		d.srcAddr = *srcAddr;
		d.srcPort = *srcPort;
		d.dstAddr = *dstAddr;
		d.dstPort = *dstPort;
		d.protocol = *proto;
		d.uploadBytes = *upBytes;
		d.downloadBytes = *downBytes;
		d.uploadPackets = *upPkts;
		d.downloadPackets = *downPkts;
		d.firstSeenMs = *firstSeen;
		d.lastSeenMs = *lastSeen;
		d.state = *state;
		d.closeReason = *closeReason;
		d.hostname = *hostname;
		d.ifindex = *ifindex;
		return d;
	}

	std::optional<DecodedProcessEvent> DecodeProcessEvent(const DecodedFrame& f)
	{
		if (f.frameType != FrameType::PROCESS_EVENT) return std::nullopt;
		ByteReader r(f.body.data(), f.body.size());
		DecodedProcessEvent p{};
		auto seq = r.ReadU64();
		auto change = r.ReadU8();
		auto pid = r.ReadU32();
		auto startTime = r.ReadU64();
		auto endTime = r.ReadU64();
		auto parentPid = r.ReadU32();
		auto parentStart = r.ReadU64();
		auto name = r.ReadString();
		auto exe = r.ReadString();

		if (!seq || !change || !pid || !startTime || !endTime ||
			!parentPid || !parentStart || !name || !exe || r.Remaining() != 0)
		{
			return std::nullopt;
		}

		p.seq = *seq;
		p.changeType = *change;
		p.pid = *pid;
		p.startTime = *startTime;
		p.endTime = *endTime;
		p.parentPid = *parentPid;
		p.parentStartTime = *parentStart;
		p.name = *name;
		p.exePath = *exe;
		return p;
	}

	int ConnectToSocketWithRetry(const std::string& path, int timeoutMs = 2000)
	{
		auto deadline = Steady_Clock::now() + Milliseconds(timeoutMs);
		while (Steady_Clock::now() < deadline)
		{
			int fd = socket(AF_UNIX, SOCK_STREAM, 0);
			if (fd < 0) return -1;

			struct timeval tv {};
			tv.tv_sec = 5;
			tv.tv_usec = 0;
			setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

			struct sockaddr_un addr {};
			addr.sun_family = AF_UNIX;
			std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

			if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0)
			{
				return fd;
			}
			close(fd);
			std::this_thread::sleep_for(Milliseconds(10));
		}
		return -1;
	}

	std::string UniqueSocketPath(const char* name)
	{
		static std::atomic<int> counter{ 0 };
		return "/tmp/netscope_test_" + std::string(name) + "_" +
			std::to_string(getpid()) + "_" + std::to_string(counter.fetch_add(1)) + ".sock";
	}
}

// ───────────────────────────────────────────────────────────────────────────
// 1. WireProtocol unit tests
// ───────────────────────────────────────────────────────────────────────────
TEST(WireProtocolTest, RoundTripIntegersStringsAndIPAddresses)
{
	ByteWriter w;
	w.WriteU8(0xAA);
	w.WriteU16(0x1234);
	w.WriteU32(0xDEADBEEF);
	w.WriteU64(0x0123456789ABCDEFULL);
	w.WriteString("example.org");
	w.WriteIPAddress(MakeIPv4("192.168.10.42"));
	w.WriteIPAddress(MakeIPv6("2001:db8::1"));
	w.PrependFrameHeader(FrameType::FLOW_DELTA);

	const auto& buf = w.Data();
	ASSERT_GT(buf.size(), FRAME_HEADER_SIZE);

	ByteReader hdrReader(buf.data(), buf.size());
	auto payloadLen = hdrReader.ReadU32();
	auto frameType = hdrReader.ReadU8();
	ASSERT_TRUE(payloadLen.has_value());
	ASSERT_TRUE(frameType.has_value());
	EXPECT_EQ(*frameType, FrameType::FLOW_DELTA);
	EXPECT_EQ(*payloadLen, buf.size() - 4);

	EXPECT_EQ(hdrReader.ReadU8(), 0xAA);
	EXPECT_EQ(hdrReader.ReadU16(), 0x1234);
	EXPECT_EQ(hdrReader.ReadU32(), 0xDEADBEEFU);
	EXPECT_EQ(hdrReader.ReadU64(), 0x0123456789ABCDEFULL);
	EXPECT_EQ(hdrReader.ReadString(), "example.org");

	auto ipv4 = hdrReader.ReadIPAddress();
	ASSERT_TRUE(ipv4.has_value());
	EXPECT_EQ(ipv4->ToString(), "192.168.10.42");

	auto ipv6 = hdrReader.ReadIPAddress();
	ASSERT_TRUE(ipv6.has_value());
	EXPECT_EQ(ipv6->ToString(), "2001:db8::1");

	EXPECT_EQ(hdrReader.Remaining(), 0u);
}

TEST(WireProtocolTest, StringTruncationAndUnderflowGuards)
{
	std::string oversized(MAX_STRING_LENGTH + 50, 'x');
	ByteWriter w;
	w.WriteString(oversized);

	ByteReader r(w.Data().data(), w.Data().size());
	auto str = r.ReadString();
	ASSERT_TRUE(str.has_value());
	EXPECT_EQ(str->size(), MAX_STRING_LENGTH);
	EXPECT_EQ(r.Remaining(), 0u);

	EXPECT_FALSE(r.ReadU8().has_value());
	EXPECT_FALSE(r.ReadU16().has_value());
	EXPECT_FALSE(r.ReadU32().has_value());
	EXPECT_FALSE(r.ReadU64().has_value());
	EXPECT_FALSE(r.ReadIPAddress().has_value());
}

// ───────────────────────────────────────────────────────────────────────────
// 2. ReplayBuffer dual-bound validation, eviction & gap safety
// ───────────────────────────────────────────────────────────────────────────
TEST(ReplayBufferTest, DualBoundValidationAndContiguity)
{
	ReplayBuffer buf(4, 1024);

	for (uint64_t s = 1; s <= 4; ++s)
	{
		buf.Push(SerializedFrame{ s, { 1, 2, 3, 4 } });
	}

	EXPECT_EQ(buf.OldestSeq(), 1u);
	EXPECT_EQ(buf.NewestSeq(), 4u);
	EXPECT_FALSE(buf.HasGap());

	// Upper bound: future sequence rejected
	EXPECT_EQ(buf.ValidateAndReplay(5, 4).status, ReplayStatus::INVALID_SEQ);
	// Overflow guard
	EXPECT_EQ(buf.ValidateAndReplay(UINT64_MAX, 4).status, ReplayStatus::INVALID_SEQ);
	// Already caught up
	EXPECT_EQ(buf.ValidateAndReplay(4, 4).status, ReplayStatus::EMPTY);

	// from_seq = 0 replays all 1..4
	{
		auto res = buf.ValidateAndReplay(0, 4);
		ASSERT_EQ(res.status, ReplayStatus::OK);
		ASSERT_EQ(res.frames.size(), 4u);
		EXPECT_EQ(res.frames.front()->seq, 1u);
		EXPECT_EQ(res.frames.back()->seq, 4u);
	}

	// Evict 1 and 2 via maxEntries=4
	buf.Push(SerializedFrame{ 5, { 1, 2, 3, 4 } });
	buf.Push(SerializedFrame{ 6, { 1, 2, 3, 4 } });
	EXPECT_EQ(buf.OldestSeq(), 3u);

	// Stale from_seq = 1 needs seq 2 (< OldestSeq 3) -> TOO_OLD
	auto stale = buf.ValidateAndReplay(1, 6);
	EXPECT_EQ(stale.status, ReplayStatus::TOO_OLD);
	EXPECT_EQ(stale.oldestAvailableSeq, 3u);

	// Exact boundary: from_seq = 2 needs seq 3 (== OldestSeq 3) -> OK
	auto boundary = buf.ValidateAndReplay(2, 6);
	ASSERT_EQ(boundary.status, ReplayStatus::OK);
	ASSERT_EQ(boundary.frames.size(), 4u);
	EXPECT_EQ(boundary.frames.front()->seq, 3u);

	// Pushing non-contiguous seq (gap at 7) invalidates pre-gap frames
	buf.Push(SerializedFrame{ 8, { 1, 2, 3, 4 } });
	EXPECT_FALSE(buf.HasGap());
	EXPECT_EQ(buf.OldestSeq(), 8u);
	EXPECT_EQ(buf.ValidateAndReplay(6, 8).status, ReplayStatus::TOO_OLD);
}

// ───────────────────────────────────────────────────────────────────────────
// 3. NetworkCoordinator concurrent ordered publication
// ───────────────────────────────────────────────────────────────────────────
TEST(NetworkCoordinatorTest, ConcurrentPublicationStrictMonotonicity)
{
	class RecordingSubscriber : public core::IOrderedEventSubscriber
	{
	public:
		void OnOrderedEvent(const processing::SequencedEvent& event) override
		{
			seqs.push_back(event.seq);
		}
		std::vector<uint64_t> seqs;
	};

	processing::NetworkCoordinator coordinator;
	RecordingSubscriber sub;
	coordinator.SubscribeOrdered(sub);

	constexpr int kCount = 500;

	std::thread t1([&]()
		{
			for (int i = 0; i < kCount; ++i)
			{
				NetworkEvent ev = MakePacketEvent(100, "1.1.1.1", 50000 + i, 443, 64);
				processing::ProcessingContext ctx(ev);
				flow::FlowSnapshot snap(ev);
				snap.flow_id = static_cast<uint64_t>(i + 1);
				snap.key = flow::FlowKey::Create(snap.source, snap.destination, snap.protocol);
				snap.firstSeen = System_Clock::now();
				snap.lastSeen = snap.firstSeen;
				ctx.flow = flow::FlowResult{ snap, flow::FlowChange::UPDATED };
				coordinator.Coordinate(ctx);
			}
		});

	std::thread t2([&]()
		{
			for (int i = 0; i < kCount; ++i)
			{
				NetworkEvent ev = MakePacketEvent(200, "8.8.8.8", 40000 + i, 53, 32);
				processing::LifecycleContext ctx(Steady_Clock::now());
				flow::FlowSnapshot snap(ev);
				snap.flow_id = static_cast<uint64_t>(kCount + i + 1);
				snap.key = flow::FlowKey::Create(snap.source, snap.destination, snap.protocol);
				snap.firstSeen = System_Clock::now();
				snap.lastSeen = snap.firstSeen;
				snap.state = flow::FlowState::IDLE;
				ctx.flowChanges.push_back(flow::FlowResult{ snap, flow::FlowChange::IDLE });
				coordinator.Coordinate(ctx);
			}
		});

	t1.join();
	t2.join();

	ASSERT_EQ(sub.seqs.size(), static_cast<size_t>(2 * kCount));
	for (size_t i = 0; i < sub.seqs.size(); ++i)
	{
		EXPECT_EQ(sub.seqs[i], static_cast<uint64_t>(i + 1));
	}
}

// ───────────────────────────────────────────────────────────────────────────
// 4. PersistenceService Watermark & Optimize() Coalescing
// ───────────────────────────────────────────────────────────────────────────
TEST(PersistenceServiceWatermarkTest, CoalescedFlowUpdatesAdvanceWatermarkCorrectly)
{
	Config cfg;
	cfg.persistenceBatchSize = 10;
	cfg.persistenceBatchDelay = Milliseconds(25);
	Config::Initialize(cfg);

	storage::SQLiteDatabase db;
	ASSERT_TRUE(static_cast<bool>(db.Open(":memory:")));
	storage::SchemaManager schema;
	ASSERT_TRUE(static_cast<bool>(schema.Initialize(db)));

	storage::AppStateRepository appState(db);
	ASSERT_TRUE(static_cast<bool>(appState.Set("instance_id", "9999")));
	ASSERT_TRUE(static_cast<bool>(appState.Set("committed_watermark", "0")));

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	// Push FlowCreated(seq=1), FlowUpdated(seq=2), FlowUpdated(seq=3) on the SAME flow
	// Optimize() merges seq=2,3 into FlowCreated(seq=1); watermark MUST still commit as "3"
	persistence.OnOrderedEvent(processing::SequencedEvent{ 1, MakeFlowCreated(1, 1001, 51000, 100) });
	persistence.OnOrderedEvent(processing::SequencedEvent{ 2, MakeFlowUpdated(1, 1001, 51000, 300) });
	persistence.OnOrderedEvent(processing::SequencedEvent{ 3, MakeFlowUpdated(1, 1001, 51000, 750) });

	persistence.Run();

	auto wm = appState.Get("committed_watermark");
	ASSERT_TRUE(wm.has_value());
	EXPECT_EQ(*wm, "3");

	// Verify persisted flow bytes reflect seq=3
	std::unique_ptr<storage::Statement> stmt;
	ASSERT_TRUE(static_cast<bool>(db.Prepare("SELECT upload_bytes FROM flows LIMIT 1;", stmt)));
	ASSERT_EQ(stmt->Execute(), storage::StepResult::ROW);
	EXPECT_EQ(stmt->GetInt64(0), 750u);
}

TEST(PersistenceServiceWatermarkTest, FailedPersistDoesNotAdvanceWatermark)
{
	Config cfg;
	cfg.persistenceBatchSize = 10;
	cfg.persistenceBatchDelay = Milliseconds(20);
	Config::Initialize(cfg);

	storage::SQLiteDatabase db;
	ASSERT_TRUE(static_cast<bool>(db.Open(":memory:")));
	storage::SchemaManager schema;
	ASSERT_TRUE(static_cast<bool>(schema.Initialize(db)));

	storage::AppStateRepository appState(db);
	ASSERT_TRUE(static_cast<bool>(appState.Set("committed_watermark", "0")));

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	// FlowUpdated without prior FlowCreated has uncached pid -> Persist fails & rolls back
	persistence.OnOrderedEvent(processing::SequencedEvent{ 42, MakeFlowUpdated(9, 9999, 55555, 100) });
	persistence.Run();

	auto wm = appState.Get("committed_watermark");
	ASSERT_TRUE(wm.has_value());
	EXPECT_EQ(*wm, "0");
}

// ───────────────────────────────────────────────────────────────────────────
// 5. Full IpcStreamServer Integration Tests (Task 14 Scenarios)
// ───────────────────────────────────────────────────────────────────────────
class IpcStreamServerTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		std::signal(SIGPIPE, SIG_IGN);
		m_sockPath = UniqueSocketPath("ipc");

		Config cfg;
		cfg.socketPath = m_sockPath;
		cfg.heartbeatInterval = Seconds(1);
		cfg.ipcQueueCapacity = 32768;
		Config::Initialize(cfg);
	}

	void TearDown() override
	{
		if (m_server)
		{
			m_server->Stop();
		}
		if (m_serverThread.joinable())
		{
			m_serverThread.join();
		}
		std::filesystem::remove(m_sockPath);
	}

	void StartServer(size_t queueCapacity = 32768, uint64_t instanceId = 0xCAFEBABE12345678ULL)
	{
		m_instanceId = instanceId;
		m_server = std::make_unique<IpcStreamServer>(
			m_dnsCache, m_sockPath, m_instanceId, static_cast<uint32_t>(getpid()), queueCapacity);
		m_server->SetActiveFlowCount(7);
		m_serverThread = std::thread([this]() { m_server->Run(); });
	}

	std::string m_sockPath;
	uint64_t m_instanceId = 0;
	hostname::DnsCache m_dnsCache;
	std::unique_ptr<IpcStreamServer> m_server;
	std::thread m_serverThread;
};

// Task 14 items 1, 2, 3, 4, 5, 6
TEST_F(IpcStreamServerTest, HandshakeFlowDeltaProcessEventAndHeartbeat)
{
	m_dnsCache.Insert(MakeIPv4("93.184.216.34"), "example.com", hostname::ResolutionSource::SNI, Seconds(60));
	StartServer();

	int fd = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd, 0);

	// 1-2. Read and validate DAEMON_HELLO
	auto helloFrame = ReadFrame(fd);
	ASSERT_TRUE(helloFrame.has_value());
	auto hello = DecodeDaemonHello(*helloFrame);
	ASSERT_TRUE(hello.has_value());
	EXPECT_EQ(hello->instanceId, m_instanceId);
	EXPECT_EQ(hello->protocolVersion, PROTOCOL_VERSION);
	EXPECT_EQ(hello->schemaVersion, IPC_SCHEMA_VERSION);
	EXPECT_EQ(hello->daemonPid, static_cast<uint32_t>(getpid()));
	EXPECT_EQ(hello->activeFlowCount, 7u);

	// 3. Send CLIENT_HELLO(from_seq = 0)
	ASSERT_TRUE(SendAll(fd, BuildClientHello(PROTOCOL_VERSION, 0)));

	// 4. Receive ACK
	auto ackFrame = ReadFrame(fd);
	ASSERT_TRUE(ackFrame.has_value());
	EXPECT_EQ(ackFrame->frameType, FrameType::ACK);
	ByteReader ackReader(ackFrame->body.data(), ackFrame->body.size());
	EXPECT_EQ(ackReader.ReadU64(), 0u);
	EXPECT_EQ(ackReader.ReadU32(), 0u);
	EXPECT_EQ(ackReader.Remaining(), 0u);

	// Publish seq 1 (FlowCreated), seq 2 (FlowUpdated), seq 3 (ProcessClosed)
	m_server->OnOrderedEvent(processing::SequencedEvent{ 1, MakeFlowCreated(10, 1234, 50001, 256) });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 2, MakeFlowUpdated(10, 1234, 50001, 1024) });

	process::ProcessInfo closedProc{};
	closedProc.pid = 1234;
	closedProc.start_time = 1700000001234ULL;
	closedProc.end_time = 1700000009999ULL;
	closedProc.name = "curl";
	closedProc.exe_path = "/usr/bin/curl";
	m_server->OnOrderedEvent(processing::SequencedEvent{ 3, processing::ProcessClosedEvent{ closedProc } });

	uint64_t prevSeq = 0;

	// Read seq 1 (FLOW_DELTA CREATED)
	auto f1 = ReadFrame(fd);
	ASSERT_TRUE(f1.has_value());
	auto d1 = DecodeFlowDelta(*f1);
	ASSERT_TRUE(d1.has_value());
	EXPECT_EQ(d1->seq, 1u);
	EXPECT_GT(d1->seq, prevSeq);
	prevSeq = d1->seq;
	EXPECT_EQ(d1->changeType, FlowChangeType::CREATED);
	EXPECT_EQ(d1->flowId, 10u);
	EXPECT_EQ(d1->pid, 1234u);
	EXPECT_EQ(d1->dstAddr.ToString(), "93.184.216.34");
	EXPECT_EQ(d1->hostname, "example.com");
	EXPECT_EQ(d1->uploadBytes, 256u);

	// Read seq 2 (FLOW_DELTA UPDATED)
	auto f2 = ReadFrame(fd);
	ASSERT_TRUE(f2.has_value());
	auto d2 = DecodeFlowDelta(*f2);
	ASSERT_TRUE(d2.has_value());
	EXPECT_EQ(d2->seq, 2u);
	EXPECT_GT(d2->seq, prevSeq);
	prevSeq = d2->seq;
	EXPECT_EQ(d2->changeType, FlowChangeType::UPDATED);
	EXPECT_EQ(d2->uploadBytes, 1024u);

	// Read seq 3 (PROCESS_EVENT CLOSED)
	auto f3 = ReadFrame(fd);
	ASSERT_TRUE(f3.has_value());
	auto p3 = DecodeProcessEvent(*f3);
	ASSERT_TRUE(p3.has_value());
	EXPECT_EQ(p3->seq, 3u);
	EXPECT_GT(p3->seq, prevSeq);
	EXPECT_EQ(p3->changeType, ProcessChangeType::CLOSED);
	EXPECT_EQ(p3->pid, 1234u);
	EXPECT_EQ(p3->parentPid, 0u);
	EXPECT_EQ(p3->parentStartTime, 0u);
	EXPECT_EQ(p3->name, "curl");
	EXPECT_EQ(p3->exePath, "/usr/bin/curl");

	// Read HEARTBEAT (config interval = 1s in fixture)
	auto hb = ReadFrame(fd);
	ASSERT_TRUE(hb.has_value());
	EXPECT_EQ(hb->frameType, FrameType::HEARTBEAT);
	ByteReader hbr(hb->body.data(), hb->body.size());
	EXPECT_EQ(hbr.ReadU64(), 3u);
	EXPECT_EQ(hbr.ReadU32(), 7u);
	EXPECT_EQ(hbr.Remaining(), 0u);

	close(fd);
}

// Task 14 item 7 + replay-to-live handoff concurrency
TEST_F(IpcStreamServerTest, DisconnectReconnectWithReplayAndPreFlushZeroSeq)
{
	StartServer();

	// Publish seq 1..3 BEFORE client even sends CLIENT_HELLO (verifies from_seq=0 replays 1..3!)
	m_server->OnOrderedEvent(processing::SequencedEvent{ 1, MakeFlowCreated(1, 101, 50001, 100) });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 2, MakeFlowUpdated(1, 101, 50001, 200) });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 3, MakeFlowUpdated(1, 101, 50001, 300) });

	// Connect client 1 with from_seq = 0
	int fd1 = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd1, 0);
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd1)).has_value());
	ASSERT_TRUE(SendAll(fd1, BuildClientHello(PROTOCOL_VERSION, 0)));

	auto ack1 = ReadFrame(fd1);
	ASSERT_TRUE(ack1.has_value());
	ASSERT_EQ(ack1->frameType, FrameType::ACK);

	// Wait through seq 3 (skip heartbeats if any)
	uint64_t lastSeenSeq = 0;
	while (lastSeenSeq < 3)
	{
		auto f = ReadFrame(fd1);
		ASSERT_TRUE(f.has_value());
		if (f->frameType == FrameType::FLOW_DELTA)
		{
			auto d = DecodeFlowDelta(*f);
			ASSERT_TRUE(d.has_value());
			EXPECT_EQ(d->seq, lastSeenSeq + 1);
			lastSeenSeq = d->seq;
		}
	}
	close(fd1);

	// While disconnected, daemon emits seq 4..7
	for (uint64_t s = 4; s <= 7; ++s)
	{
		m_server->OnOrderedEvent(processing::SequencedEvent{ s, MakeFlowUpdated(1, 101, 50001, s * 100) });
	}
	std::this_thread::sleep_for(Milliseconds(150));

	// Reconnect and request replay from_seq = 3
	int fd2 = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd2, 0);
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd2)).has_value());
	ASSERT_TRUE(SendAll(fd2, BuildClientHello(PROTOCOL_VERSION, 3)));

	auto ack2 = ReadFrame(fd2);
	ASSERT_TRUE(ack2.has_value());
	ASSERT_EQ(ack2->frameType, FrameType::ACK);
	ByteReader r2(ack2->body.data(), ack2->body.size());
	EXPECT_EQ(r2.ReadU64(), 4u);
	EXPECT_EQ(r2.ReadU32(), 4u);

	// Publish seq 8 concurrently during/after replay handoff
	m_server->OnOrderedEvent(processing::SequencedEvent{ 8, MakeFlowUpdated(1, 101, 50001, 800) });

	// Verify exact contiguous sequence 4, 5, 6, 7, 8 with no gaps or duplicates
	uint64_t expected = 4;
	while (expected <= 8)
	{
		auto f = ReadFrame(fd2);
		ASSERT_TRUE(f.has_value());
		if (f->frameType == FrameType::HEARTBEAT) continue;
		ASSERT_EQ(f->frameType, FrameType::FLOW_DELTA);
		auto d = DecodeFlowDelta(*f);
		ASSERT_TRUE(d.has_value());
		EXPECT_EQ(d->seq, expected);
		expected++;
	}

	close(fd2);
}

// Task 14 item 8: ERR_SEQ_TOO_OLD (evicted + future sequence)
TEST_F(IpcStreamServerTest, ErrSeqTooOldOnEvictionAndFutureSeq)
{
	StartServer(32768);

	// Push > 16384 events in chunks so IPC thread drains queue into ReplayBuffer without queue overflow
	constexpr uint64_t kTotal = 16500;
	for (uint64_t s = 1; s <= kTotal; ++s)
	{
		m_server->OnOrderedEvent(processing::SequencedEvent{ s, MakeFlowUpdated(1, 101, 50001, s) });
		if (s % 4000 == 0)
		{
			std::this_thread::sleep_for(Milliseconds(120));
		}
	}
	std::this_thread::sleep_for(Milliseconds(200));

	// 1. Stale from_seq = 1 (evicted from 16384-entry ReplayBuffer)
	{
		int fd = ConnectToSocketWithRetry(m_sockPath);
		ASSERT_GE(fd, 0);
		ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd)).has_value());
		ASSERT_TRUE(SendAll(fd, BuildClientHello(PROTOCOL_VERSION, 1)));

		auto err = ReadFrame(fd);
		ASSERT_TRUE(err.has_value());
		EXPECT_EQ(err->frameType, FrameType::ERR_SEQ_TOO_OLD);
		ByteReader r(err->body.data(), err->body.size());
		auto oldest = r.ReadU64();
		ASSERT_TRUE(oldest.has_value());
		EXPECT_GT(*oldest, 1u);
		EXPECT_EQ(r.Remaining(), 0u);

		// Server must disconnect after ERR_SEQ_TOO_OLD
		EXPECT_FALSE(ReadFrame(fd).has_value());
		close(fd);
	}

	// 2. Future sequence (from_seq > current_seq) rejected cleanly (also guards UAF fix!)
	{
		int fd = ConnectToSocketWithRetry(m_sockPath);
		ASSERT_GE(fd, 0);
		ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd)).has_value());
		ASSERT_TRUE(SendAll(fd, BuildClientHello(PROTOCOL_VERSION, kTotal + 9999)));

		auto err = ReadFrame(fd);
		ASSERT_TRUE(err.has_value());
		EXPECT_EQ(err->frameType, FrameType::ERR_SEQ_TOO_OLD);
		EXPECT_FALSE(ReadFrame(fd).has_value());
		close(fd);
	}
}

// Task 14 item 9: ERR_VERSION
TEST_F(IpcStreamServerTest, ErrVersionOnProtocolMismatch)
{
	StartServer();

	int fd = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd, 0);
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd)).has_value());

	ASSERT_TRUE(SendAll(fd, BuildClientHello(PROTOCOL_VERSION + 99, 0)));

	auto err = ReadFrame(fd);
	ASSERT_TRUE(err.has_value());
	EXPECT_EQ(err->frameType, FrameType::ERR_VERSION);
	ByteReader r(err->body.data(), err->body.size());
	EXPECT_EQ(r.ReadU16(), PROTOCOL_VERSION);
	ASSERT_TRUE(r.ReadU16().has_value());
	EXPECT_EQ(r.Remaining(), 0u);

	// Server must close connection without crashing
	EXPECT_FALSE(ReadFrame(fd).has_value());
	close(fd);
}

// Task 14 item 10: Unknown frames skipped without disconnect
TEST_F(IpcStreamServerTest, UnknownFrameSkippedWithoutDisconnect)
{
	StartServer();

	int fd = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd, 0);
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd)).has_value());
	ASSERT_TRUE(SendAll(fd, BuildClientHello(PROTOCOL_VERSION, 0)));
	ASSERT_EQ(ReadFrame(fd)->frameType, FrameType::ACK);

	// Send an unknown frame type (0x7F) from client to server while LIVE
	ByteWriter unknown;
	unknown.WriteU32(0x11223344);
	unknown.WriteString("future_extension");
	unknown.PrependFrameHeader(0x7F);
	ASSERT_TRUE(SendAll(fd, unknown.TakeData()));

	// Server must stay connected and deliver next FLOW_DELTA
	std::this_thread::sleep_for(Milliseconds(50));
	m_server->OnOrderedEvent(processing::SequencedEvent{ 1, MakeFlowCreated(55, 2222, 60000, 512) });

	auto f = ReadFrame(fd);
	ASSERT_TRUE(f.has_value());
	if (f->frameType == FrameType::HEARTBEAT)
	{
		f = ReadFrame(fd);
		ASSERT_TRUE(f.has_value());
	}
	EXPECT_EQ(f->frameType, FrameType::FLOW_DELTA);
	auto d = DecodeFlowDelta(*f);
	ASSERT_TRUE(d.has_value());
	EXPECT_EQ(d->flowId, 55u);

	close(fd);
}

// Overflow -> RESYNC_REQUIRED + disconnect
TEST_F(IpcStreamServerTest, QueueOverflowSendsResyncRequiredAndDisconnects)
{
	StartServer(/*queueCapacity=*/4);

	int fd = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd, 0);
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd)).has_value());
	ASSERT_TRUE(SendAll(fd, BuildClientHello(PROTOCOL_VERSION, 0)));
	ASSERT_EQ(ReadFrame(fd)->frameType, FrameType::ACK);

	// Wait slightly so server enters epoll_wait(100ms), then push > capacity events at once
	std::this_thread::sleep_for(Milliseconds(20));
	for (uint64_t s = 1; s <= 128; ++s)
	{
		m_server->OnOrderedEvent(processing::SequencedEvent{ s, MakeFlowUpdated(1, 101, 50001, s) });
	}

	bool sawResync = false;
	while (auto f = ReadFrame(fd))
	{
		if (f->frameType == FrameType::RESYNC_REQUIRED)
		{
			sawResync = true;
			ByteReader r(f->body.data(), f->body.size());
			EXPECT_EQ(r.ReadU8(), ResyncReason::QUEUE_OVERFLOW);
			break;
		}
	}
	EXPECT_TRUE(sawResync);
	EXPECT_FALSE(ReadFrame(fd).has_value());
	close(fd);
}

// Slow client (> 64 KiB pending buffer) is disconnected without starving healthy clients
TEST_F(IpcStreamServerTest, SlowClientEvictedWithoutDroppingFastClient)
{
	// Long hostname increases frame size (~200 bytes) to fill socket + 64KiB buffer quickly
	m_dnsCache.Insert(MakeIPv4("93.184.216.34"), std::string(180, 'a'), hostname::ResolutionSource::SNI, Seconds(60));
	StartServer(32768);

	int slowFd = ConnectToSocketWithRetry(m_sockPath);
	int fastFd = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(slowFd, 0);
	ASSERT_GE(fastFd, 0);

	// Handshake both
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(slowFd)).has_value());
	ASSERT_TRUE(SendAll(slowFd, BuildClientHello(PROTOCOL_VERSION, 0)));
	ASSERT_EQ(ReadFrame(slowFd)->frameType, FrameType::ACK);

	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fastFd)).has_value());
	ASSERT_TRUE(SendAll(fastFd, BuildClientHello(PROTOCOL_VERSION, 0)));
	ASSERT_EQ(ReadFrame(fastFd)->frameType, FrameType::ACK);

	// Fast client drains continuously in a reader thread; slow client stops reading completely
	std::atomic<uint64_t> fastCount{ 0 };
	std::thread reader([&]()
		{
			while (auto f = ReadFrame(fastFd))
			{
				if (f->frameType == FrameType::FLOW_DELTA)
				{
					fastCount.fetch_add(1);
				}
			}
		});

	constexpr uint64_t kBurst = 6000; // ~1.8 MiB > Linux AF_UNIX sndbuf + 64 KiB
	for (uint64_t s = 1; s <= kBurst; ++s)
	{
		m_server->OnOrderedEvent(processing::SequencedEvent{ s, MakeFlowUpdated(1, 101, 50001, s) });
		if (s % 1000 == 0)
		{
			std::this_thread::sleep_for(Milliseconds(20));
		}
	}

	auto deadline = Steady_Clock::now() + Seconds(5);
	while (fastCount.load() < kBurst && Steady_Clock::now() < deadline)
	{
		std::this_thread::sleep_for(Milliseconds(20));
	}
	EXPECT_EQ(fastCount.load(), kBurst);

	// Slow client should eventually hit EOF after server closed it (may read buffered frames first)
	while (ReadFrame(slowFd).has_value()) {}
	close(slowFd);

	// Fast client socket closed cleanly during TearDown
	shutdown(fastFd, SHUT_RDWR);
	close(fastFd);
	reader.join();
}

TEST(WireProtocolTest, IpcV3ProcessEventRoundTripAndUnchangedFlowDelta)
{
	EXPECT_EQ(IPC_SCHEMA_VERSION, 3u);

	hostname::DnsCache dnsCache;
	IpcMapper mapper(dnsCache);

	auto decodeRawFrame = [](const std::vector<uint8_t>& bytes) -> DecodedFrame
	{
		ByteReader hdr(bytes.data(), bytes.size());
		auto len = hdr.ReadU32();
		auto type = hdr.ReadU8();
		EXPECT_TRUE(len.has_value());
		EXPECT_TRUE(type.has_value());
		DecodedFrame f;
		f.payloadLength = *len;
		f.frameType = *type;
		f.body.assign(bytes.begin() + 5, bytes.end());
		return f;
	};

	// Root process CREATED -> (0, 0) parent and end_time = 0
	process::ProcessInfo rootProc{ 5000, 100, std::nullopt, "spotify", "/usr/share/spotify/spotify", 0, 0 };
	auto rawRoot = mapper.Serialize(processing::SequencedEvent{ 1, processing::ProcessDiscoveredEvent{ rootProc } });
	auto decRoot = DecodeProcessEvent(decodeRawFrame(rawRoot));
	ASSERT_TRUE(decRoot.has_value());
	EXPECT_EQ(decRoot->seq, 1u);
	EXPECT_EQ(decRoot->changeType, ProcessChangeType::CREATED);
	EXPECT_EQ(decRoot->pid, 5000u);
	EXPECT_EQ(decRoot->startTime, 100u);
	EXPECT_EQ(decRoot->endTime, 0u);
	EXPECT_EQ(decRoot->parentPid, 0u);
	EXPECT_EQ(decRoot->parentStartTime, 0u);
	EXPECT_EQ(decRoot->name, "spotify");
	EXPECT_EQ(decRoot->exePath, "/usr/share/spotify/spotify");

	// Child process CREATED & CLOSED -> uniform payload preserves non-zero parent identity
	process::ProcessInfo childProc{ 5120, 300, std::nullopt, "spotify", "/usr/share/spotify/spotify", 5000, 100 };
	auto rawChildCreated = mapper.Serialize(processing::SequencedEvent{ 2, processing::ProcessDiscoveredEvent{ childProc } });
	auto decChildCreated = DecodeProcessEvent(decodeRawFrame(rawChildCreated));
	ASSERT_TRUE(decChildCreated.has_value());
	EXPECT_EQ(decChildCreated->changeType, ProcessChangeType::CREATED);
	EXPECT_EQ(decChildCreated->pid, 5120u);
	EXPECT_EQ(decChildCreated->parentPid, 5000u);
	EXPECT_EQ(decChildCreated->parentStartTime, 100u);

	childProc.end_time = 9999;
	auto rawChildClosed = mapper.Serialize(processing::SequencedEvent{ 3, processing::ProcessClosedEvent{ childProc } });
	auto decChildClosed = DecodeProcessEvent(decodeRawFrame(rawChildClosed));
	ASSERT_TRUE(decChildClosed.has_value());
	EXPECT_EQ(decChildClosed->changeType, ProcessChangeType::CLOSED);
	EXPECT_EQ(decChildClosed->endTime, 9999u);
	EXPECT_EQ(decChildClosed->parentPid, 5000u);
	EXPECT_EQ(decChildClosed->parentStartTime, 100u);

	// FLOW_DELTA wire layout remains unchanged
	auto rawFlow = mapper.Serialize(processing::SequencedEvent{ 4, MakeFlowCreated(10, 5120, 50001, 512) });
	auto decFlow = DecodeFlowDelta(decodeRawFrame(rawFlow));
	ASSERT_TRUE(decFlow.has_value());
	EXPECT_EQ(decFlow->seq, 4u);
	EXPECT_EQ(decFlow->pid, 5120u);
}

TEST_F(IpcStreamServerTest, ReplayAndLiveStreamPreserveProcessDiscoveredBeforeFlowOrdering)
{
	StartServer();

	process::ProcessInfo procA{ 5000, 100, std::nullopt, "spotify", "/usr/share/spotify/spotify", 0, 0 };
	process::ProcessInfo procB{ 5050, 200, std::nullopt, "spotify", "/usr/share/spotify/spotify", 5000, 100 };
	process::ProcessInfo procC{ 5120, 300, std::nullopt, "spotify", "/usr/share/spotify/spotify", 5050, 200 };

	m_server->OnOrderedEvent(processing::SequencedEvent{ 1, processing::ProcessDiscoveredEvent{ procA } });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 2, processing::ProcessDiscoveredEvent{ procB } });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 3, processing::ProcessDiscoveredEvent{ procC } });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 4, MakeFlowCreated(99, 5120, 50010, 1024) });
	std::this_thread::sleep_for(Milliseconds(50));

	// Full replay from seq=0 verifies A -> B -> C -> FlowCreated(C) order
	int fd1 = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd1, 0);
	auto helloFrame1 = ReadFrame(fd1);
	ASSERT_TRUE(helloFrame1.has_value());
	auto hello1 = DecodeDaemonHello(*helloFrame1);
	ASSERT_TRUE(hello1.has_value());
	EXPECT_EQ(hello1->schemaVersion, IPC_SCHEMA_VERSION);
	ASSERT_TRUE(SendAll(fd1, BuildClientHello(PROTOCOL_VERSION, 0)));

	auto ack1 = ReadFrame(fd1);
	ASSERT_TRUE(ack1.has_value());
	ASSERT_EQ(ack1->frameType, FrameType::ACK);
	ByteReader ar1(ack1->body.data(), ack1->body.size());
	EXPECT_EQ(ar1.ReadU64(), 1u);
	EXPECT_EQ(ar1.ReadU32(), 4u);

	auto nextNonHeartbeat = [&](int sockFd) -> std::optional<DecodedFrame>
	{
		while (true)
		{
			auto frame = ReadFrame(sockFd);
			if (!frame || frame->frameType != FrameType::HEARTBEAT)
			{
				return frame;
			}
		}
	};
	auto nextProcess = [&](int sockFd) -> std::optional<DecodedProcessEvent>
	{
		auto frame = nextNonHeartbeat(sockFd);
		return frame ? DecodeProcessEvent(*frame) : std::nullopt;
	};
	auto nextFlow = [&](int sockFd) -> std::optional<DecodedFlowDelta>
	{
		auto frame = nextNonHeartbeat(sockFd);
		return frame ? DecodeFlowDelta(*frame) : std::nullopt;
	};

	auto f1 = nextProcess(fd1);
	auto f2 = nextProcess(fd1);
	auto f3 = nextProcess(fd1);
	auto f4 = nextFlow(fd1);
	ASSERT_TRUE(f1 && f2 && f3 && f4);
	EXPECT_EQ(f1->seq, 1u);
	EXPECT_EQ(f1->pid, 5000u);
	EXPECT_EQ(f1->parentPid, 0u);
	EXPECT_EQ(f2->seq, 2u);
	EXPECT_EQ(f2->pid, 5050u);
	EXPECT_EQ(f2->parentPid, 5000u);
	EXPECT_EQ(f3->seq, 3u);
	EXPECT_EQ(f3->pid, 5120u);
	EXPECT_EQ(f3->parentPid, 5050u);
	EXPECT_EQ(f4->seq, 4u);
	EXPECT_EQ(f4->pid, 5120u);
	close(fd1);

	// Reconnect from seq=2 replays C + Flow(C), then receives live ProcessClosed(C) with parent preserved
	int fd2 = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd2, 0);
	auto helloFrame2 = ReadFrame(fd2);
	ASSERT_TRUE(helloFrame2.has_value());
	ASSERT_TRUE(DecodeDaemonHello(*helloFrame2).has_value());
	ASSERT_TRUE(SendAll(fd2, BuildClientHello(PROTOCOL_VERSION, 2)));

	auto ack2 = ReadFrame(fd2);
	ASSERT_TRUE(ack2.has_value());
	ASSERT_EQ(ack2->frameType, FrameType::ACK);

	auto r3 = nextProcess(fd2);
	auto r4 = nextFlow(fd2);
	ASSERT_TRUE(r3 && r4);
	EXPECT_EQ(r3->seq, 3u);
	EXPECT_EQ(r4->seq, 4u);

	procC.end_time = 8888;
	m_server->OnOrderedEvent(processing::SequencedEvent{ 5, processing::ProcessClosedEvent{ procC } });
	auto r5 = nextProcess(fd2);
	ASSERT_TRUE(r5.has_value());
	EXPECT_EQ(r5->seq, 5u);
	EXPECT_EQ(r5->changeType, ProcessChangeType::CLOSED);
	EXPECT_EQ(r5->pid, 5120u);
	EXPECT_EQ(r5->endTime, 8888u);
	EXPECT_EQ(r5->parentPid, 5050u);
	EXPECT_EQ(r5->parentStartTime, 200u);
	close(fd2);
}