#pragma once
#include <event/NetworkEvent.h>

namespace flowtail
{
	class INetworkEventProcessor
	{
	public:
		virtual ~INetworkEventProcessor() = default;
		virtual void Process(const NetworkEvent& event) = 0;
	};

}
