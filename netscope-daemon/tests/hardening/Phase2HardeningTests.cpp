#include <gtest/gtest.h>

#include <config/Config.h>
#include <time/TimeUtils.h>
#include <event/BoundedEventQueue.h>
#include <event/CloseReason.h>
#include <event/NetworkEvent.h>
#include <activity/DomainEvent.h>
#include <model/IPAddress.h>
#include <model/FlowSnapshot.h>
#include <model/ProcessInfo.h>
#include <tracker/IBpfTracker.h>
#include <ProcessManager.h>
#include <manager/FlowManager.h>
#include <runtime/CaptureRuntime.h>
#include <coordinator/NetworkCoordinator.h>
#include <pipeline/ProcessingPipeline.h>
#include <pipeline/IContextProcessor.h>
#include <pipeline/ProcessingContext.h>
#include <pipeline/LifecycleContext.h>
#include <dispatcher/PacketDispatcher.h>
#include <lifecycle/LifecycleScheduler.h>
#include <cache/DnsCache.h>
#include <resolver/RdnsResolver.h>
#include <net/InterfaceResolver.h>
#include <database/IDatabase.h>
#include <database/SQLiteDatabase.h>
#include <database/Statement.h>
#include <schema/SchemaManager.h>
#include <persistence/PersistenceService.h>
#include <repository/AppStateRepository.h>
#include <repository/FlowRepository.h>
#include <repository/ProcessRepository.h>
#include <protocol/WireProtocol.h>
#include <mapper/IpcMapper.h>
#include <server/IpcStreamServer.h>

#include <arpa/inet.h>
#include <grp.h>
#include <net/if.h>
#include <poll.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace
{
	using namespace netscope;

	// ── Fault-injecting IDatabase wrapper around real SQLiteDatabase ──
	class FaultInjectingDatabase : public storage::IDatabase
	{
	public:
		storage::DatabaseResult Open(const std::string& path) override
		{
			return m_inner.Open(path);
		}

		void Close() override
		{
			m_inner.Close();
		}

		bool IsOpen() const override
		{
			return m_inner.IsOpen();
		}

		storage::DatabaseResult Execute(const std::string& sql) override
		{
			{
				std::lock_guard lock(m_faultMutex);
				if (!m_failExecuteSubstring.empty() &&
					m_failExecuteCount > 0 &&
					sql.find(m_failExecuteSubstring) != std::string::npos)
				{
					--m_failExecuteCount;
					return storage::DatabaseResult::Failure(
						storage::DatabaseStatus::FAILED,
						storage::DatabaseError::EXECUTE_FAILED,
						"Injected Execute failure");
				}
			}
			return m_inner.Execute(sql);
		}

		storage::DatabaseResult Prepare(const std::string& sql, std::unique_ptr<storage::Statement>& statement) override
		{
			{
				std::lock_guard lock(m_faultMutex);
				if (!m_failPrepareSubstring.empty() &&
					m_failPrepareCount > 0 &&
					sql.find(m_failPrepareSubstring) != std::string::npos)
				{
					--m_failPrepareCount;
					return storage::DatabaseResult::Failure(
						storage::DatabaseStatus::FAILED,
						storage::DatabaseError::PREPARE_FAILED,
						"Injected Prepare failure");
				}
			}
			return m_inner.Prepare(sql, statement);
		}

		storage::DatabaseResult BeginTransaction() override
		{
			int prev = failBeginCount.load(std::memory_order_acquire);
			while (prev > 0 && !failBeginCount.compare_exchange_weak(prev, prev - 1)) {}
			if (prev > 0)
			{
				return storage::DatabaseResult::Failure(
					storage::DatabaseStatus::FAILED,
					storage::DatabaseError::TRANSACTION_FAILED,
					"Injected BeginTransaction failure");
			}
			return m_inner.BeginTransaction();
		}

		storage::DatabaseResult Commit() override
		{
			commitCalls.fetch_add(1, std::memory_order_relaxed);
			{
				std::unique_lock lock(m_blockMutex);
				if (m_blockCommit)
				{
					m_blockCommit = false;
					m_enteredCommit = true;
					m_blockCv.notify_all();
					m_blockCv.wait(lock, [this]() { return m_releaseCommit; });
				}
			}

			int prev = failCommitCount.load(std::memory_order_acquire);
			while (prev > 0 && !failCommitCount.compare_exchange_weak(prev, prev - 1)) {}
			if (prev > 0)
			{
				return storage::DatabaseResult::Failure(
					storage::DatabaseStatus::FAILED,
					storage::DatabaseError::TRANSACTION_FAILED,
					"Injected Commit failure");
			}
			return m_inner.Commit();
		}

		storage::DatabaseResult Rollback() override
		{
			rollbackCalls.fetch_add(1, std::memory_order_relaxed);
			return m_inner.Rollback();
		}

		storage::DatabaseResult CheckpointWal() override
		{
			return m_inner.CheckpointWal();
		}

		void SetPrepareFailure(const std::string& substr, int count)
		{
			std::lock_guard lock(m_faultMutex);
			m_failPrepareSubstring = substr;
			m_failPrepareCount = count;
		}

		void SetExecuteFailure(const std::string& substr, int count)
		{
			std::lock_guard lock(m_faultMutex);
			m_failExecuteSubstring = substr;
			m_failExecuteCount = count;
		}

		void ArmCommitBlock()
		{
			std::lock_guard lock(m_blockMutex);
			m_blockCommit = true;
			m_enteredCommit = false;
			m_releaseCommit = false;
		}

		bool WaitUntilEnteredCommit(Milliseconds timeout)
		{
			std::unique_lock lock(m_blockMutex);
			return m_blockCv.wait_for(lock, timeout, [this]() { return m_enteredCommit; });
		}

		void ReleaseCommit()
		{
			{
				std::lock_guard lock(m_blockMutex);
				m_releaseCommit = true;
			}
			m_blockCv.notify_all();
		}

		std::atomic<int> failBeginCount{ 0 };
		std::atomic<int> failCommitCount{ 0 };
		std::atomic<int> commitCalls{ 0 };
		std::atomic<int> rollbackCalls{ 0 };

	private:
		storage::SQLiteDatabase m_inner;

		std::mutex m_faultMutex;
		std::string m_failPrepareSubstring;
		int m_failPrepareCount{ 0 };
		std::string m_failExecuteSubstring;
		int m_failExecuteCount{ 0 };

		std::mutex m_blockMutex;
		std::condition_variable m_blockCv;
		bool m_blockCommit{ false };
		bool m_enteredCommit{ false };
		bool m_releaseCommit{ false };
	};

	// ── Deterministic pipe-backed child process (/proc/<pid>/stat real entry) ──
	class ScopedChildProcess
	{
	public:
		ScopedChildProcess() = default;
		ScopedChildProcess(const ScopedChildProcess&) = delete;
		ScopedChildProcess& operator=(const ScopedChildProcess&) = delete;

		~ScopedChildProcess()
		{
			TerminateAndWait();
		}

		bool Spawn()
		{
			int pipeFds[2]{ -1, -1 };
			if (::pipe(pipeFds) != 0)
			{
				return false;
			}

			pid_t pid = ::fork();
			if (pid < 0)
			{
				::close(pipeFds[0]);
				::close(pipeFds[1]);
				return false;
			}

			if (pid == 0)
			{
				::close(pipeFds[1]);
				char buf = 0;
				while (::read(pipeFds[0], &buf, 1) > 0) {}
				::close(pipeFds[0]);
				::_exit(0);
			}

			::close(pipeFds[0]);
			m_pipeWriteFd = pipeFds[1];
			m_pid = static_cast<uint32_t>(pid);
			return true;
		}

		void TerminateAndWait()
		{
			if (m_pipeWriteFd != -1)
			{
				::close(m_pipeWriteFd);
				m_pipeWriteFd = -1;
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
		int m_pipeWriteFd = -1;
	};

	class DummyBpfTracker : public IBpfTracker
	{
	public:
		bool TrackPid(uint32_t pid) const override
		{
			std::lock_guard lock(m_mutex);
			m_tracked.push_back(pid);
			return true;
		}

		void UntrackPid(uint32_t pid) const override
		{
			std::lock_guard lock(m_mutex);
			m_untracked.push_back(pid);
		}

		size_t TrackCount(uint32_t pid) const
		{
			std::lock_guard lock(m_mutex);
			return static_cast<size_t>(std::count(m_tracked.begin(), m_tracked.end(), pid));
		}

		size_t UntrackCount(uint32_t pid) const
		{
			std::lock_guard lock(m_mutex);
			return static_cast<size_t>(std::count(m_untracked.begin(), m_untracked.end(), pid));
		}

	private:
		mutable std::mutex m_mutex;
		mutable std::vector<uint32_t> m_tracked;
		mutable std::vector<uint32_t> m_untracked;
	};

	class ThrowingStage : public processing::IContextProcessor
	{
	public:
		void Process([[maybe_unused]] processing::ProcessingContext& context) override
		{
			throw std::runtime_error("injected fatal pipeline error");
		}
	};

	flow::IPAddress MakeIPv4(const char* dotted)
	{
		uint32_t raw = 0;
		EXPECT_EQ(inet_pton(AF_INET, dotted, &raw), 1);
		return flow::IPAddress::IPv4(raw);
	}

	NetworkEvent MakePacketEvent(
		uint32_t pid, const char* dstIp, uint16_t srcPort, uint16_t dstPort, uint64_t bytes, uint32_t ifindex = 2)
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
		ev.ifindex = ifindex;
		return ev;
	}

	processing::FlowCreatedEvent MakeFlowCreated(
		uint64_t flowId, uint32_t pid, uint16_t srcPort, uint64_t bytes, uint32_t ifindex = 2, uint64_t startTime = 0)
	{
		NetworkEvent ev = MakePacketEvent(pid, "93.184.216.34", srcPort, 443, bytes, ifindex);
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
		proc.start_time = (startTime > 0) ? startTime : (1700000000000ULL + pid);
		proc.name = "curl";
		proc.exe_path = "/usr/bin/curl";
		proc.uid = static_cast<uint32_t>(::geteuid());
		snap.process_start_time = proc.start_time;
		snap.uid = proc.uid;

		return processing::FlowCreatedEvent{ std::move(snap), std::move(proc) };
	}

	processing::FlowUpdatedEvent MakeFlowUpdated(
		uint64_t flowId, uint32_t pid, uint16_t srcPort, uint64_t totalBytes, uint32_t ifindex = 2)
	{
		NetworkEvent ev = MakePacketEvent(pid, "93.184.216.34", srcPort, 443, totalBytes, ifindex);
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

	std::optional<std::string> QueryScalarText(storage::IDatabase& db, const std::string& sql)
	{
		std::unique_ptr<storage::Statement> stmt;
		if (!db.Prepare(sql, stmt)) return std::nullopt;
		if (stmt->Execute() != storage::StepResult::ROW) return std::nullopt;
		if (stmt->IsNull(0)) return std::nullopt;
		return stmt->GetText(0);
	}

	std::optional<int64_t> QueryScalarInt(storage::IDatabase& db, const std::string& sql)
	{
		std::unique_ptr<storage::Statement> stmt;
		if (!db.Prepare(sql, stmt)) return std::nullopt;
		if (stmt->Execute() != storage::StepResult::ROW) return std::nullopt;
		if (stmt->IsNull(0)) return std::nullopt;
		return static_cast<int64_t>(stmt->GetInt64(0));
	}

	uint32_t FindValidIfindex()
	{
		struct if_nameindex* ifaces = ::if_nameindex();
		if (!ifaces) return 0;
		uint32_t found = 0;
		for (auto* it = ifaces; it->if_index != 0 || it->if_name != nullptr; ++it)
		{
			if (it->if_index != 0)
			{
				found = it->if_index;
				break;
			}
		}
		::if_freenameindex(ifaces);
		return found;
	}

	// ── Minimal wire helpers for UDS tests ──
	struct WireFrame
	{
		uint32_t payloadLength = 0;
		uint8_t frameType = 0;
		std::vector<uint8_t> body;
	};

	bool ReadExact(int fd, uint8_t* dst, size_t len)
	{
		size_t off = 0;
		while (off < len)
		{
			ssize_t n = ::recv(fd, dst + off, len - off, 0);
			if (n > 0) off += static_cast<size_t>(n);
			else if (n == 0) return false;
			else if (errno != EINTR) return false;
		}
		return true;
	}

	bool SendAll(int fd, const std::vector<uint8_t>& bytes)
	{
		size_t off = 0;
		while (off < bytes.size())
		{
			ssize_t n = ::send(fd, bytes.data() + off, bytes.size() - off, MSG_NOSIGNAL);
			if (n > 0) off += static_cast<size_t>(n);
			else if (n == -1 && errno == EINTR) continue;
			else return false;
		}
		return true;
	}

	std::optional<WireFrame> ReadWireFrame(int fd)
	{
		uint8_t hdr[5]{};
		if (!ReadExact(fd, hdr, 5)) return std::nullopt;
		uint32_t len =
			static_cast<uint32_t>(hdr[0]) |
			(static_cast<uint32_t>(hdr[1]) << 8) |
			(static_cast<uint32_t>(hdr[2]) << 16) |
			(static_cast<uint32_t>(hdr[3]) << 24);
		if (len < 1 || len > ipc::MAX_PAYLOAD_SIZE) return std::nullopt;
		WireFrame f;
		f.payloadLength = len;
		f.frameType = hdr[4];
		f.body.resize(len - 1);
		if (!f.body.empty() && !ReadExact(fd, f.body.data(), f.body.size())) return std::nullopt;
		return f;
	}

	int ConnectUds(const std::string& path, int timeoutMs = 2000)
	{
		auto deadline = Steady_Clock::now() + Milliseconds(timeoutMs);
		while (Steady_Clock::now() < deadline)
		{
			int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
			if (fd < 0) return -1;
			struct timeval tv{};
			tv.tv_sec = 2;
			setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

			struct sockaddr_un addr{};
			addr.sun_family = AF_UNIX;
			std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
			if (::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0)
			{
				return fd;
			}
			::close(fd);
			std::this_thread::sleep_for(Milliseconds(10));
		}
		return -1;
	}

	std::vector<uint8_t> BuildClientHello(uint16_t proto, uint64_t fromSeq)
	{
		ipc::ByteWriter w;
		w.WriteU16(proto);
		w.WriteU64(fromSeq);
		w.PrependFrameHeader(ipc::FrameType::CLIENT_HELLO);
		return w.TakeData();
	}

	class Phase2HardeningTest : public ::testing::Test
	{
	protected:
		void SetUp() override
		{
			m_tempDir = "/tmp/netscope_phase2_hardening_" +
				std::to_string(static_cast<unsigned long>(::getpid())) + "_" +
				std::to_string(s_counter.fetch_add(1));
			fs::remove_all(m_tempDir);
			fs::create_directories(m_tempDir);
			Config::Initialize(Config{});
		}

		void TearDown() override
		{
			Config::Initialize(Config{});
			std::error_code ec;
			fs::remove_all(m_tempDir, ec);
		}

		std::string TempPath(const std::string& name) const
		{
			return (fs::path(m_tempDir) / name).string();
		}

		std::string m_tempDir;
		static inline std::atomic<int> s_counter{ 0 };
	};
}

// ── Test 1 ──
TEST_F(Phase2HardeningTest, QueueDrainAndTimeoutPushSemantics)
{
	BoundedEventQueue<int> q(2);
	EXPECT_EQ(q.TryPush(10), QueuePushResult::OK);
	EXPECT_EQ(q.TryPush(20), QueuePushResult::OK);
	EXPECT_EQ(q.TryPush(30), QueuePushResult::FULL);
	EXPECT_EQ(q.PushFor(30, Milliseconds(15)), QueuePushResult::TIMEOUT);

	auto first = q.TryPop();
	ASSERT_TRUE(first.has_value());
	EXPECT_EQ(*first, 10);
	EXPECT_EQ(q.PushFor(30, Milliseconds(100)), QueuePushResult::OK);

	// Queue now holds [20, 30] and is full; Shutdown() must wake blocked PushFor() immediately
	QueuePushResult blockedResult = QueuePushResult::OK;
	std::thread producer([&]()
		{
			blockedResult = q.PushFor(40, Milliseconds(3000));
		});
	std::this_thread::sleep_for(Milliseconds(20));

	auto t0 = Steady_Clock::now();
	q.Shutdown();
	producer.join();
	EXPECT_LT(Steady_Clock::now() - t0, Milliseconds(1000));
	EXPECT_EQ(blockedResult, QueuePushResult::SHUTDOWN);
	EXPECT_EQ(q.TryPush(50), QueuePushResult::SHUTDOWN);

	// Existing queued items still drain cleanly on Shutdown()
	std::vector<int> drained;
	std::mutex vecMtx;
	auto consume = [&]()
	{
		while (auto v = q.PopFor(Milliseconds(50)))
		{
			std::lock_guard lock(vecMtx);
			drained.push_back(*v);
		}
	};
	std::thread c1(consume);
	std::thread c2(consume);
	c1.join();
	c2.join();

	std::sort(drained.begin(), drained.end());
	EXPECT_EQ(drained, (std::vector<int>{ 20, 30 }));
	EXPECT_FALSE(q.Pop().has_value());
	EXPECT_FALSE(q.TryPop().has_value());
	EXPECT_FALSE(q.PopFor(Milliseconds(10)).has_value());
}

// ── Test 2 ──
TEST_F(Phase2HardeningTest, DispatcherUnrecoverablePipelineFailure)
{
	BoundedEventQueue<NetworkEvent> q(16);
	processing::NetworkCoordinator coord;
	processing::ProcessingPipeline pipeline(coord);
	ThrowingStage throwingStage;
	pipeline.AddStage(throwingStage);

	std::atomic<bool> unhealthyNotified{ false };
	processing::PacketDispatcher dispatcher(q, pipeline, [&]()
		{
			unhealthyNotified.store(true);
		});

	ASSERT_EQ(q.TryPush(MakePacketEvent(1001, "1.1.1.1", 50000, 443, 64)), QueuePushResult::OK);
	EXPECT_FALSE(dispatcher.Run());
	EXPECT_TRUE(unhealthyNotified.load());

	// Clean shutdown exits gracefully without triggering unhealthy callback
	BoundedEventQueue<NetworkEvent> cleanQ(8);
	cleanQ.Shutdown();
	std::atomic<bool> cleanUnhealthy{ false };
	processing::PacketDispatcher cleanDispatcher(cleanQ, pipeline, [&]()
		{
			cleanUnhealthy.store(true);
		});
	EXPECT_FALSE(cleanDispatcher.Run());
	EXPECT_FALSE(cleanUnhealthy.load());
}

// ── Test 3 ──
TEST_F(Phase2HardeningTest, RawQueueOverloadCaptureLoss)
{
	BoundedEventQueue<NetworkEvent> rawQueue(4);
	CaptureRuntime runtime(rawQueue);
	EXPECT_EQ(runtime.UserspaceDrops(), 0u);
	EXPECT_EQ(runtime.KernelRingbufDrops(), 0u);
	EXPECT_FALSE(runtime.IsCaptureDegraded());
	EXPECT_NO_THROW(runtime.TrackPid(999999));
	EXPECT_NO_THROW(runtime.UntrackPid(999999));

	uint64_t dropped = 0;
	uint64_t accepted = 0;
	for (uint16_t i = 0; i < 10; ++i)
	{
		auto ev = MakePacketEvent(::getpid(), "8.8.8.8", static_cast<uint16_t>(40000 + i), 53, 128);
		auto res = rawQueue.TryPush(ev);
		if (res == QueuePushResult::OK)
		{
			++accepted;
		}
		else
		{
			EXPECT_EQ(res, QueuePushResult::FULL);
			++dropped;
		}
	}

	EXPECT_EQ(accepted, 4u);
	EXPECT_EQ(dropped, 6u);

	processing::NetworkCoordinator coord;
	processing::ProcessingPipeline pipeline(coord);
	DummyBpfTracker tracker;
	process::ProcessManager procMgr(tracker);
	flow::FlowManager flowMgr;
	pipeline.AddStage(procMgr);
	pipeline.AddStage(flowMgr);

	processing::PacketDispatcher dispatcher(rawQueue, pipeline);
	rawQueue.Shutdown();
	size_t dispatched = 0;
	while (dispatcher.Run())
	{
		++dispatched;
	}
	EXPECT_EQ(dispatched, 4u);
	// 1 ProcessDiscoveredEvent for ::getpid() + 4 FlowCreatedEvents
	EXPECT_EQ(coord.CurrentSeq(), 5u);
}

// ── Test 4 ──
TEST_F(Phase2HardeningTest, PersistenceRetrySameOptimizedBatch)
{
	Config cfg;
	cfg.persistenceBatchDelay = Milliseconds(10);
	cfg.persistenceBatchSize = 10;
	cfg.persistenceDegradedTimeout = Seconds(5);
	Config::Initialize(cfg);

	FaultInjectingDatabase db;
	ASSERT_TRUE(db.Open(TempPath("retry_batch.db")));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	db.failBeginCount.store(3);

	// Push 3 events for flow 100 -> Optimize() coalesces into FlowCreated(500B), highestSeq=3
	persistence.OnOrderedEvent(processing::SequencedEvent{ 1, MakeFlowCreated(100, 1001, 50001, 100) });
	persistence.OnOrderedEvent(processing::SequencedEvent{ 2, MakeFlowUpdated(100, 1001, 50001, 250) });
	persistence.OnOrderedEvent(processing::SequencedEvent{ 3, MakeFlowUpdated(100, 1001, 50001, 500) });

	EXPECT_TRUE(persistence.Run()); // Attempt 1 (fails BeginTransaction #1)
	EXPECT_EQ(persistence.Health(), storage::PersistenceHealth::RETRYING_DB_ERROR);

	// Push seq=4 while batch [1..3] is retained in RETRY_SAME_BATCH
	persistence.OnOrderedEvent(processing::SequencedEvent{ 4, MakeFlowCreated(200, 1002, 50002, 700) });

	EXPECT_TRUE(persistence.Run()); // Attempt 2 (fails BeginTransaction #2, must NOT consume seq=4)
	EXPECT_TRUE(persistence.Run()); // Attempt 3 (fails BeginTransaction #3, must NOT consume seq=4)
	EXPECT_FALSE(QueryScalarText(db, "SELECT value FROM app_state WHERE key='committed_watermark';").has_value());

	EXPECT_TRUE(persistence.Run()); // Attempt 4 succeeds committing coalesced batch [1..3]
	EXPECT_EQ(persistence.Health(), storage::PersistenceHealth::HEALTHY);
	EXPECT_EQ(QueryScalarText(db, "SELECT value FROM app_state WHERE key='committed_watermark';"), "3");
	EXPECT_EQ(QueryScalarInt(db, "SELECT upload_bytes FROM flows WHERE local_port=50001;"), 500);
	EXPECT_FALSE(QueryScalarInt(db, "SELECT upload_bytes FROM flows WHERE local_port=50002;").has_value());

	// Next tick processes seq=4
	EXPECT_TRUE(persistence.Run());
	EXPECT_EQ(QueryScalarText(db, "SELECT value FROM app_state WHERE key='committed_watermark';"), "4");
	EXPECT_EQ(QueryScalarInt(db, "SELECT upload_bytes FROM flows WHERE local_port=50002;"), 700);

	persistence.Stop();
	EXPECT_FALSE(persistence.Run());
	rdns.Stop();
	db.Close();
}

// ── Test 5 ──
TEST_F(Phase2HardeningTest, PersistenceQueueOverflowUnhealthy)
{
	Config cfg;
	cfg.persistenceQueueCapacity = 3;
	cfg.persistenceBatchDelay = Milliseconds(10);
	cfg.persistenceBatchSize = 10;
	Config::Initialize(cfg);

	const std::string overflowDbPath = TempPath("overflow_unhealthy.db");
	FaultInjectingDatabase db;
	ASSERT_TRUE(db.Open(overflowDbPath));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));

	storage::SQLiteDatabase readerDb;
	ASSERT_TRUE(readerDb.Open(overflowDbPath));

	int unhealthyFd = ::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	ASSERT_GE(unhealthyFd, 0);

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	processing::NetworkCoordinator coord;

	std::atomic<int> notifyCount{ 0 };
	storage::PersistenceService persistence(db, dnsCache, rdns, [&]()
		{
			notifyCount.fetch_add(1);
			uint64_t one = 1;
			ssize_t r = ::write(unhealthyFd, &one, sizeof(one));
			(void)r;
		});

	ipc::IpcStreamServer ipcServer(dnsCache, TempPath("overflow.sock"), 999, static_cast<uint32_t>(::getpid()), 64);
	std::thread ipcThread([&]() { ipcServer.Run(); });
	struct IpcCleanup
	{
		ipc::IpcStreamServer& server;
		std::thread& thread;
		int& clientFd;
		~IpcCleanup()
		{
			if (clientFd >= 0) { ::close(clientFd); clientFd = -1; }
			server.Stop();
			if (thread.joinable()) thread.join();
		}
	};

	int clientFd = ConnectUds(TempPath("overflow.sock"));
	IpcCleanup ipcCleanup{ ipcServer, ipcThread, clientFd };
	ASSERT_GE(clientFd, 0);
	ASSERT_TRUE(ReadWireFrame(clientFd).has_value()); // DAEMON_HELLO
	ASSERT_TRUE(SendAll(clientFd, BuildClientHello(ipc::PROTOCOL_VERSION, 0)));
	ASSERT_EQ(ReadWireFrame(clientFd)->frameType, ipc::FrameType::ACK);

	// Queue capacity is 3; do NOT start PersistenceService yet
	for (uint64_t s = 1; s <= 5; ++s)
	{
		auto ev = processing::SequencedEvent{ s, MakeFlowCreated(s, 2000 + static_cast<uint32_t>(s), static_cast<uint16_t>(41000 + s), 100 * s) };
		persistence.OnOrderedEvent(ev);
		ipcServer.OnOrderedEvent(ev);
	}

	EXPECT_EQ(persistence.Health(), storage::PersistenceHealth::UNHEALTHY);
	EXPECT_EQ(persistence.WatermarkCeilingSeq(), 3u);
	EXPECT_EQ(notifyCount.load(), 1);

	struct pollfd pfd{ unhealthyFd, POLLIN, 0 };
	EXPECT_EQ(::poll(&pfd, 1, 100), 1);

	// Drain prefix [1..3] safely; seq=4..5 must never advance watermark
	std::thread persistThread([&]() { persistence.RunLoop(); });
	auto deadline = Steady_Clock::now() + Seconds(3);
	while (Steady_Clock::now() < deadline)
	{
		std::this_thread::sleep_for(Milliseconds(20));
		if (QueryScalarText(readerDb, "SELECT value FROM app_state WHERE key='committed_watermark';") == "3")
		{
			break;
		}
	}
	persistence.Stop();
	ASSERT_TRUE(persistence.WaitForCompletion(Seconds(2)));
	persistThread.join();
	readerDb.Close();

	EXPECT_EQ(QueryScalarText(db, "SELECT value FROM app_state WHERE key='committed_watermark';"), "3");

	// IPC stream stayed completely healthy through seq=5
	size_t ipcFlows = 0;
	while (ipcFlows < 5)
	{
		auto f = ReadWireFrame(clientFd);
		ASSERT_TRUE(f.has_value());
		if (f->frameType == ipc::FrameType::FLOW_DELTA)
		{
			++ipcFlows;
		}
	}
	EXPECT_EQ(ipcFlows, 5u);

	rdns.Stop();
	::close(unhealthyFd);
	db.Close();
}

// ── Test 6 ──
TEST_F(Phase2HardeningTest, PersistenceBandwidthFailureRollsBack)
{
	Config cfg;
	cfg.persistenceBatchDelay = Milliseconds(10);
	cfg.persistenceBatchSize = 10;
	Config::Initialize(cfg);

	FaultInjectingDatabase db;
	ASSERT_TRUE(db.Open(TempPath("bw_rollback.db")));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	uint32_t validIf = FindValidIfindex();
	ASSERT_GT(validIf, 0u);

	// Baseline commit seq=1
	persistence.OnOrderedEvent(processing::SequencedEvent{ 1, MakeFlowCreated(1, 3001, 51001, 100, validIf) });
	EXPECT_TRUE(persistence.Run());
	EXPECT_EQ(QueryScalarText(db, "SELECT value FROM app_state WHERE key='committed_watermark';"), "1");

	// Fail AccumulateHourly() -> full transaction must rollback
	db.SetPrepareFailure("bandwidth_hourly", 1);
	persistence.OnOrderedEvent(processing::SequencedEvent{ 2, MakeFlowCreated(2, 3002, 51002, 999, validIf) });
	EXPECT_TRUE(persistence.Run()); // Enters RETRY_SAME_BATCH
	EXPECT_GE(db.rollbackCalls.load(), 1);
	EXPECT_EQ(QueryScalarText(db, "SELECT value FROM app_state WHERE key='committed_watermark';"), "1");
	EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM flows WHERE local_port=51002;"), 0);

	// Also test AccumulateInterfaceBandwidth() failure on retry
	db.SetPrepareFailure("bandwidth_interface_hourly", 1);
	int prevRollbacks = db.rollbackCalls.load();
	EXPECT_TRUE(persistence.Run());
	EXPECT_GT(db.rollbackCalls.load(), prevRollbacks);
	EXPECT_EQ(QueryScalarText(db, "SELECT value FROM app_state WHERE key='committed_watermark';"), "1");
	EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM flows WHERE local_port=51002;"), 0);

	// Next retry succeeds without error
	EXPECT_TRUE(persistence.Run());
	EXPECT_EQ(QueryScalarText(db, "SELECT value FROM app_state WHERE key='committed_watermark';"), "2");
	EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM flows WHERE local_port=51002;"), 1);

	persistence.Stop();
	EXPECT_FALSE(persistence.Run());
	rdns.Stop();
	db.Close();
}

// ── Test 7 ──
TEST_F(Phase2HardeningTest, PersistenceRollbackPreservesInMemoryState)
{
	Config cfg;
	cfg.persistenceBatchDelay = Milliseconds(10);
	cfg.persistenceBatchSize = 10;
	Config::Initialize(cfg);

	FaultInjectingDatabase db;
	ASSERT_TRUE(db.Open(TempPath("overlay_rollback.db")));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	persistence.OnOrderedEvent(processing::SequencedEvent{ 1, MakeFlowCreated(10, 4001, 52001, 100) });
	EXPECT_TRUE(persistence.Run());
	EXPECT_EQ(QueryScalarInt(db, "SELECT SUM(upload_bytes) FROM bandwidth_hourly;"), 100);

	// Batch [2, 3]: updates flow 10 (+200 delta) and adds flow 20 (+500)
	persistence.OnOrderedEvent(processing::SequencedEvent{ 2, MakeFlowUpdated(10, 4001, 52001, 300) });
	persistence.OnOrderedEvent(processing::SequencedEvent{ 3, MakeFlowCreated(20, 4002, 52002, 500) });

	// Commit fails ONCE after all SQL statements ran -> overlay MUST NOT be applied!
	db.failCommitCount.store(1);
	EXPECT_TRUE(persistence.Run());
	EXPECT_GE(db.rollbackCalls.load(), 1);
	EXPECT_EQ(QueryScalarInt(db, "SELECT SUM(upload_bytes) FROM bandwidth_hourly;"), 100);
	EXPECT_EQ(QueryScalarText(db, "SELECT value FROM app_state WHERE key='committed_watermark';"), "1");

	// Retry succeeds using uncorrupted pre-rollback m_lastPersistedStats (100 -> 300 delta = +200)
	EXPECT_TRUE(persistence.Run());
	EXPECT_EQ(QueryScalarText(db, "SELECT value FROM app_state WHERE key='committed_watermark';"), "3");
	EXPECT_EQ(QueryScalarInt(db, "SELECT SUM(upload_bytes) FROM bandwidth_hourly;"), 800); // 100 + 200 + 500

	persistence.Stop();
	EXPECT_FALSE(persistence.Run());
	rdns.Stop();
	db.Close();
}

// ── Test 8 ──
TEST_F(Phase2HardeningTest, ConcurrentRetentionAndPersistence)
{
	Config cfg;
	cfg.persistenceBatchDelay = Milliseconds(10);
	cfg.persistenceBatchSize = 10;
	cfg.retentionHours = 1;
	Config::Initialize(cfg);

	FaultInjectingDatabase db;
	ASSERT_TRUE(db.Open(TempPath("concurrent_retention.db")));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	db.ArmCommitBlock();
	persistence.OnOrderedEvent(processing::SequencedEvent{ 1, MakeFlowCreated(1, 5001, 53001, 400) });

	std::thread persistThread([&]() { EXPECT_TRUE(persistence.Run()); });
	struct PersistGuard
	{
		FaultInjectingDatabase& db;
		std::thread& t;
		~PersistGuard()
		{
			db.ReleaseCommit();
			if (t.joinable()) t.join();
		}
	} persistGuard{ db, persistThread };

	ASSERT_TRUE(db.WaitUntilEnteredCommit(Seconds(5)));

	// Start concurrent RunRetention(): m_dbMutex must serialize it AFTER PersistBatch() completes
	std::atomic<bool> retentionDone{ false };
	std::thread retentionThread([&]()
		{
			persistence.RunRetention();
			retentionDone.store(true);
		});

	std::this_thread::sleep_for(Milliseconds(30));
	EXPECT_FALSE(retentionDone.load()); // Blocked cleanly on m_dbMutex

	db.ReleaseCommit();
	persistThread.join();
	retentionThread.join();

	EXPECT_TRUE(retentionDone.load());
	EXPECT_EQ(QueryScalarText(db, "SELECT value FROM app_state WHERE key='committed_watermark';"), "1");

	// Also verify failed RunRetention() step rolls back cleanly
	ASSERT_TRUE(db.Execute("INSERT INTO processes (pid, start_time, end_time, name, exe_path) VALUES (5999, 1000, 2000, 'dead', '/bin/dead');"));
	db.SetExecuteFailure("DELETE FROM processes", 1);
	int prevRollbacks = db.rollbackCalls.load();
	persistence.RunRetention();
	EXPECT_GT(db.rollbackCalls.load(), prevRollbacks);

	persistence.Stop();
	EXPECT_FALSE(persistence.Run());
	rdns.Stop();
	db.Close();
}

// ── Test 9 ──
TEST_F(Phase2HardeningTest, SqlOutageRecoveryWatermarkConsistency)
{
	Config cfg;
	cfg.persistenceBatchDelay = Milliseconds(10);
	cfg.persistenceBatchSize = 5;
	cfg.persistenceDegradedTimeout = Seconds(10);
	Config::Initialize(cfg);

	const std::string outageDbPath = TempPath("sql_outage.db");
	FaultInjectingDatabase db;
	ASSERT_TRUE(db.Open(outageDbPath));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));

	storage::SQLiteDatabase readerDb;
	ASSERT_TRUE(readerDb.Open(outageDbPath));

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	db.failBeginCount.store(3);
	for (uint64_t s = 1; s <= 5; ++s)
	{
		persistence.OnOrderedEvent(processing::SequencedEvent{ s, MakeFlowCreated(s, 6000 + static_cast<uint32_t>(s), static_cast<uint16_t>(54000 + s), 100 * s) });
	}

	std::thread worker([&]() { persistence.RunLoop(); });

	auto deadline = Steady_Clock::now() + Seconds(3);
	while (persistence.Health() != storage::PersistenceHealth::RETRYING_DB_ERROR && Steady_Clock::now() < deadline)
	{
		std::this_thread::sleep_for(Milliseconds(10));
	}

	for (uint64_t s = 6; s <= 10; ++s)
	{
		persistence.OnOrderedEvent(processing::SequencedEvent{ s, MakeFlowCreated(s, 6000 + static_cast<uint32_t>(s), static_cast<uint16_t>(54000 + s), 100 * s) });
	}

	deadline = Steady_Clock::now() + Seconds(5);
	while (Steady_Clock::now() < deadline)
	{
		if (QueryScalarText(readerDb, "SELECT value FROM app_state WHERE key='committed_watermark';") == "10")
		{
			break;
		}
		std::this_thread::sleep_for(Milliseconds(20));
	}

	persistence.Stop();
	ASSERT_TRUE(persistence.WaitForCompletion(Seconds(2)));
	worker.join();
	readerDb.Close();

	EXPECT_EQ(persistence.Health(), storage::PersistenceHealth::HEALTHY);
	EXPECT_EQ(QueryScalarText(db, "SELECT value FROM app_state WHERE key='committed_watermark';"), "10");
	EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM flows;"), 10);

	rdns.Stop();
	db.Close();
}

// ── Test 10 ──
TEST_F(Phase2HardeningTest, IpcQueueOverflowWakesEventLoopImmediately)
{
	Config cfg;
	cfg.heartbeatInterval = Seconds(60);
	Config::Initialize(cfg);

	hostname::DnsCache dnsCache;
	std::string sockPath = TempPath("ipc_wakeup.sock");
	ipc::IpcStreamServer server(dnsCache, sockPath, 777, static_cast<uint32_t>(::getpid()), /*queueCapacity=*/4);
	std::thread serverThread([&]() { server.Run(); });

	int fd = ConnectUds(sockPath);
	ASSERT_GE(fd, 0);
	ASSERT_TRUE(ReadWireFrame(fd).has_value()); // DAEMON_HELLO
	ASSERT_TRUE(SendAll(fd, BuildClientHello(ipc::PROTOCOL_VERSION, 0)));
	ASSERT_EQ(ReadWireFrame(fd)->frameType, ipc::FrameType::ACK);

	// Allow server thread to enter epoll_wait(100ms)
	std::this_thread::sleep_for(Milliseconds(20));

	auto t0 = Steady_Clock::now();
	for (uint64_t s = 1; s <= 32; ++s)
	{
		server.OnOrderedEvent(processing::SequencedEvent{ s, MakeFlowUpdated(1, 101, 50001, s * 64) });
	}

	bool sawResync = false;
	while (auto f = ReadWireFrame(fd))
	{
		if (f->frameType == ipc::FrameType::RESYNC_REQUIRED)
		{
			auto elapsed = Steady_Clock::now() - t0;
			EXPECT_LT(elapsed, Milliseconds(80));
			ipc::ByteReader r(f->body.data(), f->body.size());
			EXPECT_EQ(r.ReadU8(), ipc::ResyncReason::QUEUE_OVERFLOW);
			sawResync = true;
			break;
		}
	}
	EXPECT_TRUE(sawResync);
	EXPECT_FALSE(ReadWireFrame(fd).has_value()); // Clean disconnect after RESYNC_REQUIRED
	::close(fd);

	// Reconnect works cleanly after overflow resync
	int fd2 = ConnectUds(sockPath);
	ASSERT_GE(fd2, 0);
	ASSERT_TRUE(ReadWireFrame(fd2).has_value());
	::close(fd2);

	server.Stop();
	serverThread.join();
}

// ── Test 11 ──
TEST_F(Phase2HardeningTest, SchemaFreshLegacyAndOrderedMigrations)
{
	storage::SchemaManager schema;

	// 1. Fresh v0 -> v4 + idempotency
	{
		storage::SQLiteDatabase db;
		ASSERT_TRUE(db.Open(TempPath("fresh_v4.db")));
		ASSERT_TRUE(schema.Initialize(db));
		auto ver = schema.GetCurrentVersion(db);
		ASSERT_TRUE(ver.HasValue());
		EXPECT_EQ(ver.Value(), 5u);

		// Repeated Initialize() is idempotent
		ASSERT_TRUE(schema.Initialize(db));
		ver = schema.GetCurrentVersion(db);
		ASSERT_TRUE(ver.HasValue());
		EXPECT_EQ(ver.Value(), 5u);

		EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name LIKE 'idx_flows_%';"), 4);
		EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='idx_processes_parent_identity';"), 1);
		EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='idx_processes_uid';"), 1);

		// Verify DAEMON_RESTARTED CHECK constraint
		ASSERT_TRUE(db.Execute("INSERT INTO processes (pid, start_time, name) VALUES (10, 1000, 'p');"));
		ASSERT_TRUE(db.Execute(
			"INSERT INTO flows (process_id, protocol, local_address, local_port, remote_address, remote_port, first_seen, last_seen, state, close_reason) "
			"VALUES (1, 6, '10.0.0.1', 1234, '1.1.1.1', 443, 100, 200, 'CLOSED', 'DAEMON_RESTARTED');"));
		db.Close();
	}

	// 2. Existing v1 DB -> v2 -> v3 preserves rows & updates schema
	{
		storage::SQLiteDatabase db;
		ASSERT_TRUE(db.Open(TempPath("legacy_v1.db")));
		ASSERT_TRUE(db.Execute("CREATE TABLE schema_version (version INTEGER PRIMARY KEY, description TEXT NOT NULL, applied_at INTEGER NOT NULL);"));
		ASSERT_TRUE(db.Execute("INSERT INTO schema_version VALUES (1, 'v1', 1000);"));
		ASSERT_TRUE(db.Execute("CREATE TABLE app_state (key TEXT PRIMARY KEY, value TEXT NOT NULL);"));
		ASSERT_TRUE(db.Execute("CREATE TABLE processes (process_id INTEGER PRIMARY KEY AUTOINCREMENT, pid INTEGER NOT NULL, start_time INTEGER NOT NULL, end_time INTEGER, name TEXT NOT NULL, exe_path TEXT NOT NULL DEFAULT '', UNIQUE(pid, start_time));"));
		ASSERT_TRUE(db.Execute(
			"CREATE TABLE flows ("
			"flow_id INTEGER PRIMARY KEY AUTOINCREMENT, process_id INTEGER NOT NULL, "
			"protocol INTEGER NOT NULL CHECK(protocol IN (6, 17)), "
			"local_address TEXT NOT NULL, local_port INTEGER NOT NULL, remote_address TEXT NOT NULL, remote_port INTEGER NOT NULL, "
			"upload_bytes INTEGER NOT NULL DEFAULT 0, download_bytes INTEGER NOT NULL DEFAULT 0, "
			"upload_packets INTEGER NOT NULL DEFAULT 0, download_packets INTEGER NOT NULL DEFAULT 0, "
			"first_seen INTEGER NOT NULL, last_seen INTEGER NOT NULL, "
			"state TEXT NOT NULL DEFAULT 'ACTIVE' CHECK(state IN ('ACTIVE', 'IDLE', 'CLOSED')), "
			"close_reason TEXT NOT NULL DEFAULT 'NOT_CLOSED' CHECK(close_reason IN ('NOT_CLOSED', 'TCP_FIN', 'TCP_RESET', 'CONNECTION_REFUSED', 'TCP_TIMEOUT', 'PROCESS_EXITED', 'IDLE_TIMEOUT', 'KERNEL_ERROR', 'CAPTURE_STOPPED', 'UNKNOWN')), "
			"FOREIGN KEY(process_id) REFERENCES processes(process_id));"));
		ASSERT_TRUE(db.Execute("CREATE TABLE bandwidth_hourly (id INTEGER PRIMARY KEY AUTOINCREMENT, process_id INTEGER NOT NULL, hour_timestamp INTEGER NOT NULL, upload_bytes INTEGER NOT NULL DEFAULT 0, download_bytes INTEGER NOT NULL DEFAULT 0, flow_count INTEGER NOT NULL DEFAULT 0);"));
		ASSERT_TRUE(db.Execute("CREATE TABLE bandwidth_daily (id INTEGER PRIMARY KEY AUTOINCREMENT, process_id INTEGER NOT NULL, day_timestamp INTEGER NOT NULL, upload_bytes INTEGER NOT NULL DEFAULT 0, download_bytes INTEGER NOT NULL DEFAULT 0, flow_count INTEGER NOT NULL DEFAULT 0);"));
		ASSERT_TRUE(db.Execute("INSERT INTO processes (pid, start_time, name) VALUES (42, 5555, 'legacy');"));
		ASSERT_TRUE(db.Execute("INSERT INTO flows (process_id, protocol, local_address, local_port, remote_address, remote_port, upload_bytes, first_seen, last_seen) VALUES (1, 6, '10.0.0.2', 2222, '8.8.8.8', 443, 4242, 100, 200);"));

		ASSERT_TRUE(schema.Initialize(db));
		auto ver = schema.GetCurrentVersion(db);
		ASSERT_TRUE(ver.HasValue());
		EXPECT_EQ(ver.Value(), 5u);
		EXPECT_EQ(QueryScalarInt(db, "SELECT upload_bytes FROM flows WHERE flow_id=1;"), 4242);
		EXPECT_TRUE(db.Execute("UPDATE flows SET state='CLOSED', close_reason='DAEMON_RESTARTED' WHERE flow_id=1;").Success());
		EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name LIKE 'idx_flows_%';"), 4);
		db.Close();
	}

	// 3. Legacy v2 DB -> v4 preserves interface_name & remote_hostname
	{
		storage::SQLiteDatabase db;
		ASSERT_TRUE(db.Open(TempPath("legacy_v2.db")));
		ASSERT_TRUE(db.Execute("CREATE TABLE schema_version (version INTEGER PRIMARY KEY, description TEXT NOT NULL, applied_at INTEGER NOT NULL);"));
		ASSERT_TRUE(db.Execute("INSERT INTO schema_version VALUES (1, 'v1', 1000);"));
		ASSERT_TRUE(db.Execute("INSERT INTO schema_version VALUES (2, 'v2', 2000);"));
		ASSERT_TRUE(db.Execute("CREATE TABLE processes (process_id INTEGER PRIMARY KEY AUTOINCREMENT, pid INTEGER NOT NULL, start_time INTEGER NOT NULL, end_time INTEGER, name TEXT NOT NULL, exe_path TEXT NOT NULL DEFAULT '', UNIQUE(pid, start_time));"));
		ASSERT_TRUE(db.Execute(
			"CREATE TABLE flows ("
			"flow_id INTEGER PRIMARY KEY AUTOINCREMENT, process_id INTEGER NOT NULL, protocol INTEGER NOT NULL CHECK(protocol IN (6, 17)), "
			"interface_name TEXT DEFAULT NULL, local_address TEXT NOT NULL, local_port INTEGER NOT NULL, remote_address TEXT NOT NULL, remote_port INTEGER NOT NULL, "
			"remote_hostname TEXT, upload_bytes INTEGER NOT NULL DEFAULT 0, download_bytes INTEGER NOT NULL DEFAULT 0, "
			"upload_packets INTEGER NOT NULL DEFAULT 0, download_packets INTEGER NOT NULL DEFAULT 0, "
			"first_seen INTEGER NOT NULL, last_seen INTEGER NOT NULL, state TEXT NOT NULL DEFAULT 'ACTIVE', "
			"close_reason TEXT NOT NULL DEFAULT 'NOT_CLOSED', "
			"FOREIGN KEY(process_id) REFERENCES processes(process_id), "
			"UNIQUE(process_id, protocol, local_address, local_port, remote_address, remote_port));"));
		ASSERT_TRUE(db.Execute("CREATE TABLE bandwidth_interface_hourly (id INTEGER PRIMARY KEY AUTOINCREMENT, interface_name TEXT NOT NULL, hour_timestamp INTEGER NOT NULL, tx_bytes INTEGER NOT NULL DEFAULT 0, rx_bytes INTEGER NOT NULL DEFAULT 0, tx_packets INTEGER NOT NULL DEFAULT 0, rx_packets INTEGER NOT NULL DEFAULT 0, UNIQUE(interface_name, hour_timestamp));"));
		ASSERT_TRUE(db.Execute("CREATE TABLE bandwidth_interface_daily (id INTEGER PRIMARY KEY AUTOINCREMENT, interface_name TEXT NOT NULL, day_timestamp INTEGER NOT NULL, tx_bytes INTEGER NOT NULL DEFAULT 0, rx_bytes INTEGER NOT NULL DEFAULT 0, tx_packets INTEGER NOT NULL DEFAULT 0, rx_packets INTEGER NOT NULL DEFAULT 0, UNIQUE(interface_name, day_timestamp));"));
		ASSERT_TRUE(db.Execute("INSERT INTO processes (pid, start_time, name) VALUES (99, 7777, 'v2proc');"));
		ASSERT_TRUE(db.Execute("INSERT INTO flows (process_id, protocol, interface_name, local_address, local_port, remote_address, remote_port, remote_hostname, first_seen, last_seen) VALUES (1, 17, 'eth0', '10.0.0.5', 5555, '1.1.1.1', 53, 'one.one.one.one', 100, 200);"));

		ASSERT_TRUE(schema.Initialize(db));
		auto ver = schema.GetCurrentVersion(db);
		ASSERT_TRUE(ver.HasValue());
		EXPECT_EQ(ver.Value(), 5u);
		EXPECT_EQ(QueryScalarText(db, "SELECT interface_name FROM flows WHERE flow_id=1;"), "eth0");
		EXPECT_EQ(QueryScalarText(db, "SELECT remote_hostname FROM flows WHERE flow_id=1;"), "one.one.one.one");
		EXPECT_TRUE(db.Execute("UPDATE flows SET state='CLOSED', close_reason='DAEMON_RESTARTED' WHERE flow_id=1;").Success());
		db.Close();
	}

	// 4. Reject legacy unversioned DB missing schema_version
	{
		storage::SQLiteDatabase db;
		ASSERT_TRUE(db.Open(TempPath("unversioned.db")));
		ASSERT_TRUE(db.Execute("CREATE TABLE processes (process_id INTEGER PRIMARY KEY);"));
		EXPECT_FALSE(schema.Initialize(db).Success());
		db.Close();
	}

	// 5. Reject corrupted DB with empty schema_version and other tables
	{
		storage::SQLiteDatabase db;
		ASSERT_TRUE(db.Open(TempPath("empty_sv.db")));
		ASSERT_TRUE(db.Execute("CREATE TABLE schema_version (version INTEGER PRIMARY KEY, description TEXT NOT NULL, applied_at INTEGER NOT NULL);"));
		ASSERT_TRUE(db.Execute("CREATE TABLE processes (process_id INTEGER PRIMARY KEY);"));
		EXPECT_FALSE(schema.Initialize(db).Success());
		db.Close();
	}

	// 6. Reject future unsupported version
	{
		storage::SQLiteDatabase db;
		ASSERT_TRUE(db.Open(TempPath("future_v99.db")));
		ASSERT_TRUE(db.Execute("CREATE TABLE schema_version (version INTEGER PRIMARY KEY, description TEXT NOT NULL, applied_at INTEGER NOT NULL);"));
		ASSERT_TRUE(db.Execute("INSERT INTO schema_version VALUES (99, 'future', 1000);"));
		EXPECT_FALSE(schema.Initialize(db).Success());
		db.Close();
	}
}

// ── Test 12 ──
TEST_F(Phase2HardeningTest, SeparateDbAndIpcVersioning)
{
	storage::SQLiteDatabase db;
	ASSERT_TRUE(db.Open(TempPath("versions.db")));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));

	auto dbVer = schema.GetCurrentVersion(db);
	ASSERT_TRUE(dbVer.HasValue());
	EXPECT_EQ(dbVer.Value(), 5u);

	storage::AppStateRepository appState(db);
	EXPECT_FALSE(appState.Get("schema_version").has_value());

	hostname::DnsCache dnsCache;
	std::string sockPath = TempPath("versions.sock");
	ipc::IpcStreamServer server(dnsCache, sockPath, 12345, static_cast<uint32_t>(::getpid()), 64);
	std::thread serverThread([&]() { server.Run(); });

	int fd = ConnectUds(sockPath);
	ASSERT_GE(fd, 0);
	auto hello = ReadWireFrame(fd);
	ASSERT_TRUE(hello.has_value());
	ASSERT_EQ(hello->frameType, ipc::FrameType::DAEMON_HELLO);

	ipc::ByteReader r(hello->body.data(), hello->body.size());
	ASSERT_TRUE(r.ReadU64().has_value()); // instance_id
	EXPECT_EQ(r.ReadU16(), ipc::PROTOCOL_VERSION);
	EXPECT_EQ(r.ReadU16(), ipc::IPC_SCHEMA_VERSION); // IPC v4, distinct from DB schema v5

	::close(fd);
	server.Stop();
	serverThread.join();
	db.Close();
}

// ── Test 13 ──
TEST_F(Phase2HardeningTest, SurvivingProcessPreservedAfterRestart)
{
	ScopedChildProcess child;
	ASSERT_TRUE(child.Spawn());
	auto realInfo = process::ProcessManager::ReadProcessInfo(child.Pid());
	ASSERT_TRUE(realInfo.has_value());
	EXPECT_GT(realInfo->start_time, 0u);

	storage::SQLiteDatabase db;
	ASSERT_TRUE(db.Open(TempPath("surviving.db")));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));

	storage::ProcessRepository procRepo(db);
	ASSERT_TRUE(procRepo.Upsert(*realInfo));

	process::ProcessInfo deadProc{};
	deadProc.pid = 999999;
	deadProc.start_time = 1000000ULL;
	deadProc.name = "dead_proc";
	deadProc.exe_path = "/bin/dead";
	ASSERT_TRUE(procRepo.Upsert(deadProc));

	// Simulate startup reconciliation
	auto openProcs = procRepo.GetOpenProcesses();
	ASSERT_TRUE(openProcs.HasValue());
	ASSERT_EQ(openProcs.Value().size(), 2u);

	std::vector<process::ProcessInfo> surviving;
	const int64_t nowMs = ToUnixMilliseconds(System_Clock::now());
	for (const auto& rec : openProcs.Value())
	{
		auto liveStart = process::ProcessManager::ReadProcessStartTime(rec.info.pid);
		if (liveStart && *liveStart == rec.info.start_time)
		{
			surviving.push_back(rec.info);
		}
		else
		{
			ASSERT_TRUE(procRepo.CloseProcessById(rec.processId, nowMs));
		}
	}

	ASSERT_EQ(surviving.size(), 1u);
	EXPECT_EQ(surviving[0].pid, child.Pid());
	EXPECT_FALSE(QueryScalarInt(db, "SELECT end_time FROM processes WHERE pid=" + std::to_string(child.Pid()) + ";").has_value());
	EXPECT_TRUE(QueryScalarInt(db, "SELECT end_time FROM processes WHERE pid=999999;").has_value());

	DummyBpfTracker tracker;
	process::ProcessManager procMgr(tracker);
	procMgr.SeedRecoveredProcesses(surviving);
	EXPECT_EQ(tracker.TrackCount(child.Pid()), 1u);

	auto resolved = procMgr.Resolve(child.Pid());
	ASSERT_TRUE(resolved.has_value());
	EXPECT_EQ(resolved->change, process::ProcessChange::EXISTING);
	EXPECT_EQ(resolved->process.get().start_time, realInfo->start_time);

	db.Close();
}

// ── Test 14 ──
TEST_F(Phase2HardeningTest, SurvivingProcessExitsAfterRecovery)
{
	ScopedChildProcess child;
	ASSERT_TRUE(child.Spawn());
	const uint32_t childPid = child.Pid();
	auto realInfo = process::ProcessManager::ReadProcessInfo(childPid);
	ASSERT_TRUE(realInfo.has_value());

	storage::SQLiteDatabase db;
	ASSERT_TRUE(db.Open(TempPath("surviving_exits.db")));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));
	storage::ProcessRepository procRepo(db);
	ASSERT_TRUE(procRepo.Upsert(*realInfo));

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	processing::NetworkCoordinator coord;
	coord.SubscribeOrdered(persistence);

	DummyBpfTracker tracker;
	process::ProcessManager procMgr(tracker);
	flow::FlowManager flowMgr;
	processing::LifecycleScheduler scheduler(coord);
	scheduler.AddProcessor(procMgr);
	scheduler.AddProcessor(flowMgr);

	procMgr.SeedRecoveredProcesses({ *realInfo });
	ASSERT_EQ(tracker.TrackCount(childPid), 1u);

	// Now child exits after startup recovery
	child.TerminateAndWait();
	scheduler.Process();
	EXPECT_EQ(tracker.UntrackCount(childPid), 1u);
	EXPECT_EQ(coord.CurrentSeq(), 1u);

	std::thread pThread([&]() { persistence.RunLoop(); });
	persistence.Stop();
	ASSERT_TRUE(persistence.WaitForCompletion(Seconds(2)));
	pThread.join();

	EXPECT_TRUE(QueryScalarInt(db, "SELECT end_time FROM processes WHERE pid=" + std::to_string(childPid) + ";").has_value());
	rdns.Stop();
	db.Close();
}

// ── Test 15 ──
TEST_F(Phase2HardeningTest, RecoveredProcessExitDuringSeeding)
{
	ScopedChildProcess child;
	ASSERT_TRUE(child.Spawn());
	uint32_t deadPid = child.Pid();
	auto realInfo = process::ProcessManager::ReadProcessInfo(deadPid);
	ASSERT_TRUE(realInfo.has_value());

	storage::SQLiteDatabase db;
	ASSERT_TRUE(db.Open(TempPath("exit_during_seeding.db")));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));
	storage::ProcessRepository procRepo(db);
	ASSERT_TRUE(procRepo.Upsert(*realInfo));

	// Race simulation: child dies BETWEEN StartupAppState() scan and SeedRecoveredProcesses()
	child.TerminateAndWait();

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	processing::NetworkCoordinator coord;
	coord.SubscribeOrdered(persistence);

	DummyBpfTracker tracker;
	process::ProcessManager procMgr(tracker);
	flow::FlowManager flowMgr;
	processing::LifecycleScheduler scheduler(coord);
	scheduler.AddProcessor(procMgr);
	scheduler.AddProcessor(flowMgr);

	procMgr.SeedRecoveredProcesses({ *realInfo });
	// Immediate post-seeding tick executed by NetscopeApplication::Start() catches the race
	scheduler.Process();

	EXPECT_EQ(tracker.UntrackCount(deadPid), 1u);
	EXPECT_GE(coord.CurrentSeq(), 1u);

	std::thread pThread([&]() { persistence.RunLoop(); });
	persistence.Stop();
	ASSERT_TRUE(persistence.WaitForCompletion(Seconds(2)));
	pThread.join();

	EXPECT_TRUE(QueryScalarInt(db, "SELECT end_time FROM processes WHERE pid=" + std::to_string(deadPid) + ";").has_value());
	rdns.Stop();
	db.Close();
}

// ── Test 16 ──
TEST_F(Phase2HardeningTest, PidReuseBetweenLifecycleTicksAndRecovery)
{
	// Part A: DB recovery detects PID reuse across daemon crash
	ScopedChildProcess child1;
	ASSERT_TRUE(child1.Spawn());
	auto real1 = process::ProcessManager::ReadProcessInfo(child1.Pid());
	ASSERT_TRUE(real1.has_value());

	storage::SQLiteDatabase db;
	ASSERT_TRUE(db.Open(TempPath("pid_reuse.db")));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));
	storage::ProcessRepository procRepo(db);

	process::ProcessInfo forgedOld = *real1;
	forgedOld.start_time = real1->start_time - 5000ULL;
	forgedOld.name = "reused_old";
	ASSERT_TRUE(procRepo.Upsert(forgedOld));

	auto openProcs = procRepo.GetOpenProcesses();
	ASSERT_TRUE(openProcs.HasValue());
	ASSERT_EQ(openProcs.Value().size(), 1u);
	auto liveStart = process::ProcessManager::ReadProcessStartTime(openProcs.Value()[0].info.pid);
	EXPECT_TRUE(!liveStart || *liveStart != openProcs.Value()[0].info.start_time);
	ASSERT_TRUE(procRepo.CloseProcessById(openProcs.Value()[0].processId, ToUnixMilliseconds(System_Clock::now())));
	EXPECT_TRUE(QueryScalarInt(db, "SELECT end_time FROM processes WHERE pid=" + std::to_string(child1.Pid()) + ";").has_value());

	// Part B1: ProcessManager::Resolve() discards TERMINATED entries instead of returning stale process
	DummyBpfTracker tracker;
	process::ProcessManager procMgr(tracker);
	uint32_t terminatedPid = child1.Pid();
	auto firstRes = procMgr.Resolve(terminatedPid);
	ASSERT_TRUE(firstRes.has_value());
	EXPECT_EQ(firstRes->change, process::ProcessChange::STARTED);

	child1.TerminateAndWait();
	NetworkEvent exitEv{};
	exitEv.type = NetworkEventType::PROCESS_EXITED;
	exitEv.pid = terminatedPid;
	processing::ProcessingContext exitCtx(exitEv);
	procMgr.Process(exitCtx);
	ASSERT_TRUE(exitCtx.process.has_value());
	EXPECT_EQ(exitCtx.process->change, process::ProcessChange::EXITED);

	EXPECT_FALSE(procMgr.Resolve(terminatedPid).has_value());

	// Part B2: 1s lastVerified check evicts stale RUNNING entry if PID was silently reused
	ScopedChildProcess child2;
	ASSERT_TRUE(child2.Spawn());
	auto real2 = process::ProcessManager::ReadProcessInfo(child2.Pid());
	ASSERT_TRUE(real2.has_value());

	process::ProcessInfo staleRunning = *real2;
	staleRunning.start_time = real2->start_time - 5000ULL;
	staleRunning.name = "stale_cached";
	procMgr.SeedRecoveredProcesses({ staleRunning });

	std::this_thread::sleep_for(Milliseconds(1050));
	auto reVerified = procMgr.Resolve(child2.Pid());
	ASSERT_TRUE(reVerified.has_value());
	EXPECT_EQ(reVerified->change, process::ProcessChange::STARTED);
	EXPECT_EQ(reVerified->process.get().start_time, real2->start_time);

	db.Close();
}

// ── Test 17 ──
TEST_F(Phase2HardeningTest, CrashVsCleanShutdownCloseReasons)
{
	ScopedChildProcess child;
	ASSERT_TRUE(child.Spawn());

	std::string dbPath = TempPath("close_reasons.db");
	storage::SQLiteDatabase db;
	ASSERT_TRUE(db.Open(dbPath));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	processing::NetworkCoordinator coord;
	coord.SubscribeOrdered(persistence);
	processing::ProcessingPipeline pipeline(coord);
	DummyBpfTracker tracker;
	process::ProcessManager procMgr(tracker);
	flow::FlowManager flowMgr;
	pipeline.AddStage(procMgr);
	pipeline.AddStage(flowMgr);

	processing::LifecycleScheduler scheduler(coord);
	scheduler.AddProcessor(procMgr);
	scheduler.AddProcessor(flowMgr);

	std::thread pThread([&]() { persistence.RunLoop(); });
	pipeline.Process(MakePacketEvent(child.Pid(), "1.1.1.1", 55001, 443, 333));

	// Clean shutdown -> CAPTURE_STOPPED
	scheduler.Shutdown();
	persistence.Stop();
	ASSERT_TRUE(persistence.WaitForCompletion(Seconds(2)));
	pThread.join();

	EXPECT_EQ(QueryScalarText(db, "SELECT state FROM flows WHERE local_port=55001;"), "CLOSED");
	EXPECT_EQ(QueryScalarText(db, "SELECT close_reason FROM flows WHERE local_port=55001;"), "CAPTURE_STOPPED");

	// Crash reconciliation -> DAEMON_RESTARTED
	auto procIdOpt = QueryScalarInt(db, "SELECT process_id FROM processes LIMIT 1;");
	ASSERT_TRUE(procIdOpt.has_value());
	const std::string procIdStr = std::to_string(*procIdOpt);

	ASSERT_TRUE(db.Execute(
		"INSERT INTO flows (process_id, protocol, local_address, local_port, remote_address, remote_port, first_seen, last_seen, state, close_reason) "
		"VALUES (" + procIdStr + ", 6, '10.0.0.2', 55002, '1.1.1.1', 443, 100, 200, 'ACTIVE', 'NOT_CLOSED');"));
	ASSERT_TRUE(db.Execute(
		"INSERT INTO flows (process_id, protocol, local_address, local_port, remote_address, remote_port, first_seen, last_seen, state, close_reason) "
		"VALUES (" + procIdStr + ", 17, '10.0.0.2', 55003, '8.8.8.8', 53, 100, 200, 'IDLE', 'NOT_CLOSED');"));

	storage::FlowRepository flowRepo(db);
	ASSERT_TRUE(flowRepo.CloseStaleFlows(CloseReason::DAEMON_RESTARTED));

	EXPECT_EQ(QueryScalarText(db, "SELECT state FROM flows WHERE local_port=55002;"), "CLOSED");
	EXPECT_EQ(QueryScalarText(db, "SELECT close_reason FROM flows WHERE local_port=55002;"), "DAEMON_RESTARTED");
	EXPECT_EQ(QueryScalarText(db, "SELECT state FROM flows WHERE local_port=55003;"), "CLOSED");
	EXPECT_EQ(QueryScalarText(db, "SELECT close_reason FROM flows WHERE local_port=55003;"), "DAEMON_RESTARTED");

	rdns.Stop();
	db.Close();
}

// ── Test 18 ──
TEST_F(Phase2HardeningTest, ShutdownDuringActiveCapture)
{
	Config cfg;
	cfg.persistenceBatchDelay = Milliseconds(10);
	cfg.shutdownDrainTimeout = Seconds(3);
	Config::Initialize(cfg);

	ScopedChildProcess child;
	ASSERT_TRUE(child.Spawn());

	std::string dbPath = TempPath("shutdown_capture.db");
	storage::SQLiteDatabase db;
	ASSERT_TRUE(db.Open(dbPath));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));

	BoundedEventQueue<NetworkEvent> rawQueue(64);
	DummyBpfTracker tracker;
	process::ProcessManager procMgr(tracker);
	flow::FlowManager flowMgr;
	processing::NetworkCoordinator coord;
	processing::ProcessingPipeline pipeline(coord);
	pipeline.AddStage(procMgr);
	pipeline.AddStage(flowMgr);
	processing::PacketDispatcher dispatcher(rawQueue, pipeline);
	processing::LifecycleScheduler scheduler(coord);
	scheduler.AddProcessor(procMgr);
	scheduler.AddProcessor(flowMgr);

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);
	coord.SubscribeOrdered(persistence);

	std::thread persistThread([&]() { persistence.RunLoop(); });
	std::thread dispatcherThread([&]() { while (dispatcher.Run()) {} });

	for (int i = 0; i < 5; ++i)
	{
		ASSERT_EQ(rawQueue.TryPush(MakePacketEvent(child.Pid(), "93.184.216.34", 56001, 443, 100)), QueuePushResult::OK);
		ASSERT_EQ(rawQueue.TryPush(MakePacketEvent(child.Pid(), "93.184.216.34", 56002, 443, 200)), QueuePushResult::OK);
	}

	// Strict NetscopeApplication::Stop() shutdown ordering
	rawQueue.Shutdown();
	dispatcherThread.join();
	scheduler.Shutdown();
	persistence.Stop();
	ASSERT_TRUE(persistence.WaitForCompletion(Seconds(3)));
	persistThread.join();
	ASSERT_TRUE(db.CheckpointWal());
	db.Close();

	storage::SQLiteDatabase verifyDb;
	ASSERT_TRUE(verifyDb.Open(dbPath));
	EXPECT_EQ(QueryScalarInt(verifyDb, "SELECT COUNT(*) FROM flows WHERE state='CLOSED' AND close_reason='CAPTURE_STOPPED';"), 2);
	EXPECT_EQ(QueryScalarInt(verifyDb, "SELECT SUM(upload_bytes) FROM flows;"), 1500);
	EXPECT_EQ(QueryScalarText(verifyDb, "SELECT value FROM app_state WHERE key='committed_watermark';"),
		std::to_string(coord.CurrentSeq()));
	verifyDb.Close();
	rdns.Stop();
}

// ── Test 19 ──
TEST_F(Phase2HardeningTest, ShutdownDuringDatabaseOutageSafeJoin)
{
	Config cfg;
	cfg.persistenceBatchDelay = Milliseconds(10);
	cfg.persistenceBatchSize = 10;
	cfg.persistenceDegradedTimeout = Seconds(5);
	cfg.shutdownDrainTimeout = Milliseconds(50);
	Config::Initialize(cfg);

	FaultInjectingDatabase db;
	ASSERT_TRUE(db.Open(TempPath("outage_join.db")));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));
	const int commitsBefore = db.commitCalls.load();

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	db.ArmCommitBlock();
	persistence.OnOrderedEvent(processing::SequencedEvent{ 1, MakeFlowCreated(1, 7001, 57001, 256) });

	std::thread worker([&]() { persistence.RunLoop(); });
	struct WorkerGuard
	{
		FaultInjectingDatabase& db;
		storage::PersistenceService& persistence;
		hostname::RdnsResolver& rdns;
		std::thread& worker;
		~WorkerGuard()
		{
			db.ReleaseCommit();
			persistence.Stop();
			if (worker.joinable())
			{
				worker.join();
			}
			rdns.Stop();
		}
	} guard{ db, persistence, rdns, worker };

	ASSERT_TRUE(db.WaitUntilEnteredCommit(Seconds(5)));

	// Stop() must detect deadline without hanging OR closing DB while worker still holds m_dbMutex
	persistence.Stop();
	EXPECT_FALSE(persistence.WaitForCompletion(Milliseconds(50)));
	EXPECT_TRUE(db.IsOpen());

	// Once SQLite unblocks, worker exits cleanly BEFORE CheckpointWal() + Close()
	db.ReleaseCommit();
	worker.join();
	EXPECT_TRUE(persistence.WaitForCompletion(Seconds(2)));
	ASSERT_TRUE(db.CheckpointWal());
	db.Close();
	EXPECT_EQ(db.commitCalls.load(), commitsBefore + 1);
}

// ── Test 21 ──
TEST_F(Phase2HardeningTest, CrashRestartIntegrationAndSocketPermissions)
{
	std::string dbPath = TempPath("crash_restart.db");
	std::string sockPath = TempPath("crash_restart.sock");

	ScopedChildProcess survivor;
	ASSERT_TRUE(survivor.Spawn());
	auto survivorInfo = process::ProcessManager::ReadProcessInfo(survivor.Pid());
	ASSERT_TRUE(survivorInfo.has_value());

	// ─ Session 1 (Daemon 1 simulates crash without clean flow close) ─
	{
		storage::SQLiteDatabase db1;
		ASSERT_TRUE(db1.Open(dbPath));
		storage::SchemaManager schema;
		ASSERT_TRUE(schema.Initialize(db1));

		storage::AppStateRepository appState(db1);
		ASSERT_TRUE(db1.BeginTransaction());
		ASSERT_TRUE(appState.Set("instance_id", "1111"));
		ASSERT_TRUE(appState.Set("committed_watermark", "0"));
		ASSERT_TRUE(db1.Commit());

		hostname::DnsCache dnsCache;
		hostname::RdnsResolver rdns(dnsCache);
		storage::PersistenceService persist1(db1, dnsCache, rdns);
		processing::NetworkCoordinator coord1;
		coord1.SubscribeOrdered(persist1);
		processing::ProcessingPipeline pipe1(coord1);
		DummyBpfTracker tracker1;
		process::ProcessManager procMgr1(tracker1);
		flow::FlowManager flowMgr1;
		pipe1.AddStage(procMgr1);
		pipe1.AddStage(flowMgr1);

		std::thread p1([&]() { persist1.RunLoop(); });
		pipe1.Process(MakePacketEvent(survivor.Pid(), "1.1.1.1", 40001, 443, 256));

		// Simulate crash: stop persistence WITHOUT LifecycleScheduler::Shutdown()
		persist1.Stop();
		ASSERT_TRUE(persist1.WaitForCompletion(Seconds(2)));
		p1.join();
		rdns.Stop();
		db1.Close();
	}

	// ─ Session 2 (Daemon 2 recovers & runs UDS + post-restart traffic + clean shutdown) ─
	{
		storage::SQLiteDatabase db2;
		ASSERT_TRUE(db2.Open(dbPath));
		storage::SchemaManager schema;
		ASSERT_TRUE(schema.Initialize(db2));

		std::vector<process::ProcessInfo> recovered;
		{
			storage::AppStateRepository appState(db2);
			storage::FlowRepository flowRepo(db2);
			storage::ProcessRepository procRepo(db2);
			ASSERT_TRUE(db2.BeginTransaction());
			ASSERT_TRUE(appState.Set("instance_id", "2222"));
			ASSERT_TRUE(appState.Set("committed_watermark", "0"));
			ASSERT_TRUE(flowRepo.CloseStaleFlows(CloseReason::DAEMON_RESTARTED));
			auto openProcs = procRepo.GetOpenProcesses();
			ASSERT_TRUE(openProcs.HasValue());
			const int64_t nowMs = ToUnixMilliseconds(System_Clock::now());
			for (const auto& rec : openProcs.Value())
			{
				auto liveStart = process::ProcessManager::ReadProcessStartTime(rec.info.pid);
				if (liveStart && *liveStart == rec.info.start_time)
				{
					recovered.push_back(rec.info);
				}
				else
				{
					ASSERT_TRUE(procRepo.CloseProcessById(rec.processId, nowMs));
				}
			}
			ASSERT_TRUE(db2.Commit());
		}

		// Same-exe forked survivor and its open zero-flow test parent are both recovered cleanly
		ASSERT_GE(recovered.size(), 1u);
		const bool hasSurvivor = std::any_of(recovered.begin(), recovered.end(),
			[&](const process::ProcessInfo& p) { return p.pid == survivor.Pid(); });
		const bool hasSelfParent = std::any_of(recovered.begin(), recovered.end(),
			[](const process::ProcessInfo& p) { return p.pid == static_cast<uint32_t>(::getpid()); });
		EXPECT_TRUE(hasSurvivor);
		EXPECT_TRUE(hasSelfParent);
		EXPECT_EQ(QueryScalarText(db2, "SELECT close_reason FROM flows WHERE local_port=40001;"), "DAEMON_RESTARTED");

		hostname::DnsCache dnsCache;
		hostname::RdnsResolver rdns(dnsCache);
		ipc::IpcStreamServer ipcServer(dnsCache, sockPath, 2222, static_cast<uint32_t>(::getpid()), 64);
		std::thread ipcThread([&]() { ipcServer.Run(); });

		int clientFd = ConnectUds(sockPath);
		ASSERT_GE(clientFd, 0);

		struct stat st{};
		ASSERT_EQ(::stat(sockPath.c_str(), &st), 0);
		EXPECT_EQ(st.st_mode & 0777, 0666);
		if (::geteuid() == 0)
		{
			struct group grp{};
			struct group* result = nullptr;
			std::vector<char> buf(4096);
			if (::getgrnam_r("netscope", &grp, buf.data(), buf.size(), &result) == 0 && result != nullptr)
			{
				EXPECT_EQ(st.st_gid, result->gr_gid);
			}
		}

		auto hello = ReadWireFrame(clientFd);
		ASSERT_TRUE(hello.has_value());
		{
			ipc::ByteReader r(hello->body.data(), hello->body.size());
			EXPECT_EQ(r.ReadU64(), 2222u);
			EXPECT_EQ(r.ReadU16(), ipc::PROTOCOL_VERSION);
			EXPECT_EQ(r.ReadU16(), ipc::IPC_SCHEMA_VERSION);
		}
		ASSERT_TRUE(SendAll(clientFd, BuildClientHello(ipc::PROTOCOL_VERSION, 0)));
		ASSERT_EQ(ReadWireFrame(clientFd)->frameType, ipc::FrameType::ACK);

		storage::PersistenceService persist2(db2, dnsCache, rdns);
		processing::NetworkCoordinator coord2;
		coord2.SubscribeOrdered(persist2);
		coord2.SubscribeOrdered(ipcServer);

		processing::ProcessingPipeline pipe2(coord2);
		DummyBpfTracker tracker2;
		process::ProcessManager procMgr2(tracker2);
		flow::FlowManager flowMgr2;
		pipe2.AddStage(procMgr2);
		pipe2.AddStage(flowMgr2);
		processing::LifecycleScheduler scheduler2(coord2);
		scheduler2.AddProcessor(procMgr2);
		scheduler2.AddProcessor(flowMgr2);

		procMgr2.SeedRecoveredProcesses(recovered);
		std::thread p2([&]() { persist2.RunLoop(); });

		// Surviving process opens a new flow post-restart
		pipe2.Process(MakePacketEvent(survivor.Pid(), "8.8.4.4", 40002, 443, 512));

		bool sawNewFlowFrame = false;
		while (!sawNewFlowFrame)
		{
			auto f = ReadWireFrame(clientFd);
			ASSERT_TRUE(f.has_value());
			if (f->frameType == ipc::FrameType::FLOW_DELTA)
			{
				sawNewFlowFrame = true;
			}
		}
		EXPECT_TRUE(sawNewFlowFrame);

		::close(clientFd);
		scheduler2.Shutdown();
		ipcServer.Stop();
		ipcThread.join();
		persist2.Stop();
		ASSERT_TRUE(persist2.WaitForCompletion(Seconds(2)));
		p2.join();
		ASSERT_TRUE(db2.CheckpointWal());
		db2.Close();
		rdns.Stop();

		// Final verification across sessions
		storage::SQLiteDatabase db3;
		ASSERT_TRUE(db3.Open(dbPath));
		EXPECT_EQ(QueryScalarInt(db3, "SELECT COUNT(*) FROM processes WHERE pid=" + std::to_string(survivor.Pid()) + ";"), 1);
		EXPECT_EQ(QueryScalarText(db3, "SELECT close_reason FROM flows WHERE local_port=40001;"), "DAEMON_RESTARTED");
		EXPECT_EQ(QueryScalarText(db3, "SELECT state FROM flows WHERE local_port=40002;"), "CLOSED");
		EXPECT_EQ(QueryScalarText(db3, "SELECT close_reason FROM flows WHERE local_port=40002;"), "CAPTURE_STOPPED");
		EXPECT_EQ(QueryScalarInt(db3, "SELECT upload_bytes FROM flows WHERE local_port=40002;"), 512);
		EXPECT_EQ(QueryScalarText(db3, "SELECT value FROM app_state WHERE key='committed_watermark';"),
			std::to_string(coord2.CurrentSeq()));
		db3.Close();
	}
}

// ── Test 22 ──
TEST_F(Phase2HardeningTest, LiveDailyBandwidthUpdatesAlongsideHourlyAndRetentionReconcilesToday)
{
	Config cfg;
	cfg.persistenceBatchDelay = Milliseconds(10);
	cfg.persistenceBatchSize = 10;
	cfg.hourlyRetentionDays = 7;
	Config::Initialize(cfg);

	storage::SQLiteDatabase db;
	ASSERT_TRUE(db.Open(TempPath("live_daily.db")));
	storage::SchemaManager schema;
	ASSERT_TRUE(schema.Initialize(db));

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	uint32_t validIf = FindValidIfindex();
	ASSERT_GT(validIf, 0u);

	auto ev1 = MakeFlowCreated(1, 3100, 54001, 400, validIf);
	auto ev2 = MakeFlowUpdated(1, 3100, 54001, 1000, validIf);
	ev2.flowSnapshot.lastSeen = ev1.flowSnapshot.lastSeen;

	const int64_t eventMs = ToUnixMilliseconds(ev1.flowSnapshot.lastSeen);
	const int64_t todayStart = (eventMs / 86400000) * 86400000;
	const int64_t yesterdayStart = todayStart - 86400000;

	persistence.OnOrderedEvent(processing::SequencedEvent{ 1, std::move(ev1) });
	persistence.OnOrderedEvent(processing::SequencedEvent{ 2, std::move(ev2) });
	EXPECT_TRUE(persistence.Run());

	// Daily tables must be populated live right after PersistBatch(), without waiting for RunRetention()
	EXPECT_EQ(QueryScalarInt(db, "SELECT upload_bytes FROM bandwidth_hourly;"), 1000);
	EXPECT_EQ(QueryScalarInt(db, "SELECT upload_bytes FROM bandwidth_daily WHERE day_timestamp=" + std::to_string(todayStart) + ";"), 1000);
	EXPECT_EQ(QueryScalarInt(db, "SELECT tx_bytes FROM bandwidth_interface_hourly;"), 1000);
	EXPECT_EQ(QueryScalarInt(db, "SELECT tx_bytes FROM bandwidth_interface_daily WHERE day_timestamp=" + std::to_string(todayStart) + ";"), 1000);

	// Seed an unrolled yesterday hour row and run retention:
	// yesterday must roll up, and today must stay reconciled at 1000 (not doubled).
	auto procId = QueryScalarInt(db, "SELECT process_id FROM processes WHERE pid=3100;");
	ASSERT_TRUE(procId.has_value());
	auto ifaceName = QueryScalarText(db, "SELECT interface_name FROM bandwidth_interface_hourly LIMIT 1;");
	ASSERT_TRUE(ifaceName.has_value());

	ASSERT_TRUE(db.Execute(
		"INSERT INTO bandwidth_hourly (process_id, hour_timestamp, upload_bytes, download_bytes, flow_count) VALUES (" +
		std::to_string(*procId) + ", " + std::to_string(yesterdayStart + 3600000) + ", 250, 500, 1);"));
	ASSERT_TRUE(db.Execute(
		"INSERT INTO bandwidth_interface_hourly (interface_name, hour_timestamp, tx_bytes, rx_bytes, tx_packets, rx_packets) VALUES ('" +
		*ifaceName + "', " + std::to_string(yesterdayStart + 3600000) + ", 250, 500, 2, 3);"));

	persistence.RunRetention();

	EXPECT_EQ(QueryScalarInt(db, "SELECT upload_bytes FROM bandwidth_daily WHERE day_timestamp=" + std::to_string(todayStart) + ";"), 1000);
	EXPECT_EQ(QueryScalarInt(db, "SELECT tx_bytes FROM bandwidth_interface_daily WHERE day_timestamp=" + std::to_string(todayStart) + ";"), 1000);
	EXPECT_EQ(QueryScalarInt(db, "SELECT upload_bytes FROM bandwidth_daily WHERE day_timestamp=" + std::to_string(yesterdayStart) + ";"), 250);
	EXPECT_EQ(QueryScalarInt(db, "SELECT tx_bytes FROM bandwidth_interface_daily WHERE day_timestamp=" + std::to_string(yesterdayStart) + ";"), 250);

	persistence.Stop();
	EXPECT_FALSE(persistence.Run());
	rdns.Stop();
	db.Close();
}
