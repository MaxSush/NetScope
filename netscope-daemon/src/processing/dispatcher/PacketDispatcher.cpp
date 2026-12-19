#include "PacketDispatcher.h"

#include "INetworkEventProcessor.h"
#include <logger/Logger.h>

namespace netscope::processing
{
	PacketDispatcher::PacketDispatcher(BoundedEventQueue<NetworkEvent>& queue, ProcessingPipeline& pipeline, std::function<void()> onUnhealthy)
		: m_queue(queue),
		m_pipeline(pipeline),
		m_onUnhealthy(std::move(onUnhealthy))
	{
	}

	bool PacketDispatcher::Run()
	{
		auto event = m_queue.Pop();
		if (!event.has_value())
		{
			LOG_INFO("[processing] Packet dispatcher stopped after queue drain");
			return false; // Queue drained and shut down cleanly
		}

		try
		{
			m_pipeline.Process(*event);
			return true;
		}
		catch (const std::exception& e)
		{
			LOG_CRITICAL("[processing] Unrecoverable pipeline failure in packet dispatcher error='{}'", e.what());
		}
		catch (...)
		{
			LOG_CRITICAL("[processing] Unknown unrecoverable pipeline failure in packet dispatcher");
		}

		if (m_onUnhealthy)
		{
			m_onUnhealthy();
		}
		return false;
	}
}