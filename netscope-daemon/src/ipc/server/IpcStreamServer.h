#pragma once

#include <event/IOrderedEventSubscriber.h>
#include <event/BoundedEventQueue.h>
#include <activity/DomainEvent.h>
#include <connection/ReplayBuffer.h>
#include <connection/ClientConnection.h>
#include <mapper/IpcMapper.h>

#include <string>
#include <cstdint>
#include <unordered_map>
#include <atomic>

namespace netscope::ipc
{
	class IpcStreamServer : public core::IOrderedEventSubscriber
	{
	public:
		IpcStreamServer(const hostname::DnsCache& dnsCache, std::string socketPath, uint64_t instanceId, uint32_t daemonPid, size_t queueCapacity = 16384);

		~IpcStreamServer();

		// Inherited via IOrderedEventSubscriber --> called from coordinator thread
		void OnOrderedEvent(const processing::SequencedEvent& event) override;

		void Run();
		void Stop();

		uint64_t CurrentSeq() const;
		void SetActiveFlowCount(uint32_t count);
		uint32_t GetClientCount() const;

	private:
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

		IpcMapper m_mapper;
		ReplayBuffer m_replayBuffer;
		uint64_t m_processedSeq{ 0 };
		int m_listenFd = -1;
		int m_epollFd = -1;
		int m_shutdownPipe[2] = { -1,-1 };
		int m_wakeupFd = -1;
		std::unordered_map<int, ClientConnection> m_clients;
		std::atomic<bool> m_shutdown{ false };

		int64_t m_lastHeartbeatMs = 0;

		bool SetupListenSocket();
		void CleanUp();
		
		void AcceptNewClient();
		void DisconnectClient(int fd, const char* reason);
		void DisconnectAllClients(uint8_t resyncReason);
		
		void HandleClientRead(int fd);
		void HandleClientWrite(int fd);
		void HandleClientHello(int fd, const uint8_t* payload, size_t len);
		void ProcessQueuedEvents();
		void SendHeartbeats();

		bool WriteToClient(int fd, const uint8_t* data, size_t len);
		bool WriteToClient(int fd, const std::vector<uint8_t>& data);
		void FlushPendingWrites(int fd);
		void UpdateEpollOut(int fd, bool enable);

		static int64_t NowMs();
	};


}
