#pragma once

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <unordered_map>

#include <FlowHash.h>
#include <model/IPAddress.h>
#include <time/TimeUtils.h>

namespace netscope::flow
{
	class InterfaceResolver
	{
	public:
		using RouteProbeFn = std::function<uint32_t(const IPAddress&)>;
		using ClockFn = std::function<Steady_TimePoint()>;

		static constexpr Seconds kDefaultCacheTtl{ 30 };

		explicit InterfaceResolver(Duration cacheTtl = kDefaultCacheTtl, ClockFn clockFn = {});
		explicit InterfaceResolver(RouteProbeFn routeProbe, Duration cacheTtl = kDefaultCacheTtl, ClockFn clockFn = {});

		InterfaceResolver(const InterfaceResolver&) = delete;
		InterfaceResolver& operator=(const InterfaceResolver&) = delete;
		InterfaceResolver(InterfaceResolver&& other) noexcept;
		InterfaceResolver& operator=(InterfaceResolver&& other) noexcept;

		std::string Resolve(uint32_t ifindex) const;
		void Refresh();
		void RefreshIfExpired();
		uint32_t ResolveRoute(const IPAddress& destination);

	private:
		struct RouteCacheEntry
		{
			uint32_t ifindex = 0;
			Steady_TimePoint expiresAt{};
		};

		Steady_TimePoint Now() const;
		void RefreshInterfacesLocked(Steady_TimePoint now) const;
		void PurgeExpiredRoutesLocked(Steady_TimePoint now);
		static uint32_t ResolveRouteKernel(const IPAddress& destination);

		mutable std::mutex m_mutex;
		mutable std::unordered_map<uint32_t, std::string> m_cache;
		std::unordered_map<IPAddress, RouteCacheEntry> m_routeCache;
		mutable Steady_TimePoint m_cacheExpiresAt{};
		Duration m_cacheTtl{ kDefaultCacheTtl };
		RouteProbeFn m_routeProbe;
		ClockFn m_clock;
	};
}
