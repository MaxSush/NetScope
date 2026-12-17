#include "InterfaceResolver.h"

#include <arpa/inet.h>
#include <cstring>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace netscope::flow
{
	namespace
	{
		constexpr size_t kMaxRouteCacheEntries = 8192;

		bool IsUnspecifiedAddress(const IPAddress& ip)
		{
			if (ip.IsIPv4())
			{
				return ip.GetIPv4Raw() == 0;
			}
			for (uint8_t b : ip.GetIPv6Raw())
			{
				if (b != 0)
				{
					return false;
				}
			}
			return true;
		}

		uint32_t FindIfindexByLocalAddress(int af, const void* addrBytes, size_t addrLen)
		{
			struct ifaddrs* ifaddr = nullptr;
			if (getifaddrs(&ifaddr) != 0 || !ifaddr)
			{
				return 0;
			}

			uint32_t found = 0;
			for (auto* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next)
			{
				if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != af)
				{
					continue;
				}
				const void* candidate = nullptr;
				if (af == AF_INET)
				{
					candidate = &reinterpret_cast<const struct sockaddr_in*>(ifa->ifa_addr)->sin_addr;
				}
				else if (af == AF_INET6)
				{
					candidate = &reinterpret_cast<const struct sockaddr_in6*>(ifa->ifa_addr)->sin6_addr;
				}
				if (candidate && std::memcmp(candidate, addrBytes, addrLen) == 0)
				{
					found = if_nametoindex(ifa->ifa_name);
					if (found != 0)
					{
						break;
					}
				}
			}

			freeifaddrs(ifaddr);
			return found;
		}
	}

	InterfaceResolver::InterfaceResolver(Duration cacheTtl, ClockFn clockFn)
		: m_cacheTtl(cacheTtl),
		  m_clock(std::move(clockFn))
	{
		Refresh();
	}

	InterfaceResolver::InterfaceResolver(
		RouteProbeFn routeProbe,
		Duration cacheTtl,
		ClockFn clockFn)
		: m_cacheTtl(cacheTtl),
		  m_routeProbe(std::move(routeProbe)),
		  m_clock(std::move(clockFn))
	{
		Refresh();
	}

	InterfaceResolver::InterfaceResolver(InterfaceResolver&& other) noexcept
	{
		std::lock_guard lock(other.m_mutex);
		m_cache = std::move(other.m_cache);
		m_routeCache = std::move(other.m_routeCache);
		m_cacheExpiresAt = other.m_cacheExpiresAt;
		m_cacheTtl = other.m_cacheTtl;
		m_routeProbe = std::move(other.m_routeProbe);
		m_clock = std::move(other.m_clock);
	}

	InterfaceResolver& InterfaceResolver::operator=(InterfaceResolver&& other) noexcept
	{
		if (this == &other)
		{
			return *this;
		}
		std::scoped_lock lock(m_mutex, other.m_mutex);
		m_cache = std::move(other.m_cache);
		m_routeCache = std::move(other.m_routeCache);
		m_cacheExpiresAt = other.m_cacheExpiresAt;
		m_cacheTtl = other.m_cacheTtl;
		m_routeProbe = std::move(other.m_routeProbe);
		m_clock = std::move(other.m_clock);
		return *this;
	}

	Steady_TimePoint InterfaceResolver::Now() const
	{
		return m_clock ? m_clock() : Steady_Clock::now();
	}

	void InterfaceResolver::RefreshInterfacesLocked(Steady_TimePoint now) const
	{
		m_cache.clear();
		m_cacheExpiresAt = now + m_cacheTtl;

		struct if_nameindex* interfaces = if_nameindex();
		if (!interfaces)
		{
			return;
		}

		for (auto* it = interfaces; it->if_index != 0 || it->if_name != nullptr; ++it)
		{
			m_cache[it->if_index] = it->if_name;
		}

		if_freenameindex(interfaces);
	}

	void InterfaceResolver::PurgeExpiredRoutesLocked(Steady_TimePoint now)
	{
		for (auto it = m_routeCache.begin(); it != m_routeCache.end(); )
		{
			if (now >= it->second.expiresAt)
			{
				it = m_routeCache.erase(it);
			}
			else
			{
				++it;
			}
		}
	}

	std::string InterfaceResolver::Resolve(uint32_t ifindex) const
	{
		if (ifindex == 0)
		{
			return "unknown";
		}

		std::lock_guard lock(m_mutex);
		const auto now = Now();
		if (now >= m_cacheExpiresAt)
		{
			RefreshInterfacesLocked(now);
		}

		auto it = m_cache.find(ifindex);
		if (it != m_cache.end())
		{
			return it->second;
		}

		char name[IF_NAMESIZE];
		if (if_indextoname(ifindex, name))
		{
			std::string resolved(name);
			m_cache[ifindex] = resolved;
			return resolved;
		}

		return "unknown";
	}

	void InterfaceResolver::Refresh()
	{
		std::lock_guard lock(m_mutex);
		const auto now = Now();
		m_routeCache.clear();
		RefreshInterfacesLocked(now);
	}

	void InterfaceResolver::RefreshIfExpired()
	{
		std::lock_guard lock(m_mutex);
		const auto now = Now();
		if (now >= m_cacheExpiresAt)
		{
			RefreshInterfacesLocked(now);
		}
		PurgeExpiredRoutesLocked(now);
	}

	uint32_t InterfaceResolver::ResolveRouteKernel(const IPAddress& destination)
	{
		if (IsUnspecifiedAddress(destination))
		{
			return 0;
		}

		const int af = destination.IsIPv4() ? AF_INET : AF_INET6;
		const int fd = socket(af, SOCK_DGRAM | SOCK_CLOEXEC, 0);
		if (fd < 0)
		{
			return 0;
		}

		uint32_t result = 0;
		if (af == AF_INET)
		{
			struct sockaddr_in addr {};
			addr.sin_family = AF_INET;
			addr.sin_port = htons(80);
			addr.sin_addr.s_addr = destination.GetIPv4Raw();

			if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0)
			{
				struct sockaddr_in local {};
				socklen_t len = sizeof(local);
				if (getsockname(fd, reinterpret_cast<struct sockaddr*>(&local), &len) == 0)
				{
					result = FindIfindexByLocalAddress(AF_INET, &local.sin_addr, sizeof(local.sin_addr));
				}
			}
		}
		else
		{
			struct sockaddr_in6 addr {};
			addr.sin6_family = AF_INET6;
			addr.sin6_port = htons(80);
			std::memcpy(&addr.sin6_addr, destination.GetIPv6Raw().data(), sizeof(addr.sin6_addr));

			if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0)
			{
				struct sockaddr_in6 local {};
				socklen_t len = sizeof(local);
				if (getsockname(fd, reinterpret_cast<struct sockaddr*>(&local), &len) == 0)
				{
					if (IN6_IS_ADDR_V4MAPPED(&local.sin6_addr))
					{
						result = FindIfindexByLocalAddress(AF_INET, local.sin6_addr.s6_addr + 12, 4);
					}
					else
					{
						result = FindIfindexByLocalAddress(AF_INET6, &local.sin6_addr, sizeof(local.sin6_addr));
					}
				}
			}
		}

		close(fd);
		return result;
	}

	uint32_t InterfaceResolver::ResolveRoute(const IPAddress& destination)
	{
		if (IsUnspecifiedAddress(destination))
		{
			return 0;
		}

		RouteProbeFn probeFn;
		{
			std::lock_guard lock(m_mutex);
			const auto now = Now();
			if (now >= m_cacheExpiresAt)
			{
				RefreshInterfacesLocked(now);
			}

			auto it = m_routeCache.find(destination);
			if (it != m_routeCache.end())
			{
				if (now < it->second.expiresAt)
				{
					return it->second.ifindex;
				}
				m_routeCache.erase(it);
			}
			probeFn = m_routeProbe;
		}

		const uint32_t result = probeFn ? probeFn(destination) : ResolveRouteKernel(destination);
		if (result != 0)
		{
			std::lock_guard lock(m_mutex);
			const auto now = Now();
			if (m_routeCache.size() >= kMaxRouteCacheEntries)
			{
				PurgeExpiredRoutesLocked(now);
				if (m_routeCache.size() >= kMaxRouteCacheEntries)
				{
					m_routeCache.clear();
				}
			}
			m_routeCache[destination] = RouteCacheEntry{ result, now + m_cacheTtl };
		}
		return result;
	}
}
