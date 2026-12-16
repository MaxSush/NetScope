#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

#include <FlowHash.h>
#include <model/IPAddress.h>

namespace netscope::flow
{
	class InterfaceResolver
	{
	public:
		using RouteProbeFn = std::function<uint32_t(const IPAddress&)>;

		InterfaceResolver();
		explicit InterfaceResolver(RouteProbeFn routeProbe);

		std::string Resolve(uint32_t ifindex) const;
		void Refresh();
		uint32_t ResolveRoute(const IPAddress& destination);

	private:
		static uint32_t ResolveRouteKernel(const IPAddress& destination);

		std::unordered_map<uint32_t, std::string> m_cache;
		std::unordered_map<IPAddress, uint32_t> m_routeCache;
		RouteProbeFn m_routeProbe;
	};
}
