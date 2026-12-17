#include "WireProtocol.h"

#include <cstring>

namespace netscope::ipc
{
	void ByteWriter::WriteU8(uint8_t val)
	{
		m_data.push_back(val);
	}

	void ByteWriter::WriteU16(uint16_t val)
	{
		m_data.push_back(static_cast<uint8_t>(val & 0xFF));
		m_data.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
	}

	void ByteWriter::WriteU32(uint32_t val)
	{
		for (int i = 0; i < 4; ++i)
		{
			m_data.push_back(static_cast<uint8_t>((val >> (i * 8)) & 0xFF));
		}
	}

	void ByteWriter::WriteU64(uint64_t val)
	{
		for (int i = 0; i < 8; ++i)
		{
			m_data.push_back(static_cast<uint8_t>((val >> (i * 8)) & 0xFF));
		}
	}

	void ByteWriter::WriteI64(int64_t val)
	{
		WriteU64(static_cast<uint64_t>(val));
	}

	void ByteWriter::WriteRaw(const void* data, size_t len)
	{
		if (len == 0 || data == nullptr)
		{
			return;
		}
		const auto* bytes = static_cast<const uint8_t*>(data);
		m_data.insert(m_data.end(), bytes, bytes + len);
	}

	void ByteWriter::WriteString(std::string_view str)
	{
		size_t len = std::min(str.size(), MAX_STRING_LENGTH);
		WriteU16(static_cast<uint16_t>(len));
		m_data.insert(m_data.end(), str.begin(), str.begin() + len);
	}

	void ByteWriter::WriteIPAddress(const flow::IPAddress& addr)
	{
		if (addr.IsIPv4())
		{
			WriteU8(static_cast<uint8_t>(flow::AddressFamily::IPv4));

			uint32_t raw = addr.GetIPv4Raw(); // already in network byte order (__be32)
			const uint8_t* bytes = reinterpret_cast<const uint8_t*>(&raw);
			m_data.insert(m_data.end(), bytes, bytes + 4);
		}
		else
		{
			WriteU8(static_cast<uint8_t>(flow::AddressFamily::IPv6));

			const auto& raw_ip = addr.GetIPv6Raw();
			m_data.insert(m_data.end(), raw_ip.begin(), raw_ip.end());
		}
	}

	void ByteWriter::PrependFrameHeader(uint8_t frame_type)
	{
		uint32_t payload_len = static_cast<uint32_t>(m_data.size()) + 1;
		
		std::vector<uint8_t> framed;
		framed.reserve(4 + 1 + m_data.size());
		for (int i = 0;i < 4; i++)
		{
			framed.push_back(static_cast<uint8_t>(payload_len >> (i * 8)) & 0xFF);
		}

		framed.push_back(frame_type);
		framed.insert(framed.end(), m_data.begin(), m_data.end());

		m_data = std::move(framed);
	}

	ByteReader::ByteReader(const uint8_t* data, size_t len)
		: m_data(data), 
		m_len(len), 
		m_pos(0)
	{
	}

	std::optional<uint8_t> ByteReader::ReadU8()
	{
		if (m_pos + 1 > m_len)
		{
			return std::nullopt;
		}
		return m_data[m_pos++];
	}

	std::optional<uint16_t> ByteReader::ReadU16()
	{
		if (m_pos + 2 > m_len)
		{
			return std::nullopt;
		}
		uint16_t val = static_cast<uint16_t>(m_data[m_pos]) | static_cast<uint16_t>(m_data[m_pos + 1] << 8);
		m_pos += 2;
		return val;
	}

	std::optional<uint32_t> ByteReader::ReadU32()
	{
		if (m_pos + 4 > m_len)
		{
			return std::nullopt;
		}
		uint32_t val = 0;
		for (int i = 0;i < 4; i++)
		{
			val |= (static_cast<uint32_t>(m_data[m_pos + i]) << (i * 8));
		}
		m_pos += 4;
		return val;
	}

	std::optional<uint64_t> ByteReader::ReadU64()
	{
		if (m_pos + 8 > m_len)
		{
			return std::nullopt;
		}
		uint64_t val = 0;
		for (int i = 0;i < 8; i++)
		{
			val |= (static_cast<uint64_t>(m_data[m_pos + i]) << (i * 8));
		}
		m_pos += 8;
		return val;
	}

	std::optional<int64_t> ByteReader::ReadI64()
	{
		auto v = ReadU64();
		if (!v.has_value())
		{
			return std::nullopt;
		}
		return static_cast<int64_t>(*v);
	}

	std::optional<std::string> ByteReader::ReadString()
	{
		auto len = ReadU16();
		if (!len.has_value())
		{
			return std::nullopt;
		}
		if (m_pos + *len > m_len)
		{
			return std::nullopt;
		}
		std::string s(reinterpret_cast<const char*>(m_data + m_pos), *len);
		m_pos += *len;
		return s;
	}

	std::optional<flow::IPAddress> ByteReader::ReadIPAddress()
	{
		auto family = ReadU8();
		if (!family.has_value())
		{
			return std::nullopt;
		}

		if (*family == static_cast<uint8_t>(flow::AddressFamily::IPv4))
		{
			if (m_pos + 4 > m_len)
			{
				return std::nullopt;
			}
			uint32_t raw = 0;
			std::memcpy(&raw, m_data + m_pos, 4);
			m_pos += 4;
			return flow::IPAddress::IPv4(raw);
		}
		else if (*family == static_cast<uint8_t>(flow::AddressFamily::IPv6))
		{
			if (m_pos + 16 > m_len)
			{
				return std::nullopt;
			}
			std::array<uint8_t, 16> raw{};
			std::memcpy(raw.data(), m_data + m_pos, 16);
			m_pos += 16;
			return flow::IPAddress::IPv6(raw);
		}
		return std::nullopt;
	}

}