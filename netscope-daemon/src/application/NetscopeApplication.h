#pragma once
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <event/BoundedEventQueue.h>
#include <dispatcher/PacketDispatcher.h>
#include <coordinator/NetworkCoordinator.h>
#include <manager/FlowManager.h>
#include <runtime/CaptureRuntime.h>
#include <ProcessManager.h> 

#include <lifecycle/LifecycleScheduler.h>

#include <cache/DnsCache.h>
#include <resolver/RdnsResolver.h>
#include <loader/HostnameLoader.h>

#include <persistence/PersistenceService.h>
#include <database/SQLiteDatabase.h>
#include <query/SQLiteQueryProvider.h>

#include <server/IpcStreamServer.h>

namespace netscope
{
	struct RuntimeHealthSnapshot
	{
		uint64_t kernelRingbufDrops = 0;
		uint64_t userspaceDrops = 0;
		size_t activeFlows = 0;
		QueueMetrics rawQueue{};
		ipc::IpcServerMetrics ipc{};
		storage::PersistenceMetrics persistence{};
	};

	class NetscopeApplication
	{
	public:
		explicit NetscopeApplication(std::function<void()> onUnhealthy = {});
		~NetscopeApplication();

		bool Start();
		void Stop();

		bool InitializeDatabase();
		RuntimeHealthSnapshot GetHealthSnapshot() const;

	private:
		static uint64_t GenerateInstanceId();
		uint64_t m_instanceId = GenerateInstanceId();

		bool StartupAppState();
		RuntimeHealthSnapshot BuildHealthSnapshot(uint64_t kernelRingbufDrops, uint64_t userspaceDrops) const;
		void LogHealthSummary(const char* phase, const RuntimeHealthSnapshot& snap) const;

		std::function<void()> m_onUnhealthy;

		BoundedEventQueue<NetworkEvent> m_queue;
		CaptureRuntime m_capture;

		processing::NetworkCoordinator m_coordinator;
		processing::ProcessingPipeline m_pipeline;
		processing::PacketDispatcher m_dispatcher;

		process::ProcessManager m_processManager;
		flow::FlowManager m_flowManager;

		processing::LifecycleScheduler m_lifecycleScheduler;

		hostname::DnsCache m_dnsCache;
		hostname::RdnsResolver m_rdnsResolver;
		HostnameLoader m_hostnameLoader;

		storage::SQLiteDatabase m_database;
		storage::PersistenceService m_persistenceService;
		storage::SQLiteQueryProvider m_queryProvider;

		ipc::IpcStreamServer m_ipcServer;

		std::thread m_captureRuntimeThread;
		std::thread m_persistenceServiceThread;
		std::thread m_dispatcherThread;
		std::thread m_lifecycleThread;
		std::thread m_hostnameThread;
		std::thread m_rdnsThread;
		std::thread m_retentionThread;
		std::thread m_ipcThread;

		std::atomic<bool> m_running{ false };
		std::mutex m_stopMutex;
		std::condition_variable m_stopCv;
		std::atomic<bool> m_stopped{ false };

		bool m_hostnameAvailable = false;
		std::string m_writtenRuntimePath;

		std::vector<process::ProcessInfo> m_survivingProcesses;
	};
}