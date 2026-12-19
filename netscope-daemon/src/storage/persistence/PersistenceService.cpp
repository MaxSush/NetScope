#include "PersistenceService.h"

#include <unordered_map>
#include <logger/Logger.h>

#include <config/Config.h>

namespace netscope::storage
{
	netscope::storage::PersistenceService::PersistenceService(IDatabase& database, 
		const hostname::DnsCache& dnsCache, hostname::RdnsResolver& rdnsResolver, std::function<void()> onUnhealthy)
		: m_processRepository(database),
		m_flowRepository(database),
		m_bandwidthRepository(database),
		m_appStateRepository(database),
		m_interfaceBandwidthRepository(database),
		m_db(database),
		m_dnsCache(dnsCache),
		m_rdnsResolver(rdnsResolver),
		m_queue(Config::Get().persistenceQueueCapacity),
		m_onUnhealthy(std::move(onUnhealthy))
	{
		m_batchBuffer.reserve(Config::Get().persistenceBatchSize);
	}

	bool PersistenceService::Run()
	{
		if (m_loopState == BatchLoopState::WAITING_FOR_EVENTS)
		{
			if (!BuildBatch())
			{
				return false; // Queue drained and shut down
			}
			Optimize(); // Runs ONCE per batch
		}
		else // RETRY_SAME_BATCH
		{
			if (m_stopRequested.load(std::memory_order_acquire))
			{
				// One final immediate attempt; do not hold shutdown for degraded_timeout
				auto finalRes = PersistBatch();
				if (finalRes)
				{
					m_batchBuffer.clear();
					m_batchHighestSeq = 0;
					m_loopState = BatchLoopState::WAITING_FOR_EVENTS;
					return !m_queue.IsShutdown() || !m_queue.Empty();
				}
				LOG_ERROR("[storage] Shutdown persistence flush failed coalesced_count={} highest_seq={} error='{}'",
					m_batchBuffer.size(), m_batchHighestSeq, finalRes.message);
				return false;
			}

			{
				std::unique_lock lock(m_retryMutex);
				m_retryCv.wait_for(lock, Milliseconds(250), [this]()
					{
						return m_stopRequested.load(std::memory_order_acquire);
					});
			}

			bool timedOut = false;
			{
				std::lock_guard lock(m_stateMutex);
				if (m_hasRetryStart &&
					(Steady_Clock::now() - m_retryStartedAt) >= Config::Get().persistenceDegradedTimeout)
				{
					timedOut = true;
				}
			}
			if (timedOut)
			{
				uint64_t ceiling = (m_batchHighestSeq > 0) ? (m_batchHighestSeq - 1) : 0;
				TransitionToUnhealthy(ceiling, "persistence degraded timeout exceeded");
				return false;
			}
		}

		// Enforce UNHEALTHY watermark ceiling even for in-flight batches
		uint64_t ceiling = m_watermarkCeilingSeq.load(std::memory_order_acquire);
		if (m_batchHighestSeq > ceiling)
		{
			LOG_WARN("[storage] Dropping batch exceeding UNHEALTHY watermark ceiling highest_seq={} ceiling_seq={} coalesced_count={}",
				m_batchHighestSeq, ceiling, m_batchBuffer.size());
			m_batchBuffer.clear();
			m_batchHighestSeq = 0;
			m_loopState = BatchLoopState::WAITING_FOR_EVENTS;
			return false;
		}

		auto res = PersistBatch();
		if (res)
		{
			m_batchBuffer.clear();
			m_batchHighestSeq = 0;
			m_loopState = BatchLoopState::WAITING_FOR_EVENTS;
			{
				std::lock_guard lock(m_stateMutex);
				if (m_health.load(std::memory_order_relaxed) == PersistenceHealth::RETRYING_DB_ERROR)
				{
					m_health.store(PersistenceHealth::HEALTHY, std::memory_order_release);
					m_hasRetryStart = false;
					LOG_INFO("[storage] Persistence recovered from transient DB failure retries={}",
						m_batchRetries.load(std::memory_order_relaxed));
				}
			}
			return true;
		}

		const uint64_t retries = m_batchRetries.fetch_add(1, std::memory_order_relaxed) + 1;
		if (retries == 1 || (retries % 20) == 0)
		{
			LOG_ERROR("[storage] Failed to persist batch; retaining for retry coalesced_count={} highest_seq={} retries={} error='{}'",
				m_batchBuffer.size(), m_batchHighestSeq, retries, res.message);
		}
		else
		{
			LOG_DEBUG("[storage] Retrying failed persistence batch coalesced_count={} highest_seq={} retries={} error='{}'",
				m_batchBuffer.size(), m_batchHighestSeq, retries, res.message);
		}

		{
			std::lock_guard lock(m_stateMutex);
			if (m_health.load(std::memory_order_relaxed) == PersistenceHealth::HEALTHY)
			{
				m_health.store(PersistenceHealth::RETRYING_DB_ERROR, std::memory_order_release);
				m_retryStartedAt = Steady_Clock::now();
				m_hasRetryStart = true;
			}
		}
		m_loopState = BatchLoopState::RETRY_SAME_BATCH;
		return true;
	}

	void PersistenceService::RunLoop()
	{
		{
			std::lock_guard lock(m_completionMutex);
			m_workerDone = false;
		}

		while (Run()) {}

		{
			std::lock_guard lock(m_completionMutex);
			m_workerDone = true;
		}
		m_completionCv.notify_all();
		LOG_INFO("[storage] Persistence worker stopped batches_committed={} raw_events={} coalesced_events={}",
			m_batchesCommitted.load(std::memory_order_relaxed),
			m_rawEventsInBatches.load(std::memory_order_relaxed),
			m_coalescedEventsPersisted.load(std::memory_order_relaxed));
	}

	void PersistenceService::Stop()
	{
		{
			std::lock_guard lock(m_retryMutex);
			m_stopRequested.store(true, std::memory_order_release);
		}
		m_retryCv.notify_all();
		m_queue.Shutdown();
	}

	void PersistenceService::RunRetention()
	{
		m_retentionRuns.fetch_add(1, std::memory_order_relaxed);
		if (!ExecuteRetentionTransaction())
		{
			m_retentionFailures.fetch_add(1, std::memory_order_relaxed);
		}
	}

	bool PersistenceService::ExecuteRetentionTransaction()
	{
		std::lock_guard dbLock(m_dbMutex);

		const auto& config = Config::Get();
		auto now = ToUnixMilliseconds(System_Clock::now());

		auto res = m_db.BeginTransaction();
		if (!res)
		{
			LOG_ERROR("[storage] Retention failed step=begin_transaction error='{}'", res.message);
			return false;
		}

		auto failStep = [this](const char* step, const std::string& msg)
		{
			LOG_ERROR("[storage] Retention failed step={} error='{}'", step, msg);
			m_db.Rollback();
			return false;
		};

		// 1. Purge old closed flows
		if (config.retentionHours > 0)
		{
			int64_t flowCutoff = now - (static_cast<int64_t>(config.retentionHours) * 3600000);
			constexpr auto PurgeFlowSql = R"sql(
   			DELETE FROM flows WHERE state = 'CLOSED' AND last_seen < ?;
   		)sql";

			std::unique_ptr<Statement> statement;
			res = m_db.Prepare(PurgeFlowSql, statement);
			if (!res)
			{
				return failStep("prepare_purge_flows", res.message);
			}
			res = statement->Bind(1, flowCutoff);
			if (!res)
			{
				return failStep("bind_purge_flows", res.message);
			}
			if (statement->Execute() != StepResult::DONE)
			{
				return failStep("execute_purge_flows", "statement step failed");
			}
		}

		// 2. Roll up yesterday's (and today's if hourly history is retained) hourly bandwidth into daily
		int64_t todayStart = (now / 86400000) * 86400000;
		int64_t yesterdayStart = todayStart - 86400000;
		res = m_bandwidthRepository.RollUpDaily(yesterdayStart);
		if (!res)
		{
			return failStep("rollup_process_daily_yesterday", res.message);
		}
		if (config.hourlyRetentionDays >= 1)
		{
			res = m_bandwidthRepository.RollUpDaily(todayStart);
			if (!res)
			{
				return failStep("rollup_process_daily_today", res.message);
			}
		}

		// 3. Purge bandwidth data
		int64_t hourlyCutoff = now - (static_cast<int64_t>(config.hourlyRetentionDays) * 86400000);
		res = m_bandwidthRepository.PurgeHourlyBefore(hourlyCutoff);
		if (!res)
		{
			return failStep("purge_process_hourly", res.message);
		}

		int64_t dailyCutoff = now - (static_cast<int64_t>(config.dailyRetentionDays) * 86400000);
		res = m_bandwidthRepository.PurgeDailyBefore(dailyCutoff);
		if (!res)
		{
			return failStep("purge_process_daily", res.message);
		}

		// 4. Purge orphaned closed processes (preserve closed parents still referenced by retained children)
		constexpr auto PurgeOrphanSql = R"sql(
			DELETE FROM processes
			WHERE end_time IS NOT NULL
			  AND NOT EXISTS (
			      SELECT 1 FROM flows
			      WHERE flows.process_id = processes.process_id
			  )
			  AND NOT EXISTS (
			      SELECT 1 FROM processes AS child
			      WHERE child.parent_pid = processes.pid
			        AND child.parent_start_time = processes.start_time
			  );
		)sql";
		res = m_db.Execute(PurgeOrphanSql);
		if (!res)
		{
			return failStep("purge_orphan_processes", res.message);
		}

		// 5. Roll up interface bandwidth
		res = m_interfaceBandwidthRepository.RollUpDaily(yesterdayStart);
		if (!res)
		{
			return failStep("rollup_iface_daily_yesterday", res.message);
		}
		if (config.hourlyRetentionDays >= 1)
		{
			res = m_interfaceBandwidthRepository.RollUpDaily(todayStart);
			if (!res)
			{
				return failStep("rollup_iface_daily_today", res.message);
			}
		}

		// 6. Purge interface bandwidth data
		res = m_interfaceBandwidthRepository.PurgeHourlyBefore(hourlyCutoff);
		if (!res)
		{
			return failStep("purge_iface_hourly", res.message);
		}

		res = m_interfaceBandwidthRepository.PurgeDailyBefore(dailyCutoff);
		if (!res)
		{
			return failStep("purge_iface_daily", res.message);
		}

		res = m_db.Commit();
		if (!res)
		{
			return failStep("commit", res.message);
		}

		LOG_INFO("[storage] Retention policy executed retention_hours={} hourly_days={} daily_days={}",
			config.retentionHours, config.hourlyRetentionDays, config.dailyRetentionDays);
		return true;
	}

	bool PersistenceService::WaitForCompletion(Milliseconds timeout)
	{
		std::unique_lock lock(m_completionMutex);
		return m_completionCv.wait_for(lock, timeout, [this]() { return m_workerDone; });
	}

	PersistenceMetrics PersistenceService::GetMetrics() const
	{
		return PersistenceMetrics{
			m_queue.GetMetrics(),
			Health(),
			m_batchesCommitted.load(std::memory_order_relaxed),
			m_rawEventsInBatches.load(std::memory_order_relaxed),
			m_coalescedEventsPersisted.load(std::memory_order_relaxed),
			m_batchRetries.load(std::memory_order_relaxed),
			m_retentionRuns.load(std::memory_order_relaxed),
			m_retentionFailures.load(std::memory_order_relaxed)
		};
	}

	void PersistenceService::OnOrderedEvent(const processing::SequencedEvent& event)
	{
		if (m_health.load(std::memory_order_acquire) == PersistenceHealth::UNHEALTHY)
		{
			return; // Never enqueue post-gap events
		}

		auto pushRes = m_queue.TryPush(event);
		if (pushRes == QueuePushResult::FULL)
		{
			uint64_t ceiling = (event.seq > 0) ? (event.seq - 1) : 0;
			TransitionToUnhealthy(ceiling, "persistence queue full");
		}
	}
	
	DatabaseResult PersistenceService::AccumulateBandwidth(int64_t processId, const flow::FlowSnapshot& snapshot, const flow::FlowStatistics& delta)
	{
		if (delta.uploadBytes == 0 && delta.downloadBytes == 0)
		{
			return DatabaseResult::Ok();
		}

		auto now = ToUnixMilliseconds(snapshot.lastSeen);
		int64_t hourStart = (now / 3600000) * 3600000;
		int64_t dayStart = (now / 86400000) * 86400000;

		auto res = m_bandwidthRepository.AccumulateHourly(
			processId, hourStart, delta.uploadBytes, delta.downloadBytes, 1);
		if (!res)
		{
			LOG_WARN("[storage] Failed to accumulate process bandwidth granularity=hourly process_id={} error='{}'",
				processId, res.message);
			return res;
		}

		res = m_bandwidthRepository.AccumulateDaily(
			processId, dayStart, delta.uploadBytes, delta.downloadBytes, 1);
		if (!res)
		{
			LOG_WARN("[storage] Failed to accumulate process bandwidth granularity=daily process_id={} error='{}'",
				processId, res.message);
		}
		return res;
	}

	void PersistenceService::TransitionToUnhealthy(uint64_t ceilingSeq, const char* reason)
	{
		bool shouldNotify = false;
		{
			std::lock_guard lock(m_stateMutex);
			uint64_t prevCeiling = m_watermarkCeilingSeq.load(std::memory_order_relaxed);
			if (ceilingSeq < prevCeiling)
			{
				m_watermarkCeilingSeq.store(ceilingSeq, std::memory_order_release);
			}
			if (m_health.load(std::memory_order_relaxed) != PersistenceHealth::UNHEALTHY)
			{
				m_health.store(PersistenceHealth::UNHEALTHY, std::memory_order_release);
				shouldNotify = true;
			}
		}
		if (shouldNotify)
		{
			LOG_CRITICAL("[storage] Persistence entered UNHEALTHY state reason='{}' ceiling_seq={}",
				reason, m_watermarkCeilingSeq.load(std::memory_order_acquire));
			if (m_onUnhealthy)
			{
				// Must ONLY perform non-blocking notification (e.g., write to eventfd)
				m_onUnhealthy();
			}
		}
	}

	bool PersistenceService::BuildBatch()
	{
		m_batchBuffer.clear();
		auto first = m_queue.Pop();
		if (!first.has_value())
		{
			return false;
		}
		m_batchBuffer.push_back(std::move(*first));

		auto deadline = Steady_Clock::now() + Config::Get().persistenceBatchDelay;
		while (m_batchBuffer.size() < Config::Get().persistenceBatchSize)
		{
			if (auto ev = m_queue.TryPop())
			{
				m_batchBuffer.push_back(std::move(*ev));
				continue;
			}
			auto now = Steady_Clock::now();
			if (now >= deadline) break;
			auto popped = m_queue.PopFor(std::chrono::duration_cast<Milliseconds>(deadline - now));
			if (!popped.has_value()) break; // Timeout or shutdown+empty: flush batch collected so far
			m_batchBuffer.push_back(std::move(*popped));
		}
		return true;
	}

	void PersistenceService::Optimize()
	{
		// Record raw batch size and highest original sequence BEFORE coalescing
		m_currentBatchRawEvents = m_batchBuffer.size();
		m_batchHighestSeq = 0;
		for (const auto& seqEvent : m_batchBuffer)
		{
			m_batchHighestSeq = std::max(m_batchHighestSeq, seqEvent.seq);
		}

		// optimization
		std::unordered_map<flow::FlowKey, FlowBatchEntry> flowMap;

		std::vector<processing::SequencedEvent> optimized;
		optimized.reserve(m_batchBuffer.size());

		for (auto& seqEvent : m_batchBuffer)
		{
			std::visit(
				[&](const auto& e) {
					using T = std::decay_t<decltype(e)>;
					if constexpr (std::is_same_v<T, processing::FlowUpdatedEvent>)
					{
						auto it = flowMap.find(e.flowSnapshot.key);

						if (it == flowMap.end())
						{
							flowMap.emplace(e.flowSnapshot.key, FlowBatchEntry{ optimized.size(), FlowBatchState::UPDATED });
							optimized.push_back(seqEvent);
						}
						else
						{
							auto& entry = it->second;
							if (entry.state == FlowBatchState::CREATED)
							{
								auto& created = std::get<processing::FlowCreatedEvent>(optimized[entry.index].event);
								created.flowSnapshot = e.flowSnapshot;
							}
							else
							{
								optimized[entry.index] = seqEvent;
							}
						}
					}
					else if constexpr (std::is_same_v<T, processing::FlowCreatedEvent>)
					{
						flowMap.emplace(e.flowSnapshot.key, FlowBatchEntry{ optimized.size(), FlowBatchState::CREATED });
						optimized.push_back(seqEvent);

					}
					else if constexpr (std::is_same_v<T, processing::FlowClosedEvent>)
					{
						auto it = flowMap.find(e.flowSnapshot.key);
						if (it == flowMap.end())
						{
							flowMap.emplace(e.flowSnapshot.key, FlowBatchEntry{ optimized.size(), FlowBatchState::CLOSED });
							optimized.push_back(seqEvent);
						}
						else
						{
							auto& entry = it->second;
							if (entry.state == FlowBatchState::CREATED)
							{
								optimized.push_back(seqEvent);
								entry.index = optimized.size() - 1;
								entry.state = FlowBatchState::CLOSED;
							}
							else
							{
								optimized[entry.index] = seqEvent;
								entry.state = FlowBatchState::CLOSED;
							}
						}
					}
					else if constexpr (std::is_same_v<T, processing::ProcessDiscoveredEvent>)
					{
						optimized.push_back(seqEvent);
					}
					else if constexpr (std::is_same_v<T, processing::ProcessClosedEvent>)
					{
						optimized.push_back(seqEvent);
					}
					else
					{
						LOG_ERROR("[storage] Dropped unknown domain event variant seq={}", seqEvent.seq);
					}
				},
				seqEvent.event
			);
		}
		LOG_DEBUG("[storage] Coalesced persistence batch raw_count={} coalesced_count={} highest_seq={}",
			m_currentBatchRawEvents, optimized.size(), m_batchHighestSeq);

		m_batchBuffer.swap(optimized);
	}

	DatabaseResult PersistenceService::PersistBatch()
	{
		if (m_batchBuffer.empty())
		{
			return DatabaseResult::Ok();
		}

		std::lock_guard dbLock(m_dbMutex);

		// Enforce UNHEALTHY watermark ceiling on ALL paths (including shutdown RETRY_SAME_BATCH flush)
		if (m_batchHighestSeq > m_watermarkCeilingSeq.load(std::memory_order_acquire))
		{
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED, DatabaseError::UNKNOWN,
				"Refusing batch exceeding UNHEALTHY watermark ceiling");
		}

		auto res = m_db.BeginTransaction();
		if (!res)
		{
			return res;
		}

		BatchOverlay overlay;
		for (const auto& seqEvent : m_batchBuffer)
		{
			std::visit([this, &overlay, &res](const auto& e)
				{
					res = Persist(overlay, e);
				},
				seqEvent.event);
			if (!res)
			{
				m_db.Rollback();
				return res;
			}
		}

		if (m_batchHighestSeq > m_watermarkCeilingSeq.load(std::memory_order_acquire))
		{
			m_db.Rollback();
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED, DatabaseError::UNKNOWN,
				"Watermark ceiling lowered before commit");
		}

		if (m_batchHighestSeq > 0)
		{
			res = m_appStateRepository.Set("committed_watermark", std::to_string(m_batchHighestSeq));
			if (!res)
			{
				m_db.Rollback();
				return res;
			}
		}

		res = m_db.Commit();
		if (!res)
		{
			m_db.Rollback();
			return res;
		}

		// ONLY update in-memory caches after durable SQLite commit succeeds
		ApplyOverlay(overlay);
		m_batchesCommitted.fetch_add(1, std::memory_order_relaxed);
		m_rawEventsInBatches.fetch_add(m_currentBatchRawEvents, std::memory_order_relaxed);
		m_coalescedEventsPersisted.fetch_add(m_batchBuffer.size(), std::memory_order_relaxed);
		return DatabaseResult::Ok();
	}

	void PersistenceService::ApplyOverlay(const BatchOverlay& overlay)
	{
		for (const auto& [key, val] : overlay.statsChanges)
		{
			if (val.has_value())
			{
				m_lastPersistedStats[key] = *val;
			}
			else
			{
				m_lastPersistedStats.erase(key);
			}
		}

		for (const auto& [flowId, procId] : overlay.flowProcessChanges)
		{
			if (procId.has_value())
			{
				m_flowProcessIdMap[flowId] = *procId;
			}
			else
			{
				m_flowProcessIdMap.erase(flowId);
			}
		}

		for (const auto& [procKey, procId] : overlay.processIdChanges)
		{
			if (procId.has_value())
			{
				m_processIdCache[procKey] = *procId;
			}
			else
			{
				m_processIdCache.erase(procKey);
			}
		}

		for (const auto& [pid, procId] : overlay.pidFallbackChanges)
		{
			if (procId.has_value())
			{
				m_pidFallbackCache[pid] = *procId;
			}
			else
			{
				m_pidFallbackCache.erase(pid);
			}
		}
	}

	int64_t PersistenceService::ResolveProcessId(BatchOverlay& overlay, const process::ProcessInfo& process)
	{
		ProcessIdentityKey key{ process.pid, process.start_time };
		if (auto ovIt = overlay.processIdChanges.find(key); ovIt != overlay.processIdChanges.end())
		{
			if (ovIt->second.has_value())
			{
				return *ovIt->second;
			}
		}
		else if (auto it = m_processIdCache.find(key); it != m_processIdCache.end())
		{
			return it->second;
		}

		auto result = m_processRepository.GetProcessId(process.pid, process.start_time);
		if (result.HasValue())
		{
			overlay.processIdChanges[key] = result.Value();
			return result.Value();
		}

		LOG_ERROR("[storage] Failed to resolve process_id in DB pid={} start_time={} error='{}'",
			process.pid, process.start_time, result.Error().message);
		return -1;
	}

	int64_t PersistenceService::ResolveProcessIdForFlow(const BatchOverlay& overlay, uint64_t flowId, uint32_t pid) const
	{
		if (auto ovFlowIt = overlay.flowProcessChanges.find(flowId); ovFlowIt != overlay.flowProcessChanges.end())
		{
			if (ovFlowIt->second.has_value())
			{
				return *ovFlowIt->second;
			}
		}
		else if (auto flowIt = m_flowProcessIdMap.find(flowId); flowIt != m_flowProcessIdMap.end())
		{
			return flowIt->second;
		}

		if (auto ovPidIt = overlay.pidFallbackChanges.find(pid); ovPidIt != overlay.pidFallbackChanges.end())
		{
			if (ovPidIt->second.has_value())
			{
				return *ovPidIt->second;
			}
			LOG_WARN("[storage] process_id tombstoned in batch overlay pid={} flow_id={}", pid, flowId);
			return -1;
		}

		if (auto pidIt = m_pidFallbackCache.find(pid); pidIt != m_pidFallbackCache.end())
		{
			return pidIt->second;
		}

		LOG_WARN("[storage] process_id cache miss for flow pid={} flow_id={}", pid, flowId);
		return -1;
	}

	flow::FlowStatistics PersistenceService::LookupLastStats(const BatchOverlay& overlay, const flow::FlowKey& key) const
	{
		if (auto ovIt = overlay.statsChanges.find(key); ovIt != overlay.statsChanges.end())
		{
			return ovIt->second.value_or(flow::FlowStatistics{});
		}
		if (auto it = m_lastPersistedStats.find(key); it != m_lastPersistedStats.end())
		{
			return it->second;
		}
		return flow::FlowStatistics{};
	}

	DatabaseResult PersistenceService::Persist(BatchOverlay& overlay, const processing::FlowCreatedEvent& event)
	{
		auto res = m_processRepository.Upsert(event.process);
		if (!res)
		{
			return res;
		}

		int64_t processId = ResolveProcessId(overlay, event.process);
		if (processId == -1)
		{
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED, DatabaseError::UNKNOWN,
				"Failed to resolve process_id");
		}

		auto hostname = ResolveHostname(event.flowSnapshot.key.destination.address);
		auto interfaceName = ResolveInterfaceName(event.flowSnapshot);

		res = m_flowRepository.Upsert(event.flowSnapshot, processId, hostname, interfaceName);
		if (!res)
		{
			return res;
		}

		const auto& stats = event.flowSnapshot.statistics;
		res = AccumulateBandwidth(processId, event.flowSnapshot, stats);
		if (!res)
		{
			return res;
		}

		if (interfaceName.has_value())
		{
			res = AccumulateInterfaceBandwidth(*interfaceName, event.flowSnapshot, stats);
			if (!res)
			{
				return res;
			}
		}

		overlay.flowProcessChanges[event.flowSnapshot.flow_id] = processId;
		overlay.pidFallbackChanges[event.process.pid] = processId;
		overlay.statsChanges[event.flowSnapshot.key] = stats;
		return DatabaseResult::Ok();
	}

	DatabaseResult PersistenceService::Persist(BatchOverlay& overlay, const processing::FlowUpdatedEvent& event)
	{
		int64_t processId = ResolveProcessIdForFlow(overlay, event.flowSnapshot.flow_id, event.flowSnapshot.pid);
		if (processId == -1)
		{
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED, DatabaseError::UNKNOWN,
				"process_id not found in cache for flow update");
		}

		auto hostname = ResolveHostname(event.flowSnapshot.key.destination.address);
		auto interfaceName = ResolveInterfaceName(event.flowSnapshot);

		auto res = m_flowRepository.Upsert(event.flowSnapshot, processId, hostname, interfaceName);
		if (!res)
		{
			return res;
		}

		const auto& stats = event.flowSnapshot.statistics;
		const auto prev = LookupLastStats(overlay, event.flowSnapshot.key);
		flow::FlowStatistics delta{};
		delta.uploadBytes = (stats.uploadBytes >= prev.uploadBytes) ? (stats.uploadBytes - prev.uploadBytes) : 0;
		delta.downloadBytes = (stats.downloadBytes >= prev.downloadBytes) ? (stats.downloadBytes - prev.downloadBytes) : 0;
		delta.uploadPackets = (stats.uploadPackets >= prev.uploadPackets) ? (stats.uploadPackets - prev.uploadPackets) : 0;
		delta.downloadPackets = (stats.downloadPackets >= prev.downloadPackets) ? (stats.downloadPackets - prev.downloadPackets) : 0;

		res = AccumulateBandwidth(processId, event.flowSnapshot, delta);
		if (!res)
		{
			return res;
		}

		if (interfaceName.has_value())
		{
			res = AccumulateInterfaceBandwidth(*interfaceName, event.flowSnapshot, delta);
			if (!res)
			{
				return res;
			}
		}

		overlay.statsChanges[event.flowSnapshot.key] = stats;
		return DatabaseResult::Ok();
	}

	DatabaseResult PersistenceService::Persist(BatchOverlay& overlay, const processing::FlowClosedEvent& event)
	{
		int64_t processId = ResolveProcessIdForFlow(overlay, event.flowSnapshot.flow_id, event.flowSnapshot.pid);
		if (processId == -1)
		{
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED, DatabaseError::UNKNOWN,
				"process_id not found in cache for flow close");
		}

		auto hostname = ResolveHostname(event.flowSnapshot.key.destination.address);
		auto interfaceName = ResolveInterfaceName(event.flowSnapshot);

		auto res = m_flowRepository.Upsert(event.flowSnapshot, processId, hostname, interfaceName);
		if (!res)
		{
			return res;
		}

		const auto& stats = event.flowSnapshot.statistics;
		const auto prev = LookupLastStats(overlay, event.flowSnapshot.key);
		flow::FlowStatistics delta{};
		delta.uploadBytes = (stats.uploadBytes >= prev.uploadBytes) ? (stats.uploadBytes - prev.uploadBytes) : 0;
		delta.downloadBytes = (stats.downloadBytes >= prev.downloadBytes) ? (stats.downloadBytes - prev.downloadBytes) : 0;
		delta.uploadPackets = (stats.uploadPackets >= prev.uploadPackets) ? (stats.uploadPackets - prev.uploadPackets) : 0;
		delta.downloadPackets = (stats.downloadPackets >= prev.downloadPackets) ? (stats.downloadPackets - prev.downloadPackets) : 0;

		res = AccumulateBandwidth(processId, event.flowSnapshot, delta);
		if (!res)
		{
			return res;
		}

		if (interfaceName.has_value())
		{
			res = AccumulateInterfaceBandwidth(*interfaceName, event.flowSnapshot, delta);
			if (!res)
			{
				return res;
			}
		}

		overlay.statsChanges[event.flowSnapshot.key] = std::nullopt;
		overlay.flowProcessChanges[event.flowSnapshot.flow_id] = std::nullopt;
		return DatabaseResult::Ok();
	}

	DatabaseResult PersistenceService::Persist(BatchOverlay& overlay, const processing::ProcessDiscoveredEvent& event)
	{
		auto res = m_processRepository.Upsert(event.processInfo);
		if (!res)
		{
			return res;
		}

		int64_t processId = ResolveProcessId(overlay, event.processInfo);
		if (processId == -1)
		{
			return DatabaseResult::Failure(
				DatabaseStatus::FAILED, DatabaseError::UNKNOWN,
				"Failed to resolve process_id for discovered process");
		}

		overlay.pidFallbackChanges[event.processInfo.pid] = processId;
		return DatabaseResult::Ok();
	}

	DatabaseResult PersistenceService::Persist(BatchOverlay& overlay, const processing::ProcessClosedEvent& event)
	{
		auto res = m_processRepository.Upsert(event.processInfo);
		if (!res)
		{
			return res;
		}

		overlay.processIdChanges[ProcessIdentityKey{ event.processInfo.pid, event.processInfo.start_time }] = std::nullopt;
		overlay.pidFallbackChanges[event.processInfo.pid] = std::nullopt;
		return DatabaseResult::Ok();
	}

	std::optional<std::string> PersistenceService::ResolveHostname(const flow::IPAddress& ip)
	{
		auto hostname = m_dnsCache.Lookup(ip);

		if (!hostname.has_value())
		{
			m_rdnsResolver.Enqueue(ip);
			return std::nullopt;
		}

		if (hostname->empty())
		{
			return std::nullopt;
		}

		return hostname;
	}

	DatabaseResult PersistenceService::AccumulateInterfaceBandwidth(const std::string& interfaceName, const flow::FlowSnapshot& snapshot, const flow::FlowStatistics& delta)
	{
		if (delta.uploadBytes == 0 && delta.downloadBytes == 0)
		{
			return DatabaseResult::Ok();
		}

		auto now = ToUnixMilliseconds(snapshot.lastSeen);
		int64_t hourStart = (now / 3600000) * 3600000;
		int64_t dayStart = (now / 86400000) * 86400000;

		auto res = m_interfaceBandwidthRepository.AccumulateHourly(
			interfaceName, hourStart,
			delta.uploadBytes, delta.downloadBytes,
			delta.uploadPackets, delta.downloadPackets);
		if (!res)
		{
			LOG_WARN("[storage] Failed to accumulate interface bandwidth granularity=hourly iface='{}' error='{}'",
				interfaceName, res.message);
			return res;
		}

		res = m_interfaceBandwidthRepository.AccumulateDaily(
			interfaceName, dayStart,
			delta.uploadBytes, delta.downloadBytes,
			delta.uploadPackets, delta.downloadPackets);
		if (!res)
		{
			LOG_WARN("[storage] Failed to accumulate interface bandwidth granularity=daily iface='{}' error='{}'",
				interfaceName, res.message);
		}
		return res;
	}

	std::optional<std::string> netscope::storage::PersistenceService::ResolveInterfaceName(const flow::FlowSnapshot& snapshot)
	{
		uint32_t ifindex = snapshot.ifindex;

		if (ifindex == 0 && !snapshot.routeResolutionAttempted)
		{
			ifindex = m_interfaceResolver.ResolveRoute(snapshot.source.address, snapshot.destination.address);
		}

		if (ifindex == 0)
		{
			return std::nullopt;
		}

		auto name = m_interfaceResolver.Resolve(ifindex);
		if (name == "unknown")
		{
			return std::nullopt;
		}

		return name;
	}
}