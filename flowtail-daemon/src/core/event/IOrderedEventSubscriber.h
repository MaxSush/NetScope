#pragma once

namespace flowtail::processing
{
	struct SequencedEvent;
}

namespace flowtail::core
{
	class IOrderedEventSubscriber
	{
	public:
		virtual ~IOrderedEventSubscriber() = default;

		virtual void OnOrderedEvent(const processing::SequencedEvent& event) = 0;
	};
}