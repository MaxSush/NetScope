#include "LifecycleScheduler.h"
#include <logger/Logger.h>
#include <pipeline/LifecycleContext.h>

namespace netscope::processing
{
	LifecycleScheduler::LifecycleScheduler(NetworkCoordinator& coordinator)
		:	m_coordinator(coordinator)
	{
	}

	void LifecycleScheduler::AddProcessor(ILifecycleProcessor& processor)
	{
		m_processors.push_back(processor);
	}

	void LifecycleScheduler::Process()
	{
		LifecycleContext context(Steady_Clock::now());

		for (auto processor : m_processors)
		{
			processor.get().Process(context);
		}

		m_coordinator.Coordinate(context);

		for (auto processor : m_processors)
		{
			processor.get().CleanUpExpired(context.now);
		}
	}

	void LifecycleScheduler::Shutdown()
	{
		LOG_INFO("[processing] Lifecycle scheduler shutting down processors={}", m_processors.size());
		LifecycleContext context(Steady_Clock::now());
		for (auto processor : m_processors)
		{
			processor.get().OnShutdown(context);
		}
		m_coordinator.Coordinate(context);
	}
}