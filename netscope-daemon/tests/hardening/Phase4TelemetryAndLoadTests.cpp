#include <gtest/gtest.h>

#include <activity/DomainEvent.h>
#include <cache/DnsCache.h>
#include <config/Config.h>
#include <database/SQLiteDatabase.h>
#include <event/BoundedEventQueue.h>
#include <mapper/IpcMapper.h>
#include <model/FlowSnapshot.h>
#include <model/IPAddress.h>
#include <persistence/PersistenceService.h>
#include <protocol/WireProtocol.h>
#include <resolver/RdnsResolver.h>
#include <schema/SchemaManager.h>
#include <server/IpcStreamServer.h>
#include <time/TimeUtils.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace
{
	using namespace netscope;

	flow::IPAddress MakeIPv4(const char* dotted)
	{
		uint32_t raw = 0;
		EXPECT_EQ(inet_pton(AF_INET, dotted, &raw), 1);
		return flow::IPAddress::IPv4(raw);
	}

	processing::FlowCreatedEvent MakeFlowCreated(
		uint64_t flowId,
		uint32_t pid,
		uint16_t srcPort,
		uint64_t bytes,
		uint32_t ifindex)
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
		ev.ifindex = ifindex;

		flow::FlowSnapshot snap(ev);
		snap.flow_id = flowId;
		snap.process_start_time = 1700000000000ULL + pid;
		snap.uid = 0u;
		snap.key = flow::FlowKey::Create(snap.source, snap.destination, snap.protocol);
		snap.firstSeen = System_Clock::now();
		snap.lastSeen = snap.firstSeen;
		snap.statistics.uploadBytes = bytes;
		snap.statistics.uploadPackets = 1;
		snap.state = flow::FlowState::ACTIVE;

		process::ProcessInfo proc{};
		proc.pid = pid;
		proc.start_time = snap.process_start_time;
		proc.uid = 0u;
		proc.name = "bench-worker";
		proc.exe_path = "/usr/bin/bench-worker";

		return processing::FlowCreatedEvent{ std::move(snap), std::move(proc) };
	}

	processing::FlowUpdatedEvent MakeFlowUpdated(
		uint64_t flowId,
		uint32_t pid,
		uint16_t srcPort,
		uint64_t totalBytes,
		uint32_t ifindex)
	{
		NetworkEvent ev{};
		ev.pid = pid;
		ev.tid = pid;
		ev.bytes = totalBytes;
		ev.type = NetworkEventType::PACKET;
		ev.protocol = flow::Protocol::TCP;
		ev.direction = Direction::OUTGOING;
		ev.family = flow::AddressFamily::IPv4;
		ev.sourcePort = srcPort;
		ev.destinationPort = 443;
		ev.sourceAddress = MakeIPv4("10.0.0.2");
		ev.destinationAddress = MakeIPv4("93.184.216.34");
		ev.ifindex = ifindex;

		flow::FlowSnapshot snap(ev);
		snap.flow_id = flowId;
		snap.process_start_time = 1700000000000ULL + pid;
		snap.uid = 0u;
		snap.key = flow::FlowKey::Create(snap.source, snap.destination, snap.protocol);
		snap.firstSeen = System_Clock::now();
		snap.lastSeen = snap.firstSeen;
		snap.statistics.uploadBytes = totalBytes;
		snap.statistics.uploadPackets = 2;
		snap.state = flow::FlowState::ACTIVE;

		return processing::FlowUpdatedEvent{ std::move(snap) };
	}

	bool SendAll(int fd, const std::vector<uint8_t>& bytes)
	{
		size_t offset = 0;
		while (offset < bytes.size())
		{
			ssize_t n = ::send(fd, bytes.data() + offset, bytes.size() - offset, MSG_NOSIGNAL);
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

	bool ReadExact(int fd, uint8_t* dst, size_t len, int timeoutMs = 5000)
	{
		size_t offset = 0;
		while (offset < len)
		{
			struct pollfd pfd{};
			pfd.fd = fd;
			pfd.events = POLLIN;
			int prc = ::poll(&pfd, 1, timeoutMs);
			if (prc < 0)
			{
				if (errno == EINTR) continue;
				return false;
			}
			if (prc == 0)
			{
				return false;
			}

			ssize_t n = ::recv(fd, dst + offset, len - offset, 0);
			if (n > 0)
			{
				offset += static_cast<size_t>(n);
			}
			else if (n == 0)
			{
				return false;
			}
			else if (errno != EINTR)
			{
				return false;
			}
		}
		return true;
	}

	struct WireFrame
	{
		uint8_t frameType = 0;
		std::vector<uint8_t> body;
	};

	std::optional<WireFrame> ReadWireFrame(int fd, int timeoutMs = 5000)
	{
		uint8_t hdr[5]{};
		if (!ReadExact(fd, hdr, sizeof(hdr), timeoutMs))
		{
			return std::nullopt;
		}
		const uint32_t payloadLen =
			static_cast<uint32_t>(hdr[0]) |
			(static_cast<uint32_t>(hdr[1]) << 8) |
			(static_cast<uint32_t>(hdr[2]) << 16) |
			(static_cast<uint32_t>(hdr[3]) << 24);
		if (payloadLen < 1 || payloadLen > ipc::MAX_PAYLOAD_SIZE)
		{
			return std::nullopt;
		}

		WireFrame frame;
		frame.frameType = hdr[4];
		frame.body.resize(payloadLen - 1);
		if (!frame.body.empty() && !ReadExact(fd, frame.body.data(), frame.body.size(), timeoutMs))
		{
			return std::nullopt;
		}
		return frame;
	}

	std::vector<uint8_t> BuildClientHello(uint16_t protoVer, uint64_t fromSeq)
	{
		ipc::ByteWriter w;
		w.WriteU16(protoVer);
		w.WriteU64(fromSeq);
		w.PrependFrameHeader(ipc::FrameType::CLIENT_HELLO);
		return w.TakeData();
	}

	int ConnectUdsWithRetry(const std::string& sockPath, int rcvBufBytes = 0)
	{
		for (int attempt = 0; attempt < 50; ++attempt)
		{
			int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
			if (fd < 0) continue;

			if (rcvBufBytes > 0)
			{
				::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvBufBytes, sizeof(rcvBufBytes));
			}

			struct sockaddr_un addr{};
			addr.sun_family = AF_UNIX;
			std::strncpy(addr.sun_path, sockPath.c_str(), sizeof(addr.sun_path) - 1);
			if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0)
			{
				return fd;
			}
			::close(fd);
			std::this_thread::sleep_for(Milliseconds(10));
		}
		return -1;
	}

	class Phase4TelemetryAndLoadTest : public ::testing::Test
	{
	protected:
		void SetUp() override
		{
			m_tempDir = fs::temp_directory_path() / ("netscope_phase4_" + std::to_string(::getpid()));
			fs::remove_all(m_tempDir);
			fs::create_directories(m_tempDir);
		}

		void TearDown() override
		{
			fs::remove_all(m_tempDir);
		}

		std::string TempPath(const std::string& filename) const
		{
			return (m_tempDir / filename).string();
		}

		fs::path m_tempDir;
	};
}

TEST_F(Phase4TelemetryAndLoadTest, BoundedEventQueueTracksHighWatermarkPushesAndDrops)
{
	BoundedEventQueue<int> queue(3);

	EXPECT_EQ(queue.TryPush(10), QueuePushResult::OK);
	EXPECT_EQ(queue.TryPush(20), QueuePushResult::OK);
	EXPECT_EQ(queue.TryPush(30), QueuePushResult::OK);
	EXPECT_EQ(queue.TryPush(40), QueuePushResult::FULL);
	EXPECT_EQ(queue.PushFor(50, Milliseconds(5)), QueuePushResult::TIMEOUT);

	EXPECT_EQ(queue.HighWatermark(), 3u);
	EXPECT_EQ(queue.TotalPushed(), 3u);
	EXPECT_EQ(queue.TotalDropped(), 2u);

	ASSERT_EQ(queue.Pop(), 10);
	ASSERT_EQ(queue.TryPop(), 20);

	auto m = queue.GetMetrics();
	EXPECT_EQ(m.currentSize, 1u);
	EXPECT_EQ(m.capacity, 3u);
	EXPECT_EQ(m.highWatermark, 3u);
	EXPECT_EQ(m.totalPushed, 3u);
	EXPECT_EQ(m.totalDropped, 2u);

	// Shutdown must reject new items without counting them as capacity drops.
	queue.Shutdown();
	EXPECT_EQ(queue.TryPush(60), QueuePushResult::SHUTDOWN);
	EXPECT_EQ(queue.TotalDropped(), 2u);
	ASSERT_EQ(queue.Pop(), 30);
	EXPECT_FALSE(queue.Pop().has_value());
}

TEST_F(Phase4TelemetryAndLoadTest, IpcStreamServerIsolatesSlowClientDisconnectAndServesFastClient)
{
	Config cfg;
	cfg.heartbeatInterval = Seconds(5);
	Config::Initialize(cfg);

	const std::string sockPath = TempPath("ipc_backpressure.sock");
	hostname::DnsCache dnsCache;

	auto adminResolver = [](int) -> std::optional<ipc::PeerCredentials>
	{
		return ipc::PeerCredentials{ 0u, static_cast<uint32_t>(::getpid()), true };
	};

	ipc::IpcStreamServer server(
		dnsCache,
		sockPath,
		0xFACE1234ULL,
		static_cast<uint32_t>(::getpid()),
		/*queueCapacity=*/65536,
		nullptr,
		{},
		adminResolver);

	std::thread serverThread([&]() { server.Run(); });

	// Slow client shrinks SO_RCVBUF and stops draining after ACK so server pendingWriteBuffer trips 2 MiB limit.
	int fdSlow = ConnectUdsWithRetry(sockPath, /*rcvBufBytes=*/2048);
	int fdFast = ConnectUdsWithRetry(sockPath);
	ASSERT_GE(fdSlow, 0);
	ASSERT_GE(fdFast, 0);

	auto helloSlow = ReadWireFrame(fdSlow);
	auto helloFast = ReadWireFrame(fdFast);
	ASSERT_TRUE(helloSlow.has_value() && helloSlow->frameType == ipc::FrameType::DAEMON_HELLO);
	ASSERT_TRUE(helloFast.has_value() && helloFast->frameType == ipc::FrameType::DAEMON_HELLO);

	ASSERT_TRUE(SendAll(fdSlow, BuildClientHello(ipc::PROTOCOL_VERSION, 0)));
	ASSERT_TRUE(SendAll(fdFast, BuildClientHello(ipc::PROTOCOL_VERSION, 0)));

	auto ackSlow = ReadWireFrame(fdSlow);
	auto ackFast = ReadWireFrame(fdFast);
	ASSERT_TRUE(ackSlow.has_value() && ackSlow->frameType == ipc::FrameType::ACK);
	ASSERT_TRUE(ackFast.has_value() && ackFast->frameType == ipc::FrameType::ACK);
	EXPECT_EQ(server.GetClientCount(), 2u);

	constexpr uint64_t kUpdateCount = 30000;
	constexpr uint64_t kFinalSeq = 1 + kUpdateCount;

	std::atomic<uint64_t> fastFramesReceived{ 0 };
	std::atomic<uint64_t> fastMaxSeq{ 0 };
	std::atomic<bool> fastSeqMonotonic{ true };

	std::thread fastReader([&]()
	{
		uint64_t prevSeq = 0;
		while (fastMaxSeq.load(std::memory_order_acquire) < kFinalSeq)
		{
			auto frame = ReadWireFrame(fdFast, 5000);
			if (!frame.has_value())
			{
				break;
			}
			if (frame->frameType != ipc::FrameType::FLOW_DELTA)
			{
				continue;
			}
			ipc::ByteReader r(frame->body.data(), frame->body.size());
			auto seq = r.ReadU64();
			if (!seq.has_value() || *seq <= prevSeq)
			{
				fastSeqMonotonic.store(false, std::memory_order_release);
				break;
			}
			prevSeq = *seq;
			fastFramesReceived.fetch_add(1, std::memory_order_relaxed);
			fastMaxSeq.store(*seq, std::memory_order_release);
		}
	});

	server.OnOrderedEvent(processing::SequencedEvent{
		1, MakeFlowCreated(100, 4242, 45000, 1024, 1)
	});
	for (uint64_t i = 0; i < kUpdateCount; ++i)
	{
		server.OnOrderedEvent(processing::SequencedEvent{
			2 + i, MakeFlowUpdated(100, 4242, 45000, 2048 + (i * 1500), 1)
		});
		if ((i + 1) % 500 == 0)
		{
			std::this_thread::sleep_for(Milliseconds(1));
		}
	}

	fastReader.join();

	// Wait briefly for server metrics to reflect the slow-client disconnect cleanly.
	const auto deadline = Steady_Clock::now() + Seconds(5);
	while (Steady_Clock::now() < deadline)
	{
		auto metrics = server.GetMetrics();
		if (metrics.slowClientDisconnects >= 1 && metrics.activeClients == 1)
		{
			break;
		}
		std::this_thread::sleep_for(Milliseconds(10));
	}

	auto metrics = server.GetMetrics();
	EXPECT_TRUE(fastSeqMonotonic.load(std::memory_order_acquire));
	EXPECT_EQ(fastFramesReceived.load(std::memory_order_relaxed), kFinalSeq);
	EXPECT_EQ(fastMaxSeq.load(std::memory_order_acquire), kFinalSeq);
	EXPECT_GE(metrics.slowClientDisconnects, 1u);
	EXPECT_EQ(metrics.activeClients, 1u);
	EXPECT_GE(metrics.queue.highWatermark, 1u);
	EXPECT_EQ(metrics.queue.totalDropped, 0u);
	EXPECT_EQ(metrics.totalEventsProcessed, kFinalSeq);
	EXPECT_EQ(metrics.queueOverflows, 0u);

	::close(fdSlow);
	::close(fdFast);
	server.Stop();
	serverThread.join();
}

TEST_F(Phase4TelemetryAndLoadTest, PersistenceServiceTracksCoalescedBatchesAndRetentionMetrics)
{
	const uint32_t loIfIndex = if_nametoindex("lo");
	ASSERT_GT(loIfIndex, 0u);

	Config cfg;
	cfg.persistenceBatchSize = 500;
	cfg.persistenceBatchDelay = Milliseconds(20);
	cfg.persistenceQueueCapacity = 4096;
	cfg.hourlyRetentionDays = 7;
	cfg.dailyRetentionDays = 30;
	cfg.retentionHours = 0;
	Config::Initialize(cfg);

	storage::SQLiteDatabase db;
	ASSERT_TRUE(db.Open(TempPath("phase4_metrics.db")));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	std::thread worker([&]() { persistence.RunLoop(); });

	constexpr uint64_t kFlowCount = 4;
	constexpr uint64_t kUpdatesPerFlow = 100;
	uint64_t seq = 1;

	for (uint64_t f = 0; f < kFlowCount; ++f)
	{
		persistence.OnOrderedEvent(processing::SequencedEvent{
			seq++,
			MakeFlowCreated(1000 + f, static_cast<uint32_t>(5000 + f), static_cast<uint16_t>(51000 + f), 500, loIfIndex)
		});
	}
	for (uint64_t u = 1; u <= kUpdatesPerFlow; ++u)
	{
		for (uint64_t f = 0; f < kFlowCount; ++f)
		{
			persistence.OnOrderedEvent(processing::SequencedEvent{
				seq++,
				MakeFlowUpdated(1000 + f, static_cast<uint32_t>(5000 + f), static_cast<uint16_t>(51000 + f), 500 + (u * 1000), loIfIndex)
			});
		}
	}

	const uint64_t totalEvents = seq - 1;
	const auto deadline = Steady_Clock::now() + Seconds(5);
	while (Steady_Clock::now() < deadline)
	{
		auto m = persistence.GetMetrics();
		if (m.rawEventsInBatches >= totalEvents && m.queue.currentSize == 0)
		{
			break;
		}
		std::this_thread::sleep_for(Milliseconds(10));
	}

	persistence.RunRetention();
	persistence.RunRetention();

	persistence.Stop();
	ASSERT_TRUE(persistence.WaitForCompletion(Seconds(5)));
	worker.join();

	auto metrics = persistence.GetMetrics();
	EXPECT_EQ(metrics.health, storage::PersistenceHealth::HEALTHY);
	EXPECT_GE(metrics.batchesCommitted, 1u);
	EXPECT_EQ(metrics.rawEventsInBatches, totalEvents);
	EXPECT_LT(metrics.coalescedEventsPersisted, metrics.rawEventsInBatches);
	EXPECT_GE(metrics.queue.highWatermark, 1u);
	EXPECT_EQ(metrics.queue.totalDropped, 0u);
	EXPECT_EQ(metrics.batchRetries, 0u);
	EXPECT_EQ(metrics.retentionRuns, 2u);
	EXPECT_EQ(metrics.retentionFailures, 0u);

	rdns.Stop();
	db.Close();
}
