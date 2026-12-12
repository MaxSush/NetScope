#pragma once
#include <event/NetworkEvent.h>
#include <event/BoundedEventQueue.h>
#include <pipeline/ProcessingPipeline.h>

#include <atomic>
#include <functional>

namespace netscope::processing
{
	class INetworkEventProcessor;

	class PacketDispatcher
	{
	public:
		explicit PacketDispatcher(BoundedEventQueue<NetworkEvent>& queue, ProcessingPipeline& pipeline, 
					std::function<void()> onUnhealthy = {});

		bool Run();

	private:
		BoundedEventQueue<NetworkEvent>& m_queue;

		ProcessingPipeline& m_pipeline;
		std::function<void()> m_onUnhealthy;
	};
}