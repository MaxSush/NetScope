#include "NetscopeApplication.h"
#include <config/RuntimeInfo.h>
#include <logger/Logger.h>
#include <repository/AppStateRepository.h>
#include <repository/FlowRepository.h>
#include <repository/ProcessRepository.h>
#include <schema/SchemaManager.h>

#include <filesystem>
#include <random>
#include <system_error>
#include <unistd.h>

namespace netscope
{
	namespace
	{
		const char* PersistenceHealthName(storage::PersistenceHealth health)
		{
			switch (health)
			{
			case storage::PersistenceHealth::HEALTHY:
				return "HEALTHY";
			case storage::PersistenceHealth::RETRYING_DB_ERROR:
				return "RETRYING_DB_ERROR";
			case storage::PersistenceHealth::UNHEALTHY:
				return "UNHEALTHY";
			default:
				return "UNKNOWN";
			}
		}
	}

NetscopeApplication::NetscopeApplication(std::function<void()> onUnhealthy)
		: m_onUnhealthy(std::move(onUnhealthy)),
		 m_queue(Config::Get().rawQueueCapacity),
		 m_capture(m_queue),
		 m_coordinator(),
		 m_pipeline(m_coordinator),
		 m_dispatcher(m_queue, m_pipeline, m_onUnhealthy),
		 m_processManager(m_capture),
		 m_flowManager(),
		 m_lifecycleScheduler(m_coordinator),
		 m_dnsCache(),
		 m_rdnsResolver(m_dnsCache),
		 m_hostnameLoader(m_dnsCache),
		 m_database(),
		 m_persistenceService(m_database, m_dnsCache, m_rdnsResolver, m_onUnhealthy),
		 m_queryProvider(),
		 m_ipcServer(
			 m_dnsCache,
			 Config::Get().socketPath,
			 m_instanceId,
			 static_cast<uint32_t>(getpid()),
			 Config::Get().ipcQueueCapacity,
			 &m_queryProvider,
			 [this]() { return m_flowManager.GetSnapshot(); })
	{
		m_pipeline.AddStage(m_processManager);
		m_pipeline.AddStage(m_flowManager);

		m_lifecycleScheduler.AddProcessor(m_processManager);
		m_lifecycleScheduler.AddProcessor(m_flowManager);

		m_coordinator.SubscribeOrdered(m_persistenceService);
		m_coordinator.SubscribeOrdered(m_ipcServer);
	}

	NetscopeApplication::~NetscopeApplication()
	{
		Stop();
	}

	bool NetscopeApplication::Start()
	{
		m_stopped.store(false, std::memory_order_release);

		if (!InitializeDatabase())
		{
			return false;
		}

		if (!StartupAppState())
		{
			m_database.Close();
			return false;
		}

		if (auto qRes = m_queryProvider.Open(Config::Get().databasePath); !qRes)
		{
			LOG_ERROR("Failed to open read-only IPC query connection '{}': {}",
				Config::Get().databasePath, qRes.message);
			m_database.Close();
			return false;
		}

		if (!m_capture.Initialize())
		{
			LOG_ERROR("Error starting Capture Runtime");
			m_queryProvider.Close();
			m_database.Close();
			return false;
		}

		m_processManager.SeedRecoveredProcesses(m_survivingProcesses);
		m_ipcServer.SeedProcessIdentities(m_survivingProcesses);

		m_hostnameAvailable = m_hostnameLoader.Load();
		if(!m_hostnameAvailable)
		{
			LOG_WARN("Hostname capture unavailable — continuing without it");
		}

		m_running.store(true, std::memory_order_release);

		m_persistenceServiceThread = std::thread([this]()
			{
				m_persistenceService.RunLoop();
			});

		m_ipcThread = std::thread([this]()
			{
				m_ipcServer.Run();
			});

		m_dispatcherThread = std::thread([this]()
			{
				while (m_dispatcher.Run())
				{
					LOG_TRACE("Dispatcher tick");
				}
			});

		m_lifecycleThread = std::thread([this]()
			{
				const auto healthInterval = Config::Get().healthLogInterval;
				auto nextHealthLog = Steady_Clock::now() + healthInterval;
				// Run initial tick immediately so recovered processes that exited during startup seeding are detected
				while (m_running.load(std::memory_order_acquire))
				{
					LOG_TRACE("LifecycleScheduler tick");

					m_lifecycleScheduler.Process();
					m_ipcServer.SetActiveFlowCount(static_cast<uint32_t>(m_flowManager.ActiveFlowCount()));

					if (healthInterval > Seconds(0))
					{
						const auto now = Steady_Clock::now();
						if (now >= nextHealthLog)
						{
							LogHealthSummary("periodic", GetHealthSnapshot());
							nextHealthLog = now + healthInterval;
						}
					}

					std::unique_lock lock(m_stopMutex);
					m_stopCv.wait_for(lock, Config::Get().lifecycleInterval, [this]()
						{
							return !m_running.load(std::memory_order_acquire);
						});
				}
			});

		m_captureRuntimeThread = std::thread([this]() 
			{
				while (m_running.load(std::memory_order_acquire))
				{
					m_capture.Run();
				}
			});

		m_retentionThread = std::thread([this]() 
			{
				{
					std::unique_lock lock(m_stopMutex);
					if (m_stopCv.wait_for(lock, Seconds(60), [this]()
						{
							return !m_running.load(std::memory_order_acquire);
						}))
					{
						return;
					}
				}

				while (m_running.load(std::memory_order_acquire))
				{
					m_persistenceService.RunRetention();

					std::unique_lock lock(m_stopMutex);
					m_stopCv.wait_for(lock, Config::Get().retentionCheckInterval, [this]()
						{
							return !m_running.load(std::memory_order_acquire);
						});
				}
			});

		if (m_hostnameAvailable)
		{
			m_hostnameThread = std::thread([this]()
				{
					while (m_running)
					{
						m_hostnameLoader.Poll();
					}
				});
		}

		m_rdnsThread = std::thread([this]()
			{
				while (m_running)
				{
					m_rdnsResolver.Run();
				}
			});

		RuntimeInfoData rtInfo{};
		rtInfo.daemonPid = static_cast<uint32_t>(getpid());
		rtInfo.instanceId = m_instanceId;
		rtInfo.socketPath = Config::Get().socketPath;
		rtInfo.databasePath = Config::Get().databasePath;
		rtInfo.configPath = Config::Get().loadedConfigPath;
		if (auto rtPath = WriteRuntimeInfo(rtInfo))
		{
			m_writtenRuntimePath = *rtPath;
			LOG_INFO("Runtime info written to {}", *rtPath);
		}
		else
		{
			m_writtenRuntimePath.clear();
			LOG_WARN("Failed to write daemon runtime info file");
		}

		return true;
	}

	void NetscopeApplication::Stop()
	{
		if (m_stopped.exchange(true)) 
		{
			return;
		}

		{
			std::lock_guard lock(m_stopMutex);
			m_running.store(false, std::memory_order_release);
		}

		m_stopCv.notify_all();

		if (m_lifecycleThread.joinable()) 
		{
			m_lifecycleThread.join();
		}

		if (m_retentionThread.joinable()) 
		{
			m_retentionThread.join();
		}

		m_rdnsResolver.Stop();
		if (m_rdnsThread.joinable()) m_rdnsThread.join();

		// Stop capture producers BEFORE unloading BPF ringbuffers
		if (m_captureRuntimeThread.joinable()) 
		{
			m_captureRuntimeThread.join();
		}

		// Read kernel ringbuf drop counter BEFORE m_capture.Stop() unloads BPF maps.
		const uint64_t finalKernelDrops = m_capture.KernelRingbufDrops();
		const uint64_t finalUserspaceDrops = m_capture.UserspaceDrops();

		m_capture.Stop();

		if (m_hostnameThread.joinable()) 
		{
			m_hostnameThread.join();
		}

		m_hostnameLoader.Unload();

		// Drain raw packet queue, then close active flows cleanly
		m_queue.Shutdown();
		if (m_dispatcherThread.joinable()) 
		{
			m_dispatcherThread.join();
		}

		m_lifecycleScheduler.Shutdown();

		// Drain IPC queue & notify clients, then close read-only query handle before WAL checkpoint
		m_ipcServer.Stop();
		if (m_ipcThread.joinable()) 
		{
			m_ipcThread.join();
		}
		if (!m_writtenRuntimePath.empty())
		{
			std::error_code ec;
			std::filesystem::remove(m_writtenRuntimePath, ec);
			m_writtenRuntimePath.clear();
		}
		m_queryProvider.Close();

		// Drain persistence with deadline logging — NEVER close DB before join
		m_persistenceService.Stop();
		if (m_persistenceServiceThread.joinable())
		{
			if (!m_persistenceService.WaitForCompletion(Config::Get().shutdownDrainTimeout))
			{
				LOG_ERROR("Persistence drain exceeded {}ms deadline; waiting for safe worker exit before closing DB",
					Config::Get().shutdownDrainTimeout.count());
			}
			m_persistenceServiceThread.join();
		}

		if (m_database.IsOpen())
		{
			auto ck = m_database.CheckpointWal();
			if (!ck) 
			{
				LOG_WARN("WAL checkpoint on stop failed: {}", ck.message);
			}
			m_database.Close();
		}

		LogHealthSummary("shutdown", BuildHealthSnapshot(finalKernelDrops, finalUserspaceDrops));
	}

	RuntimeHealthSnapshot NetscopeApplication::GetHealthSnapshot() const
	{
		return BuildHealthSnapshot(m_capture.KernelRingbufDrops(), m_capture.UserspaceDrops());
	}

	RuntimeHealthSnapshot NetscopeApplication::BuildHealthSnapshot(uint64_t kernelRingbufDrops, uint64_t userspaceDrops) const
	{
		RuntimeHealthSnapshot snap{};
		snap.kernelRingbufDrops = kernelRingbufDrops;
		snap.userspaceDrops = userspaceDrops;
		snap.activeFlows = m_flowManager.ActiveFlowCount();
		snap.rawQueue = m_queue.GetMetrics();
		snap.ipc = m_ipcServer.GetMetrics();
		snap.persistence = m_persistenceService.GetMetrics();
		return snap;
	}

	void NetscopeApplication::LogHealthSummary(const char* phase, const RuntimeHealthSnapshot& snap) const
	{
		LOG_INFO(
			"Health summary ({}): ringbuf_drops={} userspace_drops={} active_flows={} "
			"raw_queue={}/{}(hwm={},pushed={},dropped={}) "
			"ipc_clients={} ipc_queue={}/{}(hwm={},dropped={},events={},overflows={},slow_disconnects={}) "
			"persistence={} persist_queue={}/{}(hwm={},dropped={},batches={},raw={},coalesced={},retries={},retention={}/{})",
			phase,
			snap.kernelRingbufDrops,
			snap.userspaceDrops,
			snap.activeFlows,
			snap.rawQueue.currentSize,
			snap.rawQueue.capacity,
			snap.rawQueue.highWatermark,
			snap.rawQueue.totalPushed,
			snap.rawQueue.totalDropped,
			snap.ipc.activeClients,
			snap.ipc.queue.currentSize,
			snap.ipc.queue.capacity,
			snap.ipc.queue.highWatermark,
			snap.ipc.queue.totalDropped,
			snap.ipc.totalEventsProcessed,
			snap.ipc.queueOverflows,
			snap.ipc.slowClientDisconnects,
			PersistenceHealthName(snap.persistence.health),
			snap.persistence.queue.currentSize,
			snap.persistence.queue.capacity,
			snap.persistence.queue.highWatermark,
			snap.persistence.queue.totalDropped,
			snap.persistence.batchesCommitted,
			snap.persistence.rawEventsInBatches,
			snap.persistence.coalescedEventsPersisted,
			snap.persistence.batchRetries,
			snap.persistence.retentionRuns,
			snap.persistence.retentionFailures);
	}

	bool netscope::NetscopeApplication::InitializeDatabase()
	{
		auto res = m_database.Open(Config::Get().databasePath);
		if (!res)
		{
			LOG_ERROR(res.message);
			return false;
		}

		storage::SchemaManager schema;

		res = schema.Initialize(m_database);
		if (!res)
		{
			LOG_ERROR(res.message);
			return false;
		}
		return true;
	}

	uint64_t netscope::NetscopeApplication::GenerateInstanceId()
	{
		std::random_device rd;
		return (static_cast<uint64_t>(rd()) << 32) | rd();
	}

	bool netscope::NetscopeApplication::StartupAppState()
	{
		m_survivingProcesses.clear();

		storage::AppStateRepository appState(m_database);
		storage::FlowRepository flowRepo(m_database);
		storage::ProcessRepository procRepo(m_database);

		auto txRes = m_database.BeginTransaction();
		if (!txRes)
		{
			LOG_ERROR("Failed to start startup state transaction: {}", txRes.message);
			return false;
		}

		bool ok = true;
		ok = ok && static_cast<bool>(appState.Set("instance_id", std::to_string(m_instanceId)));
		ok = ok && static_cast<bool>(appState.Set("committed_watermark", "0"));
		ok = ok && static_cast<bool>(appState.Set("daemon_pid", std::to_string(getpid())));
		ok = ok && static_cast<bool>(appState.Set("started_at", std::to_string(ToUnixMilliseconds(System_Clock::now()))));

		if (ok)
		{
			auto staleRes = flowRepo.CloseStaleFlows(CloseReason::DAEMON_RESTARTED);
			if (!staleRes)
			{
				LOG_ERROR("Failed to close stale flows on startup: {}", staleRes.message);
				ok = false;
			}
		}

		if (ok)
		{
			auto openProcs = procRepo.GetOpenProcesses();
			if (!openProcs.HasValue())
			{
				LOG_ERROR("Failed to query open processes on startup: {}", openProcs.Error().message);
				ok = false;
			}
			else
			{
				const int64_t nowMs = ToUnixMilliseconds(System_Clock::now());
				for (const auto& rec : openProcs.Value())
				{
					auto liveStart = process::ProcessManager::ReadProcessStartTime(rec.info.pid);
					if (liveStart && *liveStart == rec.info.start_time)
					{
						m_survivingProcesses.push_back(rec.info);
					}
					else
					{
						auto closeRes = procRepo.CloseProcessById(rec.processId, nowMs);
						if (!closeRes)
						{
							LOG_ERROR("Failed to close stale process_id={}: {}", rec.processId, closeRes.message);
							ok = false;
							break;
						}
					}
				}
			}
		}

		if (!ok || !m_database.Commit())
		{
			m_database.Rollback();
			m_survivingProcesses.clear();
			LOG_ERROR("Failed startup crash-recovery reconciliation");
			return false;
		}

		LOG_INFO("Crash-recovery complete: {} surviving process(es) seeded for continued tracking",
			m_survivingProcesses.size());
		return true;
	}
}