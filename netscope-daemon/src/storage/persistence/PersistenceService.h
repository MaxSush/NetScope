#pragma once
#include <database/IDatabase.h>
#include <repository/ProcessRepository.h>
#include <repository/FlowRepository.h>
#include <repository/BandwidthRepository.h>
#include <repository/AppStateRepository.h>
#include <event/BoundedEventQueue.h>
#include <cache/DnsCache.h>
#include <resolver/RdnsResolver.h>
#include <repository/InterfaceBandwidthRepository.h>
#include <net/InterfaceResolver.h>

#include <FlowHash.h>
#include <hash/HashUtils.h>

#include <event/IOrderedEventSubscriber.h>
#include <activity/DomainEvent.h>

#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace netscope::storage
{
	using PersistenceEvent = processing::SequencedEvent;

	enum class PersistenceHealth
	{
		HEALTHY,
		RETRYING_DB_ERROR,
		UNHEALTHY
	};

	struct PersistenceMetrics
	{
		QueueMetrics queue{};
		PersistenceHealth health = PersistenceHealth::HEALTHY;
		uint64_t batchesCommitted = 0;
		uint64_t rawEventsInBatches = 0;
		uint64_t coalescedEventsPersisted = 0;
		uint64_t batchRetries = 0;
		uint64_t retentionRuns = 0;
		uint64_t retentionFailures = 0;
	};

	struct ProcessIdentityKey
	{
		uint32_t pid = 0;
		uint64_t startTime = 0;

		bool operator==(const ProcessIdentityKey& other) const
		{
			return pid == other.pid && startTime == other.startTime;
		}
	};

	struct ProcessIdentityKeyHash
	{
		size_t operator()(const ProcessIdentityKey& k) const
		{
			size_t seed = 0;
			netscope::HashCombine(seed, k.pid);
			netscope::HashCombine(seed, k.startTime);
			return seed;
		}
	};

	class PersistenceService : public core::IOrderedEventSubscriber
	{
	public:
		explicit PersistenceService(IDatabase& database, const hostname::DnsCache& dnsCache,
			hostname::RdnsResolver& rdnsResolver, std::function<void()> onUnhealthy = {});

		// Single state-machine step (returns false when stopped and drained or permanently unhealthy)
		bool Run();

		// Full worker loop used by NetscopeApplication; signals completion CV on exit
		void RunLoop();

		void Stop();
		void RunRetention();

		bool WaitForCompletion(Milliseconds timeout);
		PersistenceHealth Health() const { return m_health.load(std::memory_order_acquire); }
		uint64_t WatermarkCeilingSeq() const { return m_watermarkCeilingSeq.load(std::memory_order_acquire); }
		PersistenceMetrics GetMetrics() const;

		// IOrderedEventSubscriber — non-blocking under coordinator's m_publishMutex
		void OnOrderedEvent(const processing::SequencedEvent& event) override;

	private:
		enum class FlowBatchState { CREATED, UPDATED, CLOSED };
		struct FlowBatchEntry
		{
			std::size_t index;
			FlowBatchState state;
		};

		enum class BatchLoopState
		{
			WAITING_FOR_EVENTS,
			RETRY_SAME_BATCH
		};

		// Per-batch overlay applied ONLY after m_db.Commit() succeeds (rollback-safe)
		struct BatchOverlay
		{
			std::unordered_map<flow::FlowKey, std::optional<flow::FlowStatistics>> statsChanges;
			std::unordered_map<uint64_t, std::optional<int64_t>> flowProcessChanges;
			std::unordered_map<ProcessIdentityKey, std::optional<int64_t>, ProcessIdentityKeyHash> processIdChanges;
			std::unordered_map<uint32_t, std::optional<int64_t>> pidFallbackChanges;
		};

		IDatabase& m_db;
		BoundedEventQueue<PersistenceEvent> m_queue;

		ProcessRepository m_processRepository;
		FlowRepository m_flowRepository;
		BandwidthRepository m_bandwidthRepository;
		AppStateRepository m_appStateRepository;

		std::unordered_map<flow::FlowKey, flow::FlowStatistics> m_lastPersistedStats;
		std::unordered_map<uint64_t, int64_t> m_flowProcessIdMap;
		std::unordered_map<ProcessIdentityKey, int64_t, ProcessIdentityKeyHash> m_processIdCache;
		std::unordered_map<uint32_t, int64_t> m_pidFallbackCache;

		std::vector<PersistenceEvent> m_batchBuffer;
		size_t m_currentBatchRawEvents = 0;
		uint64_t m_batchHighestSeq = 0;
		BatchLoopState m_loopState = BatchLoopState::WAITING_FOR_EVENTS;

		const hostname::DnsCache& m_dnsCache;
		hostname::RdnsResolver& m_rdnsResolver;

		InterfaceBandwidthRepository m_interfaceBandwidthRepository;
		flow::InterfaceResolver m_interfaceResolver;

		std::function<void()> m_onUnhealthy;

		mutable std::mutex m_stateMutex;
		std::atomic<PersistenceHealth> m_health{ PersistenceHealth::HEALTHY };
		std::atomic<uint64_t> m_watermarkCeilingSeq{ UINT64_MAX };
		Steady_TimePoint m_retryStartedAt{};
		bool m_hasRetryStart = false;

		std::mutex m_retryMutex;
		std::condition_variable m_retryCv;
		std::atomic<bool> m_stopRequested{ false };

		std::mutex m_dbMutex;

		std::mutex m_completionMutex;
		std::condition_variable m_completionCv;
		bool m_workerDone = false;

		std::atomic<uint64_t> m_batchesCommitted{ 0 };
		std::atomic<uint64_t> m_rawEventsInBatches{ 0 };
		std::atomic<uint64_t> m_coalescedEventsPersisted{ 0 };
		std::atomic<uint64_t> m_batchRetries{ 0 };
		std::atomic<uint64_t> m_retentionRuns{ 0 };
		std::atomic<uint64_t> m_retentionFailures{ 0 };

	private:
		bool ExecuteRetentionTransaction();
		void TransitionToUnhealthy(uint64_t ceilingSeq, const char* reason);
		bool BuildBatch();
		void Optimize();
		DatabaseResult PersistBatch();
		void ApplyOverlay(const BatchOverlay& overlay);

		int64_t ResolveProcessId(BatchOverlay& overlay, const process::ProcessInfo& process);
		int64_t ResolveProcessIdForFlow(const BatchOverlay& overlay, uint64_t flowId, uint32_t pid) const;
		flow::FlowStatistics LookupLastStats(const BatchOverlay& overlay, const flow::FlowKey& key) const;

		DatabaseResult AccumulateBandwidth(int64_t processId, const flow::FlowSnapshot& snapshot, const flow::FlowStatistics& delta);
		DatabaseResult AccumulateInterfaceBandwidth(const std::string& interfaceName, const flow::FlowSnapshot& snapshot, const flow::FlowStatistics& delta);

		DatabaseResult Persist(BatchOverlay& overlay, const processing::FlowCreatedEvent& event);
		DatabaseResult Persist(BatchOverlay& overlay, const processing::FlowUpdatedEvent& event);
		DatabaseResult Persist(BatchOverlay& overlay, const processing::FlowClosedEvent& event);
		DatabaseResult Persist(BatchOverlay& overlay, const processing::ProcessDiscoveredEvent& event);
		DatabaseResult Persist(BatchOverlay& overlay, const processing::ProcessClosedEvent& event);

		std::optional<std::string> ResolveHostname(const flow::IPAddress& ip);
		std::optional<std::string> ResolveInterfaceName(const flow::FlowSnapshot& snapshot);
	};
}