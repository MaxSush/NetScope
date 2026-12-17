#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <array>

namespace netscope::flow
{
	enum class AddressFamily : uint8_t
	{
		IPv4,
		IPv6
	};

	class IPAddress
	{
		friend struct std::hash<IPAddress>;

	public:
		IPAddress();

		static IPAddress IPv4(uint32_t address);
		static IPAddress IPv6(const std::array<uint8_t, 16>& address);
		static std::optional<IPAddress> FromString(std::string_view str);

		bool IsIPv4() const;
		bool IsIPv6() const;

		uint32_t GetIPv4Raw() const;
		const std::array<uint8_t, 16>& GetIPv6Raw() const;

		std::string ToString() const;

		bool operator==(const IPAddress& other) const;
		bool operator<(const IPAddress& other) const;

	private:

		union AddressStorage
		{
			uint32_t ipv4;
			std::array<uint8_t, 16> ipv6;

			AddressStorage()
				: ipv4(0)
			{

			}
		};

		AddressStorage m_address;
		AddressFamily m_family;
	};
}

namespace std
{
	template<>
	struct hash<netscope::flow::IPAddress>;
}