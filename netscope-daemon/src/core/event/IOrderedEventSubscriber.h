#pragma once

namespace netscope::processing
{
	struct SequencedEvent;
}

namespace netscope::core
{
	class IOrderedEventSubscriber
	{
	public:
		virtual ~IOrderedEventSubscriber() = default;

		virtual void OnOrderedEvent(const processing::SequencedEvent& event) = 0;
	};
}