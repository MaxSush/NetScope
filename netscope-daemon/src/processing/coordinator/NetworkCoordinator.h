#pragma once
#include <pipeline/ProcessingContext.h>
#include <event/IOrderedEventSubscriber.h>
#include <activity/DomainEvent.h>
#include <pipeline/ILifecycleProcessor.h>

#include <mutex>
#include <atomic>
#include <vector>

namespace netscope::processing
{
	class NetworkCoordinator
	{
	public:
		NetworkCoordinator();

		void Coordinate(const ProcessingContext& context);
		void Coordinate(const LifecycleContext& context);

		void SubscribeOrdered(core::IOrderedEventSubscriber& subscriber);
		
		uint64_t CurrentSeq() const { return m_nextSeq.load() - 1; }

	private:
		std::mutex m_publishMutex;
		std::atomic<uint64_t> m_nextSeq{ 1 };

		std::vector<core::IOrderedEventSubscriber*> m_orderedSubscribers;

		void PublishOrdered(DomainEvent event);
	};
}