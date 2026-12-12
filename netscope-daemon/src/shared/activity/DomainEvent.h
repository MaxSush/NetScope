#pragma once

#include "FlowCreatedEvent.h"
#include "FlowUpdatedEvent.h"
#include "FlowClosedEvent.h"
#include "ProcessDiscoveredEvent.h"
#include "ProcessClosedEvent.h"

#include <variant>
#include <cstdint>

namespace netscope::processing
{
	using DomainEvent = std::variant<
		FlowCreatedEvent,
		FlowUpdatedEvent,
		FlowClosedEvent,
		ProcessDiscoveredEvent,
		ProcessClosedEvent
	>;

	struct SequencedEvent
	{
		uint64_t seq;
		DomainEvent event;
	};
}