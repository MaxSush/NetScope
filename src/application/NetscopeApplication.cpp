#include "NetscopeApplication.h"
#include "NetscopeApplication.h"
#include <logger/Logger.h>
#include <schema/SchemaManager.h>

#include <random>

namespace netscope
{
	NetscopeApplication::NetscopeApplication()
		:
		m_capture(m_queue),
		m_dispatcher(m_queue, m_pipeline),
		m_pipeline(m_coordinator),
		m_processManager(m_capture),
		m_processAggregator(m_processManager),
		m_consoleReporter(m_processAggregator, m_flowManager),
		m_dnsCache(),
		m_rdnsResolver(m_dnsCache),
		m_hostnameLoader(m_dnsCache),
		m_persistenceService(m_database, m_dnsCache, m_rdnsResolver),
		m_lifecycleScheduler(m_coordinator),
		m_ipcServer(m_dnsCache, Config::Get().socketPath, 
			m_instanceId, static_cast<uint32_t>(getpid()), Config::Get().ipcQueueCapacity)
	{
		m_pipeline.AddStage(m_processManager);
		m_pipeline.AddStage(m_flowManager);

		m_lifecycleScheduler.AddProcessor(m_processManager);
		m_lifecycleScheduler.AddProcessor(m_flowManager);

		m_coordinator.SubscribeOrdered(m_persistenceService);
		m_coordinator.SubscribeOrdered(m_ipcServer);
	}

	bool NetscopeApplication::Start()
	{
		if (!InitializeDatabase())
		{
			return false;
		}

		if (!StartupAppState())
		{
			return false;
		}

		if (!m_capture.Initialize())
		{
			LOG_ERROR("Error starting Capture Runtime");
			return false;
		}

		m_hostnameAvailable = m_hostnameLoader.Load();
		if(!m_hostnameAvailable)
		{
			LOG_WARN("Hostname capture unavailable — continuing without it");
		}

		m_running = true;

		m_persistenceServiceThread = std::thread([this]()
			{
				while (m_running)
				{
					m_persistenceService.Run();
				}
			});

		m_ipcThread = std::thread([this]()
			{
				m_ipcServer.Run();
			});

		m_dispatcherThread = std::thread([this]()
			{
				while (m_running)
				{
					LOG_TRACE("Dispatcher tick");

					m_dispatcher.Run();
				}
			});

		m_lifecycleThread = std::thread([this]()
			{
				while (m_running)
				{
					std::this_thread::sleep_for(Config::Get().lifecycleInterval);
					
					if (!m_running)
					{
						break;
					}
					
					LOG_TRACE("LifecycleScheduler tick");

					m_lifecycleScheduler.Process();
					m_ipcServer.SetActiveFlowCount(static_cast<uint32_t>(m_flowManager.ActiveFlowCount()));
				}
			});

		m_reportThread = std::thread([this]()
			{
				while (m_running)
				{
					std::this_thread::sleep_for(Config::Get().reportInterval);

					m_consoleReporter.Report();
				}
			});

		m_captureRuntimeThread = std::thread([this]() 
			{
				while (m_running)
				{
					m_capture.Run();
				}
			});

		m_retentionThread = std::thread([this]() 
			{
				// break sleep into 1-second chunks for fast shutdown by checking m_running
				for (int i = 0; i < 60 && m_running; ++i)
				{
					std::this_thread::sleep_for(Seconds(1));
				}

				while (m_running)
				{
					m_persistenceService.RunRetention();

					// same pattern
					auto interval = Config::Get().retentionCheckInterval;
					auto elapsed = Seconds(0);
					while (elapsed < interval && m_running)
					{
						std::this_thread::sleep_for(Seconds(1));
						elapsed += Seconds(1);
					}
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

		return true;
	}

	void NetscopeApplication::Stop()
	{
		m_running = false;

		m_rdnsResolver.Stop();

		m_queue.Shutdown();
		m_ipcServer.Stop();
		m_persistenceService.Stop();

		if(m_captureRuntimeThread.joinable())
		{
			m_captureRuntimeThread.join();
		}

		if (m_persistenceServiceThread.joinable())
		{
			m_persistenceServiceThread.join();
		}

		if (m_dispatcherThread.joinable())
		{
			m_dispatcherThread.join();
		}

		if (m_reportThread.joinable())
		{
			m_reportThread.join();
		}

		if (m_lifecycleThread.joinable())
		{
			m_lifecycleThread.join();
		}

		if (m_retentionThread.joinable())
		{
			m_retentionThread.join();
		}

		if (m_ipcThread.joinable())
		{
			m_ipcThread.join();
		}

		if (m_hostnameThread.joinable())
		{
			m_hostnameThread.join();
		}

		if (m_rdnsThread.joinable())
		{
			m_rdnsThread.join();
		}

		m_capture.Stop();
		m_hostnameLoader.Unload();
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
		storage::AppStateRepository appState(m_database);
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

		if (!ok || !m_database.Commit())
		{
			m_database.Rollback();
			LOG_ERROR("Failed to persist startup app_state");
			return false;
		}

		return ok;
	}
}