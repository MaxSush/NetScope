#pragma once

#include <event/IOrderedEventSubscriber.h>
#include <event/BoundedEventQueue.h>
#include <activity/DomainEvent.h>
#include <connection/ReplayBuffer.h>
#include <connection/ClientConnection.h>
#include <mapper/IpcMapper.h>
#include <model/FlowSnapshot.h>
#include <model/ProcessInfo.h>
#include <query/ITelemetryQueryProvider.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

namespace netscope::ipc
{
	struct PeerCredentials
	{
		uint32_t uid = 0;
		uint32_t pid = 0;
		bool isAdmin = false;
	};

	struct IpcServerMetrics
	{
		QueueMetrics queue{};
		uint32_t activeClients = 0;
		uint64_t totalEventsProcessed = 0;
		uint64_t queueOverflows = 0;
		uint64_t slowClientDisconnects = 0;
	};

	using LiveFlowsSnapshotFn = std::function<std::vector<flow::FlowSnapshot>()>;
	using PeerCredResolverFn = std::function<std::optional<PeerCredentials>(int clientFd)>;

	class IpcStreamServer : public core::IOrderedEventSubscriber
	{
	public:
		static constexpr size_t MAX_CLIENTS = 64;
		static constexpr size_t MAX_CLIENTS_PER_UID = 16;
		static constexpr size_t MAX_RPC_QUEUE_DEPTH = 32;
		static constexpr uint32_t MAX_RPC_PER_SECOND = 10;

		IpcStreamServer(
			const hostname::DnsCache& dnsCache,
			std::string socketPath,
			uint64_t instanceId,
			uint32_t daemonPid,
			size_t queueCapacity = 16384,
			query::ITelemetryQueryProvider* queryProvider = nullptr,
			LiveFlowsSnapshotFn liveFlowsFn = {},
			PeerCredResolverFn peerCredFn = {});

		~IpcStreamServer();

		// Pre-seeds surviving process identities from startup recovery before Run().
		void SeedProcessIdentities(const std::vector<process::ProcessInfo>& processes);

		// Inherited via IOrderedEventSubscriber --> called from coordinator thread
		void OnOrderedEvent(const processing::SequencedEvent& event) override;

		void Run();
		void Stop();

		uint64_t CurrentSeq() const;
		void SetActiveFlowCount(uint32_t count);
		uint32_t GetClientCount() const;
		IpcServerMetrics GetMetrics() const;

	private:
		struct ProcessIdKey
		{
			uint32_t pid = 0;
			uint64_t startTime = 0;

			bool operator==(const ProcessIdKey& other) const
			{
				return pid == other.pid && startTime == other.startTime;
			}
		};

		struct ProcessIdKeyHash
		{
			size_t operator()(const ProcessIdKey& k) const;
		};

		struct TrackedFlowState
		{
			uint64_t processStartTime = 0;
			std::optional<uint32_t> uid;
			bool isClosed = false;
		};

		struct RpcJob
		{
			enum class Type { SNAPSHOT, HISTORY };

			Type type{ Type::SNAPSHOT };
			uint64_t connectionId = 0;
			int fd = -1;
			uint32_t uid = 0;
			bool isAdmin = false;
			uint64_t requestId = 0;
			query::HistoryQuery historyQuery{};
		};

		struct RpcCompletion
		{
			uint64_t connectionId = 0;
			int fd = -1;
			std::vector<std::vector<uint8_t>> frames;
		};

		std::string m_socketPath;
		uint64_t m_instanceId;
		uint32_t m_daemonPid;
		uint64_t m_startTimeMs;

		BoundedEventQueue<processing::SequencedEvent> m_eventQueue;
		std::atomic<uint64_t> m_currentSeq{ 0 };
		std::atomic<bool> m_overflowFlag{ false };
		std::atomic<bool> m_wakeupPending{ false };
		std::atomic<uint32_t> m_activeFlowCount{ 0 };
		std::atomic<uint32_t> m_clientCount{ 0 };
		std::atomic<uint64_t> m_totalEventsProcessed{ 0 };
		std::atomic<uint64_t> m_queueOverflows{ 0 };
		std::atomic<uint64_t> m_slowClientDisconnects{ 0 };

		IpcMapper m_mapper;
		ReplayBuffer m_replayBuffer;
		uint64_t m_processedSeq{ 0 };
		int m_listenFd = -1;
		int m_epollFd = -1;
		int m_shutdownPipe[2] = { -1, -1 };
		int m_wakeupFd = -1;
		uint64_t m_nextConnectionId{ 0 };
		std::unordered_map<int, ClientConnection> m_clients;
		std::atomic<bool> m_shutdown{ false };

		int64_t m_lastHeartbeatMs = 0;

		query::ITelemetryQueryProvider* m_queryProvider = nullptr;
		LiveFlowsSnapshotFn m_liveFlowsFn;
		PeerCredResolverFn m_peerCredFn;

		// Single-thread IPC ownership state (only accessed on Run() thread after SeedProcessIdentities).
		std::unordered_map<ProcessIdKey, std::optional<uint32_t>, ProcessIdKeyHash> m_processUidMap;
		std::deque<ProcessIdKey> m_processOrder;
		std::unordered_map<uint64_t, TrackedFlowState> m_flowStates;
		std::deque<uint64_t> m_closedFlowOrder;
		std::unordered_map<uint32_t, uint32_t> m_activeFlowsByUid;

		// Dedicated bounded RPC worker thread so SQLite disk reads never stall live IPC fan-out.
		std::thread m_rpcThread;
		std::mutex m_rpcJobMutex;
		std::condition_variable m_rpcJobCv;
		std::deque<RpcJob> m_rpcJobQueue;
		bool m_rpcWorkerStop{ false };

		std::mutex m_rpcCompletionMutex;
		std::deque<RpcCompletion> m_completedRpcs;

		bool SetupListenSocket();
		void CleanUp();

		void AcceptNewClient();
		void DisconnectClient(int fd, const char* reason, bool countSlowDisconnect = false);
		void DisconnectAllClients(uint8_t resyncReason);

		void HandleClientRead(int fd);
		void HandleClientWrite(int fd);
		void HandleClientHello(int fd, const uint8_t* payload, size_t len);
		void HandleSnapshotRequest(int fd, const uint8_t* payload, size_t len);
		void HandleHistoryRequest(int fd, const uint8_t* payload, size_t len);
		bool CheckRpcEligibility(ClientConnection& client, uint64_t requestId);
		void EnqueueRpcJob(RpcJob job);

		void StartRpcWorker();
		void StopRpcWorker();
		void RpcWorkerLoop();
		void ProcessCompletedRpcs();
		void WakeEpollLoop();

		void ProcessQueuedEvents();
		SerializedFrame BuildTrackedFrame(const processing::SequencedEvent& event);
		void RecordProcessIdentity(const process::ProcessInfo& info);
		bool IsParentVisibleToSameUid(const process::ProcessInfo& info) const;
		void RebuildFlowStateFromSnapshot();
		uint32_t GetActiveFlowCountForUid(uint32_t uid) const;
		static bool IsEventVisibleToClient(const ClientConnection& client, std::optional<uint32_t> eventUid);

		void SendHeartbeats();

		bool WriteToClient(int fd, const uint8_t* data, size_t len);
		bool WriteToClient(int fd, const std::vector<uint8_t>& data);
		void FlushPendingWrites(int fd);
		void FlushRpcChunks(int fd);
		void UpdateEpollOut(int fd, bool enable);

		static std::optional<PeerCredentials> ResolveSocketPeerCredentials(int clientFd);
		static int64_t NowMs();
	};
}
