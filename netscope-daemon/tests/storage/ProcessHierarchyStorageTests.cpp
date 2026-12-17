#include <gtest/gtest.h>

#include <activity/DomainEvent.h>
#include <cache/DnsCache.h>
#include <config/Config.h>
#include <database/SQLiteDatabase.h>
#include <database/Statement.h>
#include <event/CloseReason.h>
#include <event/NetworkEvent.h>
#include <model/FlowSnapshot.h>
#include <model/IPAddress.h>
#include <model/ProcessInfo.h>
#include <persistence/PersistenceService.h>
#include <query/SQLiteQueryProvider.h>
#include <repository/AppStateRepository.h>
#include <repository/BandwidthRepository.h>
#include <repository/FlowRepository.h>
#include <repository/InterfaceBandwidthRepository.h>
#include <repository/ProcessRepository.h>
#include <resolver/RdnsResolver.h>
#include <schema/SchemaManager.h>
#include <time/TimeUtils.h>

#include <arpa/inet.h>
#include <unistd.h>

#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>

namespace fs = std::filesystem;

namespace
{
	using namespace netscope;

	class ProcessHierarchyStorageTest : public ::testing::Test
	{
	protected:
		void SetUp() override
		{
			Config cfg{};
			cfg.persistenceBatchSize = 32;
			cfg.persistenceBatchDelay = Milliseconds(10);
			cfg.retentionHours = 1;
			Config::Initialize(cfg);

			static uint64_t s_counter = 0;
			m_dir = "/tmp/netscope_stage3_test_" + std::to_string(::getpid()) + "_" + std::to_string(++s_counter);
			fs::create_directories(m_dir);
		}

		void TearDown() override
		{
			std::error_code ec;
			fs::remove_all(m_dir, ec);
			Config::Initialize(Config{});
		}

		std::string TempPath(const std::string& filename) const
		{
			return m_dir + "/" + filename;
		}

		std::optional<int64_t> QueryScalarInt(storage::SQLiteDatabase& db, const std::string& sql)
		{
			std::unique_ptr<storage::Statement> stmt;
			if (!db.Prepare(sql, stmt))
			{
				return std::nullopt;
			}
			if (stmt->Execute() != storage::StepResult::ROW || stmt->IsNull(0))
			{
				return std::nullopt;
			}
			return static_cast<int64_t>(stmt->GetInt64(0));
		}

		std::optional<std::string> QueryScalarText(storage::SQLiteDatabase& db, const std::string& sql)
		{
			std::unique_ptr<storage::Statement> stmt;
			if (!db.Prepare(sql, stmt))
			{
				return std::nullopt;
			}
			if (stmt->Execute() != storage::StepResult::ROW || stmt->IsNull(0))
			{
				return std::nullopt;
			}
			return stmt->GetText(0);
		}

		flow::IPAddress MakeIPv4(const char* dotted)
		{
			uint32_t raw = 0;
			EXPECT_EQ(::inet_pton(AF_INET, dotted, &raw), 1);
			return flow::IPAddress::IPv4(raw);
		}

		processing::FlowCreatedEvent MakeFlowCreated(uint64_t flowId, const process::ProcessInfo& proc, uint16_t srcPort, uint64_t bytes)
		{
			NetworkEvent ev{};
			ev.pid = proc.pid;
			ev.tid = proc.pid;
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

			flow::FlowSnapshot snap(ev);
			snap.flow_id = flowId;
			snap.key = flow::FlowKey::Create(snap.source, snap.destination, snap.protocol);
			snap.firstSeen = System_Clock::now();
			snap.lastSeen = snap.firstSeen;
			snap.statistics.uploadBytes = bytes;
			snap.statistics.uploadPackets = 1;
			snap.state = flow::FlowState::ACTIVE;
			return processing::FlowCreatedEvent{ std::move(snap), proc };
		}

		std::string m_dir;
	};

	TEST_F(ProcessHierarchyStorageTest, MigratesLegacyV3ToV4PreservingRowsAndParentIndex)
	{
		storage::SQLiteDatabase db;
		ASSERT_TRUE(db.Open(TempPath("legacy_v3.db")));

		ASSERT_TRUE(db.Execute("CREATE TABLE schema_version (version INTEGER PRIMARY KEY, description TEXT NOT NULL, applied_at INTEGER NOT NULL);"));
		ASSERT_TRUE(db.Execute("INSERT INTO schema_version VALUES (1, 'v1', 1000);"));
		ASSERT_TRUE(db.Execute("INSERT INTO schema_version VALUES (2, 'v2', 2000);"));
		ASSERT_TRUE(db.Execute("INSERT INTO schema_version VALUES (3, 'v3', 3000);"));
		ASSERT_TRUE(db.Execute("CREATE TABLE app_state (key TEXT PRIMARY KEY, value TEXT NOT NULL);"));
		ASSERT_TRUE(db.Execute("CREATE TABLE processes (process_id INTEGER PRIMARY KEY AUTOINCREMENT, pid INTEGER NOT NULL, start_time INTEGER NOT NULL, end_time INTEGER, name TEXT NOT NULL, exe_path TEXT NOT NULL DEFAULT '', UNIQUE(pid, start_time));"));
		ASSERT_TRUE(db.Execute(
			"CREATE TABLE flows ("
			"flow_id INTEGER PRIMARY KEY AUTOINCREMENT, process_id INTEGER NOT NULL, protocol INTEGER NOT NULL CHECK(protocol IN (6, 17)), "
			"interface_name TEXT DEFAULT NULL, local_address TEXT NOT NULL, local_port INTEGER NOT NULL, remote_address TEXT NOT NULL, remote_port INTEGER NOT NULL, "
			"remote_hostname TEXT, upload_bytes INTEGER NOT NULL DEFAULT 0, download_bytes INTEGER NOT NULL DEFAULT 0, "
			"upload_packets INTEGER NOT NULL DEFAULT 0, download_packets INTEGER NOT NULL DEFAULT 0, "
			"first_seen INTEGER NOT NULL, last_seen INTEGER NOT NULL, "
			"state TEXT NOT NULL DEFAULT 'ACTIVE' CHECK(state IN ('ACTIVE', 'IDLE', 'CLOSED')), "
			"close_reason TEXT NOT NULL DEFAULT 'NOT_CLOSED' CHECK(close_reason IN ('NOT_CLOSED','TCP_FIN','TCP_RESET','CONNECTION_REFUSED','TCP_TIMEOUT','PROCESS_EXITED','IDLE_TIMEOUT','KERNEL_ERROR','CAPTURE_STOPPED','UNKNOWN','DAEMON_RESTARTED')), "
			"FOREIGN KEY(process_id) REFERENCES processes(process_id), "
			"UNIQUE(process_id, protocol, local_address, local_port, remote_address, remote_port));"));
		ASSERT_TRUE(db.Execute("CREATE TABLE bandwidth_hourly (id INTEGER PRIMARY KEY AUTOINCREMENT, process_id INTEGER NOT NULL, hour_timestamp INTEGER NOT NULL, upload_bytes INTEGER NOT NULL DEFAULT 0, download_bytes INTEGER NOT NULL DEFAULT 0, flow_count INTEGER NOT NULL DEFAULT 0, FOREIGN KEY(process_id) REFERENCES processes(process_id), UNIQUE(process_id, hour_timestamp));"));
		ASSERT_TRUE(db.Execute("CREATE TABLE bandwidth_daily (id INTEGER PRIMARY KEY AUTOINCREMENT, process_id INTEGER NOT NULL, day_timestamp INTEGER NOT NULL, upload_bytes INTEGER NOT NULL DEFAULT 0, download_bytes INTEGER NOT NULL DEFAULT 0, flow_count INTEGER NOT NULL DEFAULT 0, FOREIGN KEY(process_id) REFERENCES processes(process_id), UNIQUE(process_id, day_timestamp));"));
		ASSERT_TRUE(db.Execute("CREATE TABLE bandwidth_interface_hourly (id INTEGER PRIMARY KEY AUTOINCREMENT, interface_name TEXT NOT NULL, hour_timestamp INTEGER NOT NULL, tx_bytes INTEGER NOT NULL DEFAULT 0, rx_bytes INTEGER NOT NULL DEFAULT 0, tx_packets INTEGER NOT NULL DEFAULT 0, rx_packets INTEGER NOT NULL DEFAULT 0, UNIQUE(interface_name, hour_timestamp));"));
		ASSERT_TRUE(db.Execute("CREATE TABLE bandwidth_interface_daily (id INTEGER PRIMARY KEY AUTOINCREMENT, interface_name TEXT NOT NULL, day_timestamp INTEGER NOT NULL, tx_bytes INTEGER NOT NULL DEFAULT 0, rx_bytes INTEGER NOT NULL DEFAULT 0, tx_packets INTEGER NOT NULL DEFAULT 0, rx_packets INTEGER NOT NULL DEFAULT 0, UNIQUE(interface_name, day_timestamp));"));
		ASSERT_TRUE(db.Execute("INSERT INTO processes (pid, start_time, name, exe_path) VALUES (77, 12345, 'v3proc', '/usr/bin/v3');"));

		storage::SchemaManager schema;
		ASSERT_TRUE(schema.Initialize(db));

		auto ver = schema.GetCurrentVersion(db);
		ASSERT_TRUE(ver.HasValue());
		EXPECT_EQ(ver.Value(), 5u);

		// Idempotent re-initialization
		ASSERT_TRUE(schema.Initialize(db));
		ver = schema.GetCurrentVersion(db);
		ASSERT_TRUE(ver.HasValue());
		EXPECT_EQ(ver.Value(), 5u);

		// Pre-existing row has NULL parent & uid columns and indexes were created
		EXPECT_FALSE(QueryScalarInt(db, "SELECT parent_pid FROM processes WHERE pid=77;").has_value());
		EXPECT_FALSE(QueryScalarInt(db, "SELECT parent_start_time FROM processes WHERE pid=77;").has_value());
		EXPECT_FALSE(QueryScalarInt(db, "SELECT uid FROM processes WHERE pid=77;").has_value());
		EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='idx_processes_parent_identity';"), 1);
		EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM sqlite_master WHERE type='index' AND name='idx_processes_uid';"), 1);

		storage::ProcessRepository repo(db);
		auto found = repo.Find(77, 12345);
		ASSERT_TRUE(found.HasValue());
		EXPECT_EQ(found.Value().parent_pid, 0u);
		EXPECT_EQ(found.Value().parent_start_time, 0u);
		EXPECT_FALSE(found.Value().uid.has_value());
		db.Close();
	}

	TEST_F(ProcessHierarchyStorageTest, ProcessRepositoryValidatesPairedParentIdentityAndHydrates)
	{
		storage::SQLiteDatabase db;
		ASSERT_TRUE(db.Open(":memory:"));
		storage::SchemaManager schema;
		ASSERT_TRUE(schema.Initialize(db));

		storage::ProcessRepository repo(db);

		// Reject half-populated parent identities
		process::ProcessInfo halfPidOnly{ 100, 1000, std::nullopt, "bad1", "/bin/a", 50, 0 };
		auto err1 = repo.Upsert(halfPidOnly);
		EXPECT_FALSE(err1.Success());
		EXPECT_EQ(err1.code, storage::DatabaseError::BIND_FAILED);

		process::ProcessInfo halfStartOnly{ 101, 1000, std::nullopt, "bad2", "/bin/a", 0, 500 };
		auto err2 = repo.Upsert(halfStartOnly);
		EXPECT_FALSE(err2.Success());
		EXPECT_EQ(err2.code, storage::DatabaseError::BIND_FAILED);
		EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM processes;"), 0);

		// Root process (0, 0) stored as SQL (NULL, NULL)
		process::ProcessInfo root{ 5000, 100, std::nullopt, "spotify", "/usr/share/spotify/spotify", 0, 0 };
		ASSERT_TRUE(repo.Upsert(root));
		EXPECT_FALSE(QueryScalarInt(db, "SELECT parent_pid FROM processes WHERE pid=5000;").has_value());
		EXPECT_FALSE(QueryScalarInt(db, "SELECT parent_start_time FROM processes WHERE pid=5000;").has_value());

		// Child process (5000, 100) stored as non-null ints and hydrated back
		process::ProcessInfo child{ 5120, 300, std::nullopt, "spotify", "/usr/share/spotify/spotify", 5000, 100 };
		ASSERT_TRUE(repo.Upsert(child));

		auto foundChild = repo.Find(5120, 300);
		ASSERT_TRUE(foundChild.HasValue());
		EXPECT_EQ(foundChild.Value().parent_pid, 5000u);
		EXPECT_EQ(foundChild.Value().parent_start_time, 100u);

		// Closing child preserves existing parent identity on conflict update even if (0, 0) passed
		child.end_time = 9999;
		child.parent_pid = 0;
		child.parent_start_time = 0;
		ASSERT_TRUE(repo.Upsert(child));
		auto closedChild = repo.Find(5120, 300);
		ASSERT_TRUE(closedChild.HasValue());
		EXPECT_EQ(closedChild.Value().end_time, 9999);
		EXPECT_EQ(closedChild.Value().parent_pid, 5000u);
		EXPECT_EQ(closedChild.Value().parent_start_time, 100u);

		auto openProcs = repo.GetOpenProcesses();
		ASSERT_TRUE(openProcs.HasValue());
		ASSERT_EQ(openProcs.Value().size(), 1u);
		EXPECT_EQ(openProcs.Value()[0].info.pid, 5000u);
		EXPECT_EQ(openProcs.Value()[0].info.parent_pid, 0u);
		db.Close();
	}

	TEST_F(ProcessHierarchyStorageTest, PersistsZeroFlowAncestorsAndSameBatchDiscoveryThenClosure)
	{
		storage::SQLiteDatabase db;
		ASSERT_TRUE(db.Open(TempPath("batch_discovery_closure.db")));
		storage::SchemaManager schema;
		ASSERT_TRUE(schema.Initialize(db));

		storage::AppStateRepository appState(db);
		ASSERT_TRUE(appState.Set("instance_id", "1"));
		ASSERT_TRUE(appState.Set("committed_watermark", "0"));

		hostname::DnsCache dnsCache;
		hostname::RdnsResolver rdns(dnsCache);
		storage::PersistenceService persistence(db, dnsCache, rdns);

		process::ProcessInfo rootA{ 5000, 100, std::nullopt, "spotify", "/usr/share/spotify/spotify", 0, 0 };
		process::ProcessInfo midB{ 5050, 200, std::nullopt, "spotify", "/usr/share/spotify/spotify", 5000, 100 };
		process::ProcessInfo childC{ 5120, 300, std::nullopt, "spotify", "/usr/share/spotify/spotify", 5050, 200 };
		process::ProcessInfo closedRootA = rootA;
		closedRootA.end_time = 99999;

		// Same batch: Discover A -> Discover B -> Discover C -> FlowCreated(C) -> ProcessClosed(A)
		persistence.OnOrderedEvent(processing::SequencedEvent{ 1, processing::ProcessDiscoveredEvent{ rootA } });
		persistence.OnOrderedEvent(processing::SequencedEvent{ 2, processing::ProcessDiscoveredEvent{ midB } });
		persistence.OnOrderedEvent(processing::SequencedEvent{ 3, processing::ProcessDiscoveredEvent{ childC } });
		persistence.OnOrderedEvent(processing::SequencedEvent{ 4, MakeFlowCreated(10, childC, 50001, 4096) });
		persistence.OnOrderedEvent(processing::SequencedEvent{ 5, processing::ProcessClosedEvent{ closedRootA } });

		ASSERT_TRUE(persistence.Run());
		persistence.Stop();
		rdns.Stop();

		EXPECT_EQ(QueryScalarText(db, "SELECT value FROM app_state WHERE key='committed_watermark';"), "5");
		EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM processes;"), 3);
		EXPECT_EQ(QueryScalarInt(db, "SELECT end_time FROM processes WHERE pid=5000;"), 99999);
		EXPECT_FALSE(QueryScalarInt(db, "SELECT end_time FROM processes WHERE pid=5050;").has_value());
		EXPECT_EQ(QueryScalarInt(db, "SELECT parent_pid FROM processes WHERE pid=5050;"), 5000);
		EXPECT_EQ(QueryScalarInt(db, "SELECT parent_pid FROM processes WHERE pid=5120;"), 5050);

		// Bandwidth & flows attributed strictly to socket-owning child C (zero double counting)
		EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM flows;"), 1);
		EXPECT_EQ(QueryScalarInt(db, "SELECT SUM(upload_bytes) FROM bandwidth_hourly WHERE process_id=(SELECT process_id FROM processes WHERE pid=5120);"), 4096);
		EXPECT_FALSE(QueryScalarInt(db, "SELECT SUM(upload_bytes) FROM bandwidth_hourly WHERE process_id=(SELECT process_id FROM processes WHERE pid=5000);").has_value());
		EXPECT_FALSE(QueryScalarInt(db, "SELECT SUM(upload_bytes) FROM bandwidth_hourly WHERE process_id=(SELECT process_id FROM processes WHERE pid=5050);").has_value());
		db.Close();
	}

	TEST_F(ProcessHierarchyStorageTest, CrashRecoveryHydratesOpenZeroFlowParentAndKeepsClosedHistoricalParent)
	{
		storage::SQLiteDatabase db;
		ASSERT_TRUE(db.Open(TempPath("crash_recovery_hierarchy.db")));
		storage::SchemaManager schema;
		ASSERT_TRUE(schema.Initialize(db));

		storage::ProcessRepository procRepo(db);
		storage::FlowRepository flowRepo(db);

		process::ProcessInfo openRootA{ 5000, 100, std::nullopt, "spotify", "/usr/share/spotify/spotify", 0, 0 };
		process::ProcessInfo closedMidB{ 5050, 200, 5555, "spotify", "/usr/share/spotify/spotify", 5000, 100 };
		process::ProcessInfo openChildC{ 5120, 300, std::nullopt, "spotify", "/usr/share/spotify/spotify", 5050, 200 };

		ASSERT_TRUE(procRepo.Upsert(openRootA));
		ASSERT_TRUE(procRepo.Upsert(closedMidB));
		ASSERT_TRUE(procRepo.Upsert(openChildC));

		auto childId = procRepo.GetProcessId(5120, 300);
		ASSERT_TRUE(childId.HasValue());
		auto flowEvt = MakeFlowCreated(1, openChildC, 51000, 256);
		ASSERT_TRUE(flowRepo.Upsert(flowEvt.flowSnapshot, childId.Value(), std::nullopt, std::nullopt));

		// Simulate startup crash recovery
		ASSERT_TRUE(flowRepo.CloseStaleFlows(CloseReason::DAEMON_RESTARTED));
		auto openProcs = procRepo.GetOpenProcesses();
		ASSERT_TRUE(openProcs.HasValue());
		ASSERT_EQ(openProcs.Value().size(), 2u); // Only A (zero-flow open) and C (open), NOT closed B

		bool sawA = false;
		bool sawC = false;
		for (const auto& rec : openProcs.Value())
		{
			if (rec.info.pid == 5000u)
			{
				sawA = true;
				EXPECT_EQ(rec.info.parent_pid, 0u);
				EXPECT_EQ(rec.info.parent_start_time, 0u);
			}
			else if (rec.info.pid == 5120u)
			{
				sawC = true;
				EXPECT_EQ(rec.info.parent_pid, 5050u);
				EXPECT_EQ(rec.info.parent_start_time, 200u);
			}
		}
		EXPECT_TRUE(sawA);
		EXPECT_TRUE(sawC);

		// Historical closed intermediate B remains intact in DB to reconstruct C -> B -> A
		auto historicalB = procRepo.Find(5050, 200);
		ASSERT_TRUE(historicalB.HasValue());
		EXPECT_EQ(historicalB.Value().parent_pid, 5000u);
		EXPECT_EQ(historicalB.Value().parent_start_time, 100u);
		EXPECT_EQ(historicalB.Value().end_time, 5555);
		db.Close();
	}

	TEST_F(ProcessHierarchyStorageTest, MultiPassRetentionPreservesZeroFlowParentsUntilChildrenExpire)
	{
		storage::SQLiteDatabase db;
		ASSERT_TRUE(db.Open(TempPath("retention_multipass.db")));
		storage::SchemaManager schema;
		ASSERT_TRUE(schema.Initialize(db));

		storage::ProcessRepository procRepo(db);
		hostname::DnsCache dnsCache;
		hostname::RdnsResolver rdns(dnsCache);
		storage::PersistenceService persistence(db, dnsCache, rdns);

		const int64_t nowMs = ToUnixMilliseconds(System_Clock::now());

		// Chain: A (closed, 0 flows) <- B (closed, 0 flows) <- C (still open, 1 expired closed flow)
		process::ProcessInfo procA{ 6000, 100, nowMs - 10000, "spotify", "/usr/share/spotify/spotify", 0, 0 };
		process::ProcessInfo procB{ 6050, 200, nowMs - 9000, "spotify", "/usr/share/spotify/spotify", 6000, 100 };
		process::ProcessInfo procC{ 6100, 300, std::nullopt, "spotify", "/usr/share/spotify/spotify", 6050, 200 };
		ASSERT_TRUE(procRepo.Upsert(procA));
		ASSERT_TRUE(procRepo.Upsert(procB));
		ASSERT_TRUE(procRepo.Upsert(procC));

		auto procCId = procRepo.GetProcessId(6100, 300);
		ASSERT_TRUE(procCId.HasValue());
		const int64_t expiredMs = nowMs - 7200000;
		ASSERT_TRUE(db.Execute(
			"INSERT INTO flows (process_id, protocol, local_address, local_port, remote_address, remote_port, first_seen, last_seen, state, close_reason) "
			"VALUES (" + std::to_string(procCId.Value()) + ", 6, '10.0.0.2', 52000, '1.1.1.1', 443, " +
			std::to_string(expiredMs) + ", " + std::to_string(expiredMs) + ", 'CLOSED', 'TCP_FIN');"));

		// Pass 1 & 2: C's expired flow is purged, leaving C with 0 flows, yet open C -> B -> A MUST all survive
		persistence.RunRetention();
		persistence.RunRetention();
		EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM flows;"), 0);
		EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM processes;"), 3);

		// Once C exits, C is purged immediately and B -> A cascade away on subsequent passes
		ASSERT_TRUE(procRepo.CloseProcessById(procCId.Value(), nowMs - 1000));
		persistence.RunRetention();
		EXPECT_FALSE(QueryScalarInt(db, "SELECT process_id FROM processes WHERE pid=6100;").has_value());

		persistence.RunRetention();
		persistence.RunRetention();
		EXPECT_EQ(QueryScalarInt(db, "SELECT COUNT(*) FROM processes;"), 0);

		persistence.Stop();
		rdns.Stop();
		db.Close();
	}

	TEST_F(ProcessHierarchyStorageTest, MigratesV4ToV5AndRoundTripsNullableAndBoundaryUids)
	{
		storage::SQLiteDatabase db;
		ASSERT_TRUE(db.Open(TempPath("legacy_v4.db")));
		ASSERT_TRUE(db.Execute("CREATE TABLE schema_version (version INTEGER PRIMARY KEY, description TEXT NOT NULL, applied_at INTEGER NOT NULL);"));
		ASSERT_TRUE(db.Execute("INSERT INTO schema_version VALUES (1, 'v1', 1000);"));
		ASSERT_TRUE(db.Execute("INSERT INTO schema_version VALUES (2, 'v2', 2000);"));
		ASSERT_TRUE(db.Execute("INSERT INTO schema_version VALUES (3, 'v3', 3000);"));
		ASSERT_TRUE(db.Execute("INSERT INTO schema_version VALUES (4, 'v4', 4000);"));
		ASSERT_TRUE(db.Execute("CREATE TABLE app_state (key TEXT PRIMARY KEY, value TEXT NOT NULL);"));
		ASSERT_TRUE(db.Execute("CREATE TABLE processes (process_id INTEGER PRIMARY KEY AUTOINCREMENT, pid INTEGER NOT NULL, start_time INTEGER NOT NULL, end_time INTEGER, name TEXT NOT NULL, exe_path TEXT NOT NULL DEFAULT '', parent_pid INTEGER DEFAULT NULL, parent_start_time INTEGER DEFAULT NULL, UNIQUE(pid, start_time));"));
		ASSERT_TRUE(db.Execute("CREATE TABLE flows (flow_id INTEGER PRIMARY KEY AUTOINCREMENT, process_id INTEGER NOT NULL, protocol INTEGER NOT NULL CHECK(protocol IN (6, 17)), interface_name TEXT DEFAULT NULL, local_address TEXT NOT NULL, local_port INTEGER NOT NULL, remote_address TEXT NOT NULL, remote_port INTEGER NOT NULL, remote_hostname TEXT, upload_bytes INTEGER NOT NULL DEFAULT 0, download_bytes INTEGER NOT NULL DEFAULT 0, upload_packets INTEGER NOT NULL DEFAULT 0, download_packets INTEGER NOT NULL DEFAULT 0, first_seen INTEGER NOT NULL, last_seen INTEGER NOT NULL, state TEXT NOT NULL DEFAULT 'ACTIVE', close_reason TEXT NOT NULL DEFAULT 'NOT_CLOSED', FOREIGN KEY(process_id) REFERENCES processes(process_id), UNIQUE(process_id, protocol, local_address, local_port, remote_address, remote_port));"));
		ASSERT_TRUE(db.Execute("CREATE TABLE bandwidth_hourly (id INTEGER PRIMARY KEY AUTOINCREMENT, process_id INTEGER NOT NULL, hour_timestamp INTEGER NOT NULL, upload_bytes INTEGER NOT NULL DEFAULT 0, download_bytes INTEGER NOT NULL DEFAULT 0, flow_count INTEGER NOT NULL DEFAULT 0, FOREIGN KEY(process_id) REFERENCES processes(process_id), UNIQUE(process_id, hour_timestamp));"));
		ASSERT_TRUE(db.Execute("CREATE TABLE bandwidth_daily (id INTEGER PRIMARY KEY AUTOINCREMENT, process_id INTEGER NOT NULL, day_timestamp INTEGER NOT NULL, upload_bytes INTEGER NOT NULL DEFAULT 0, download_bytes INTEGER NOT NULL DEFAULT 0, flow_count INTEGER NOT NULL DEFAULT 0, FOREIGN KEY(process_id) REFERENCES processes(process_id), UNIQUE(process_id, day_timestamp));"));
		ASSERT_TRUE(db.Execute("CREATE TABLE bandwidth_interface_hourly (id INTEGER PRIMARY KEY AUTOINCREMENT, interface_name TEXT NOT NULL, hour_timestamp INTEGER NOT NULL, tx_bytes INTEGER NOT NULL DEFAULT 0, rx_bytes INTEGER NOT NULL DEFAULT 0, tx_packets INTEGER NOT NULL DEFAULT 0, rx_packets INTEGER NOT NULL DEFAULT 0, UNIQUE(interface_name, hour_timestamp));"));
		ASSERT_TRUE(db.Execute("CREATE TABLE bandwidth_interface_daily (id INTEGER PRIMARY KEY AUTOINCREMENT, interface_name TEXT NOT NULL, day_timestamp INTEGER NOT NULL, tx_bytes INTEGER NOT NULL DEFAULT 0, rx_bytes INTEGER NOT NULL DEFAULT 0, tx_packets INTEGER NOT NULL DEFAULT 0, rx_packets INTEGER NOT NULL DEFAULT 0, UNIQUE(interface_name, day_timestamp));"));
		ASSERT_TRUE(db.Execute("INSERT INTO processes (pid, start_time, name, exe_path) VALUES (88, 5000, 'legacy_v4', '/usr/bin/v4');"));

		storage::SchemaManager schema;
		ASSERT_TRUE(schema.Initialize(db));
		auto ver = schema.GetCurrentVersion(db);
		ASSERT_TRUE(ver.HasValue());
		EXPECT_EQ(ver.Value(), 5u);

		// Legacy v4 row stays NULL (unknown), never coerced to root (0)
		EXPECT_FALSE(QueryScalarInt(db, "SELECT uid FROM processes WHERE pid=88;").has_value());

		storage::ProcessRepository repo(db);
		process::ProcessInfo rootProc{ 100, 1000, std::nullopt, "rootd", "/usr/sbin/rootd", 0, 0, 0u };
		process::ProcessInfo userProc{ 200, 2000, std::nullopt, "curl", "/usr/bin/curl", 0, 0, 1000u };
		process::ProcessInfo maxUidProc{ 300, 3000, std::nullopt, "nobody", "/usr/bin/id", 0, 0, std::numeric_limits<uint32_t>::max() };
		process::ProcessInfo unknownProc{ 400, 4000, std::nullopt, "opaque", "/usr/bin/opaque", 0, 0, std::nullopt };

		ASSERT_TRUE(repo.Upsert(rootProc));
		ASSERT_TRUE(repo.Upsert(userProc));
		ASSERT_TRUE(repo.Upsert(maxUidProc));
		ASSERT_TRUE(repo.Upsert(unknownProc));

		// Upserting known UID process later with unknown UID preserves known UID
		userProc.end_time = 9000;
		userProc.uid = std::nullopt;
		ASSERT_TRUE(repo.Upsert(userProc));

		auto fRoot = repo.Find(100, 1000);
		auto fUser = repo.Find(200, 2000);
		auto fMax = repo.Find(300, 3000);
		auto fUnknown = repo.Find(400, 4000);
		ASSERT_TRUE(fRoot.HasValue() && fUser.HasValue() && fMax.HasValue() && fUnknown.HasValue());
		EXPECT_EQ(fRoot.Value().uid, std::optional<uint32_t>(0u));
		EXPECT_EQ(fUser.Value().uid, std::optional<uint32_t>(1000u));
		EXPECT_EQ(fMax.Value().uid, std::optional<uint32_t>(std::numeric_limits<uint32_t>::max()));
		EXPECT_FALSE(fUnknown.Value().uid.has_value());

		db.Close();
	}

	TEST_F(ProcessHierarchyStorageTest, SQLiteQueryProviderIsolatesUidRedactsCrossUidParentsAndUnblocksWalCheckpoint)
	{
		const std::string dbPath = TempPath("query_provider.db");
		storage::SQLiteDatabase db;
		ASSERT_TRUE(db.Open(dbPath));
		storage::SchemaManager schema;
		ASSERT_TRUE(schema.Initialize(db));

		storage::AppStateRepository appState(db);
		ASSERT_TRUE(appState.Set("instance_id", "4242"));
		ASSERT_TRUE(appState.Set("committed_watermark", "99"));
		ASSERT_TRUE(appState.Set("daemon_pid", "555"));
		ASSERT_TRUE(appState.Set("started_at", "1700000000000"));

		storage::ProcessRepository procRepo(db);
		storage::FlowRepository flowRepo(db);
		storage::BandwidthRepository bwRepo(db);
		storage::InterfaceBandwidthRepository ifaceRepo(db);

		// Root parent (uid=0) -> Child belonging to uid=1000, plus uid=2000 and unknown uid=nullopt
		process::ProcessInfo rootParent{ 10, 100, std::nullopt, "sshd", "/usr/sbin/sshd", 0, 0, 0u };
		process::ProcessInfo user1000{ 11, 200, std::nullopt, "sshd", "/usr/sbin/sshd", 10, 100, 1000u };
		process::ProcessInfo user2000{ 12, 300, std::nullopt, "wget", "/usr/bin/wget", 0, 0, 2000u };
		process::ProcessInfo unknownUid{ 13, 400, std::nullopt, "anon", "/usr/bin/anon", 0, 0, std::nullopt };

		ASSERT_TRUE(procRepo.Upsert(rootParent));
		ASSERT_TRUE(procRepo.Upsert(user1000));
		ASSERT_TRUE(procRepo.Upsert(user2000));
		ASSERT_TRUE(procRepo.Upsert(unknownUid));

		auto idRoot = procRepo.GetProcessId(10, 100).Value();
		auto id1000 = procRepo.GetProcessId(11, 200).Value();
		auto id2000 = procRepo.GetProcessId(12, 300).Value();
		auto idUnk = procRepo.GetProcessId(13, 400).Value();

		auto f1000Active = MakeFlowCreated(1, user1000, 50001, 1000);
		auto f2000Active = MakeFlowCreated(2, user2000, 50002, 2000);
		auto fUnkActive = MakeFlowCreated(3, unknownUid, 50003, 3000);
		ASSERT_TRUE(flowRepo.Upsert(f1000Active.flowSnapshot, id1000, "u1000.example", "eth0"));
		ASSERT_TRUE(flowRepo.Upsert(f2000Active.flowSnapshot, id2000, "u2000.example", "eth0"));
		ASSERT_TRUE(flowRepo.Upsert(fUnkActive.flowSnapshot, idUnk, "unk.example", "eth0"));

		auto f1000Closed = MakeFlowCreated(4, user1000, 51001, 400);
		f1000Closed.flowSnapshot.state = flow::FlowState::CLOSED;
		f1000Closed.flowSnapshot.terminationInfo.closeReason = CloseReason::TCP_FIN;
		auto f2000Closed = MakeFlowCreated(5, user2000, 51002, 800);
		f2000Closed.flowSnapshot.state = flow::FlowState::CLOSED;
		f2000Closed.flowSnapshot.terminationInfo.closeReason = CloseReason::TCP_FIN;
		ASSERT_TRUE(flowRepo.Upsert(f1000Closed.flowSnapshot, id1000, "closed1000.example", "eth0"));
		ASSERT_TRUE(flowRepo.Upsert(f2000Closed.flowSnapshot, id2000, "closed2000.example", "eth0"));

		ASSERT_TRUE(bwRepo.AccumulateHourly(idRoot, 3600000, 50, 50, 1));
		ASSERT_TRUE(bwRepo.AccumulateHourly(id1000, 3600000, 100, 200, 1));
		ASSERT_TRUE(bwRepo.AccumulateHourly(id2000, 3600000, 300, 400, 1));
		ASSERT_TRUE(bwRepo.AccumulateDaily(id1000, 0, 100, 200, 1));
		ASSERT_TRUE(bwRepo.AccumulateDaily(id2000, 0, 300, 400, 1));
		ASSERT_TRUE(ifaceRepo.AccumulateHourly("eth0", 3600000, 450, 650, 3, 3));
		ASSERT_TRUE(ifaceRepo.AccumulateDaily("eth0", 0, 450, 650, 3, 3));

		storage::SQLiteQueryProvider provider;
		ASSERT_TRUE(provider.Open(dbPath));

		// Admin query sees everything including root parent, unknown UID, and interface rollups
		auto adminSnap = provider.QuerySnapshot(std::nullopt);
		ASSERT_TRUE(adminSnap.HasValue());
		EXPECT_EQ(adminSnap.Value().instanceId, 4242u);
		EXPECT_EQ(adminSnap.Value().committedWatermark, 99u);
		EXPECT_EQ(adminSnap.Value().processes.size(), 4u);
		EXPECT_EQ(adminSnap.Value().activeFlows.size(), 3u);
		bool adminSawChildWithParent = false;
		for (const auto& p : adminSnap.Value().processes)
		{
			if (p.pid == 11u)
			{
				adminSawChildWithParent = (p.parent_pid == 10u && p.parent_start_time == 100u);
			}
		}
		EXPECT_TRUE(adminSawChildWithParent);

		auto adminHist = provider.QueryHistory(std::nullopt, query::HistoryQuery{});
		ASSERT_TRUE(adminHist.HasValue());
		EXPECT_FALSE(adminHist.Value().interfaceRollupsRestricted);
		EXPECT_EQ(adminHist.Value().closedFlows.size(), 2u);
		EXPECT_EQ(adminHist.Value().processHourly.size(), 3u);
		EXPECT_EQ(adminHist.Value().interfaceHourly.size(), 1u);
		EXPECT_EQ(adminHist.Value().interfaceDaily.size(), 1u);

		// Non-admin (uid=1000) sees ONLY uid=1000, cross-UID parent redacted to (0,0), interface rollups restricted
		auto userSnap = provider.QuerySnapshot(1000u);
		ASSERT_TRUE(userSnap.HasValue());
		ASSERT_EQ(userSnap.Value().processes.size(), 1u);
		EXPECT_EQ(userSnap.Value().processes[0].pid, 11u);
		EXPECT_EQ(userSnap.Value().processes[0].parent_pid, 0u);
		EXPECT_EQ(userSnap.Value().processes[0].parent_start_time, 0u);
		EXPECT_EQ(userSnap.Value().processes[0].uid, std::optional<uint32_t>(1000u));
		ASSERT_EQ(userSnap.Value().activeFlows.size(), 1u);
		EXPECT_EQ(userSnap.Value().activeFlows[0].pid, 11u);

		auto userHist = provider.QueryHistory(1000u, query::HistoryQuery{});
		ASSERT_TRUE(userHist.HasValue());
		EXPECT_TRUE(userHist.Value().interfaceRollupsRestricted);
		EXPECT_TRUE(userHist.Value().interfaceHourly.empty());
		EXPECT_TRUE(userHist.Value().interfaceDaily.empty());
		ASSERT_EQ(userHist.Value().closedFlows.size(), 1u);
		EXPECT_EQ(userHist.Value().closedFlows[0].pid, 11u);
		ASSERT_EQ(userHist.Value().processHourly.size(), 1u);
		EXPECT_EQ(userHist.Value().processHourly[0].uid, std::optional<uint32_t>(1000u));
		ASSERT_EQ(userHist.Value().processDaily.size(), 1u);

		// Closing query provider allows clean WAL truncate checkpoint
		provider.Close();
		EXPECT_TRUE(db.CheckpointWal());
		db.Close();
	}
}
