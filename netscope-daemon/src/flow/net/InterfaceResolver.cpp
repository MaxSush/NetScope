#include "InterfaceResolver.h"

#include <arpa/inet.h>
#include <array>
#include <cerrno>
#include <cstring>
#include <ifaddrs.h>
#include <logger/Logger.h>
#include <net/if.h>
#include <netinet/in.h>
#include <optional>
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

		bool IsIPv4MulticastOrBroadcast(uint32_t ipv4Be)
		{
			return ipv4Be == 0xFFFFFFFFu || (ntohl(ipv4Be) & 0xF0000000u) == 0xE0000000u;
		}

		bool IsIPv6MappedIPv4(const std::array<uint8_t, 16>& b)
		{
			for (size_t i = 0; i < 10; ++i)
			{
				if (b[i] != 0)
				{
					return false;
				}
			}
			return b[10] == 0xFF && b[11] == 0xFF;
		}

		bool NeedsMulticastOrLinkLocalFallback(const IPAddress& ip)
		{
			if (ip.IsIPv4())
			{
				return IsIPv4MulticastOrBroadcast(ip.GetIPv4Raw());
			}

			const auto& b = ip.GetIPv6Raw();
			if (b[0] == 0xFF)
			{
				return true; // IPv6 multicast (e.g. ff02::fb mDNS)
			}
			if (b[0] == 0xFE && (b[1] & 0xC0) == 0x80)
			{
				return true; // IPv6 link-local (fe80::/10)
			}
			if (IsIPv6MappedIPv4(b))
			{
				uint32_t raw4 = 0;
				std::memcpy(&raw4, b.data() + 12, sizeof(raw4));
				return IsIPv4MulticastOrBroadcast(raw4);
			}
			return false;
		}

		std::optional<IPAddress> ProbeSocketConnectLocalIp(int af, const void* rawAddr)
		{
			const int fd = socket(af, SOCK_DGRAM | SOCK_CLOEXEC, 0);
			if (fd < 0)
			{
				LOG_WARN("[flow] Failed to create route probe socket af={} error='{}'", af, std::strerror(errno));
				return std::nullopt;
			}

			std::optional<IPAddress> localIp;
			if (af == AF_INET)
			{
				struct sockaddr_in addr {};
				addr.sin_family = AF_INET;
				addr.sin_port = htons(80);
				std::memcpy(&addr.sin_addr, rawAddr, sizeof(addr.sin_addr));

				if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0)
				{
					struct sockaddr_in local {};
					socklen_t len = sizeof(local);
					if (getsockname(fd, reinterpret_cast<struct sockaddr*>(&local), &len) == 0 &&
						local.sin_addr.s_addr != 0)
					{
						localIp = IPAddress::IPv4(local.sin_addr.s_addr);
					}
				}
			}
			else
			{
				struct sockaddr_in6 addr {};
				addr.sin6_family = AF_INET6;
				addr.sin6_port = htons(80);
				std::memcpy(&addr.sin6_addr, rawAddr, sizeof(addr.sin6_addr));

				if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0)
				{
					struct sockaddr_in6 local {};
					socklen_t len = sizeof(local);
					if (getsockname(fd, reinterpret_cast<struct sockaddr*>(&local), &len) == 0)
					{
						if (IN6_IS_ADDR_V4MAPPED(&local.sin6_addr))
						{
							uint32_t raw4 = 0;
							std::memcpy(&raw4, local.sin6_addr.s6_addr + 12, sizeof(raw4));
							if (raw4 != 0)
							{
								localIp = IPAddress::IPv4(raw4);
							}
						}
						else
						{
							std::array<uint8_t, 16> raw6{};
							std::memcpy(raw6.data(), &local.sin6_addr, raw6.size());
							const IPAddress ip6 = IPAddress::IPv6(raw6);
							if (!IsUnspecifiedAddress(ip6))
							{
								localIp = ip6;
							}
						}
					}
				}
			}

			close(fd);
			return localIp;
		}

		std::optional<IPAddress> ProbeRouteLocalIp(const IPAddress& destination)
		{
			if (destination.IsIPv4())
			{
				const uint32_t raw4 = destination.GetIPv4Raw();
				return ProbeSocketConnectLocalIp(AF_INET, &raw4);
			}
			const auto& raw6 = destination.GetIPv6Raw();
			return ProbeSocketConnectLocalIp(AF_INET6, raw6.data());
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
		m_localAddresses = std::move(other.m_localAddresses);
		m_bestMulticastV4Ifindex = other.m_bestMulticastV4Ifindex;
		m_bestMulticastV6Ifindex = other.m_bestMulticastV6Ifindex;
		m_cachedFallbackV4Ifindex = other.m_cachedFallbackV4Ifindex;
		m_cachedFallbackV6Ifindex = other.m_cachedFallbackV6Ifindex;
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
		m_localAddresses = std::move(other.m_localAddresses);
		m_bestMulticastV4Ifindex = other.m_bestMulticastV4Ifindex;
		m_bestMulticastV6Ifindex = other.m_bestMulticastV6Ifindex;
		m_cachedFallbackV4Ifindex = other.m_cachedFallbackV4Ifindex;
		m_cachedFallbackV6Ifindex = other.m_cachedFallbackV6Ifindex;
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
		m_localAddresses.clear();
		m_bestMulticastV4Ifindex = 0;
		m_bestMulticastV6Ifindex = 0;
		m_cachedFallbackV4Ifindex = 0;
		m_cachedFallbackV6Ifindex = 0;
		m_cacheExpiresAt = now + m_cacheTtl;

		struct if_nameindex* interfaces = if_nameindex();
		if (!interfaces)
		{
			LOG_WARN("[flow] Failed to enumerate network interfaces via if_nameindex error='{}'", std::strerror(errno));
			return;
		}

		std::unordered_map<std::string, uint32_t> nameToIfindex;
		for (auto* it = interfaces; it->if_index != 0 || it->if_name != nullptr; ++it)
		{
			m_cache[it->if_index] = it->if_name;
			nameToIfindex.try_emplace(it->if_name, it->if_index);
		}

		if_freenameindex(interfaces);

		struct ifaddrs* ifaddr = nullptr;
		if (getifaddrs(&ifaddr) == 0 && ifaddr)
		{
			int bestV4Score = -1;
			int bestV6Score = -1;

			for (auto* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next)
			{
				if (!ifa->ifa_addr || !ifa->ifa_name)
				{
					continue;
				}
				const auto nameIt = nameToIfindex.find(ifa->ifa_name);
				if (nameIt == nameToIfindex.end() || nameIt->second == 0)
				{
					continue;
				}
				const uint32_t idx = nameIt->second;
				const sa_family_t family = ifa->ifa_addr->sa_family;

				if (family == AF_INET)
				{
					const uint32_t raw4 = reinterpret_cast<const struct sockaddr_in*>(ifa->ifa_addr)->sin_addr.s_addr;
					if (raw4 != 0)
					{
						m_localAddresses.try_emplace(IPAddress::IPv4(raw4), idx);
					}
				}
				else if (family == AF_INET6)
				{
					std::array<uint8_t, 16> raw6{};
					std::memcpy(raw6.data(),
						&reinterpret_cast<const struct sockaddr_in6*>(ifa->ifa_addr)->sin6_addr,
						raw6.size());
					const IPAddress ip6 = IPAddress::IPv6(raw6);
					if (!IsUnspecifiedAddress(ip6))
					{
						m_localAddresses.try_emplace(ip6, idx);
					}
				}
				else
				{
					continue;
				}

				if ((ifa->ifa_flags & IFF_UP) != 0 && (ifa->ifa_flags & IFF_LOOPBACK) == 0)
				{
					int baseScore = 0;
					if ((ifa->ifa_flags & IFF_RUNNING) != 0)
					{
						baseScore += 4;
					}
					if ((ifa->ifa_flags & IFF_MULTICAST) != 0)
					{
						baseScore += 2;
					}

					const int v4Score = baseScore + (family == AF_INET ? 1 : 0);
					if (v4Score > bestV4Score)
					{
						bestV4Score = v4Score;
						m_bestMulticastV4Ifindex = idx;
					}

					const int v6Score = baseScore + (family == AF_INET6 ? 1 : 0);
					if (v6Score > bestV6Score)
					{
						bestV6Score = v6Score;
						m_bestMulticastV6Ifindex = idx;
					}
				}
			}
			freeifaddrs(ifaddr);
		}

		LOG_DEBUG("[flow] Refreshed interface cache count={}", m_cache.size());
	}

	uint32_t InterfaceResolver::ResolveLocalAddressLocked(const IPAddress& source) const
	{
		if (IsUnspecifiedAddress(source))
		{
			return 0;
		}
		if (auto it = m_localAddresses.find(source); it != m_localAddresses.end())
		{
			return it->second;
		}
		if (source.IsIPv6() && IsIPv6MappedIPv4(source.GetIPv6Raw()))
		{
			uint32_t raw4 = 0;
			std::memcpy(&raw4, source.GetIPv6Raw().data() + 12, sizeof(raw4));
			if (raw4 != 0)
			{
				if (auto it4 = m_localAddresses.find(IPAddress::IPv4(raw4)); it4 != m_localAddresses.end())
				{
					return it4->second;
				}
			}
		}
		return 0;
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

	uint32_t InterfaceResolver::ResolveMulticastOrLinkLocalFallbackLocked(int af) const
	{
		uint32_t& cachedSlot = (af == AF_INET6) ? m_cachedFallbackV6Ifindex : m_cachedFallbackV4Ifindex;
		if (cachedSlot != 0)
		{
			return cachedSlot;
		}

		static constexpr uint32_t kDefaultV4Probe = 0x01010101u;
		static constexpr std::array<uint8_t, 16> kDefaultV6Probe{
			0x20, 0x01, 0x48, 0x60, 0x48, 0x60, 0x00, 0x00,
			0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x88, 0x88
		};

		auto tryDefaultProbe = [this](int probeAf, const void* rawAddr) -> uint32_t
			{
				auto localIp = ProbeSocketConnectLocalIp(probeAf, rawAddr);
				if (!localIp)
				{
					return 0;
				}
				return ResolveLocalAddressLocked(*localIp);
			};

		uint32_t resolved = 0;
		if (af == AF_INET6)
		{
			resolved = tryDefaultProbe(AF_INET6, kDefaultV6Probe.data());
			if (resolved == 0)
			{
				resolved = tryDefaultProbe(AF_INET, &kDefaultV4Probe);
			}
			if (resolved == 0)
			{
				resolved = m_bestMulticastV6Ifindex;
			}
		}
		else
		{
			resolved = tryDefaultProbe(AF_INET, &kDefaultV4Probe);
			if (resolved == 0)
			{
				resolved = tryDefaultProbe(AF_INET6, kDefaultV6Probe.data());
			}
			if (resolved == 0)
			{
				resolved = m_bestMulticastV4Ifindex;
			}
		}

		if (resolved != 0)
		{
			cachedSlot = resolved;
		}
		return resolved;
	}

	uint32_t InterfaceResolver::ResolveRouteKernelCached(const IPAddress& destination) const
	{
		if (IsUnspecifiedAddress(destination))
		{
			return 0;
		}

		if (NeedsMulticastOrLinkLocalFallback(destination))
		{
			// Avoid doomed direct connect() on unscoped multicast/link-local addresses.
			std::lock_guard lock(m_mutex);
			return ResolveMulticastOrLinkLocalFallbackLocked(destination.IsIPv4() ? AF_INET : AF_INET6);
		}

		auto localIp = ProbeRouteLocalIp(destination);
		if (!localIp)
		{
			return 0;
		}

		{
			std::lock_guard lock(m_mutex);
			if (const uint32_t cached = ResolveLocalAddressLocked(*localIp); cached != 0)
			{
				return cached;
			}

			// Local address wasn't in our snapshot (e.g., new DHCP/VPN lease within 30s TTL): refresh once and cache.
			RefreshInterfacesLocked(Now());
			return ResolveLocalAddressLocked(*localIp);
		}
	}

	uint32_t InterfaceResolver::ResolveRoute(const IPAddress& source, const IPAddress& destination)
	{
		if (!m_routeProbe && !IsUnspecifiedAddress(source))
		{
			std::lock_guard lock(m_mutex);
			const auto now = Now();
			if (now >= m_cacheExpiresAt)
			{
				RefreshInterfacesLocked(now);
			}
			if (const uint32_t localIfindex = ResolveLocalAddressLocked(source); localIfindex != 0)
			{
				return localIfindex;
			}
		}

		return ResolveRoute(destination);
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

		const uint32_t result = probeFn ? probeFn(destination) : ResolveRouteKernelCached(destination);
		if (result != 0)
		{
			std::lock_guard lock(m_mutex);
			const auto now = Now();
			if (m_routeCache.size() >= kMaxRouteCacheEntries)
			{
				PurgeExpiredRoutesLocked(now);
				if (m_routeCache.size() >= kMaxRouteCacheEntries)
				{
					LOG_WARN("[flow] Route cache reached capacity; cleared entries capacity={}", kMaxRouteCacheEntries);
					m_routeCache.clear();
				}
			}
			m_routeCache[destination] = RouteCacheEntry{ result, now + m_cacheTtl };
		}
		return result;
	}
}
