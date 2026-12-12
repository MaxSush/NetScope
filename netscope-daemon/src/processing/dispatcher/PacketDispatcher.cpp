#include "PacketDispatcher.h"
#include "PacketDispatcher.h"

#include "INetworkEventProcessor.h"
#include <iostream>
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
			return false; // Queue drained and shut down cleanly
		}

		try
		{
			m_pipeline.Process(*event);
			return true;
		}
		catch (const std::exception& e)
		{
			LOG_CRITICAL("PacketDispatcher::Run Unrecoverable pipeline failure: {}", e.what());
		}
		catch (...)
		{
			LOG_CRITICAL("PacketDispatcher::Run Unknown unrecoverable pipeline failure");
		}

		if (m_onUnhealthy)
		{
			m_onUnhealthy();
		}
		return false;
	}
}