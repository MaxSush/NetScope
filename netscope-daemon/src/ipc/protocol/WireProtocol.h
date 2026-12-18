#pragma once

#include <cstdint>
#include <vector>
#include <string>
#include <string_view>
#include <optional>

#include <model/IPAddress.h>

namespace netscope::ipc
{
	namespace FrameType
	{
		constexpr uint8_t DAEMON_HELLO		= 0x01;
		constexpr uint8_t CLIENT_HELLO		= 0x02;
		constexpr uint8_t ACK				= 0x03;
		constexpr uint8_t ERR_VERSION		= 0x04;
		constexpr uint8_t ERR_SEQ_TOO_OLD	= 0x05;
		constexpr uint8_t FLOW_DELTA		= 0x10;
		constexpr uint8_t PROCESS_EVENT		= 0x11;
		constexpr uint8_t HEARTBEAT			= 0x20;
		constexpr uint8_t RESYNC_REQUIRED	= 0x21;
		constexpr uint8_t SNAPSHOT_REQ		= 0x30;
		constexpr uint8_t SNAPSHOT_RESP		= 0x31;
		constexpr uint8_t HISTORY_REQ		= 0x32;
		constexpr uint8_t HISTORY_RESP		= 0x33;
		constexpr uint8_t RPC_ERROR			= 0x34;
		constexpr uint8_t SHUTDOWN_FRAME	= 0xFE;
	}

	namespace RpcErrorCode
	{
		constexpr uint8_t UNAVAILABLE		= 1;
		constexpr uint8_t QUERY_FAILED		= 2;
		constexpr uint8_t INVALID_REQUEST	= 3;
		constexpr uint8_t INVALID_STATE		= 4;
		constexpr uint8_t BUSY				= 5;
		constexpr uint8_t RATE_LIMITED		= 6;
	}

	namespace FlowChangeType
	{
		constexpr uint8_t CREATED	= 1;
		constexpr uint8_t UPDATED	= 2;
		constexpr uint8_t CLOSED	= 3;
	}

	namespace ProcessChangeType
	{
		// NetScope process discovery/registration (carries OS start_time and accepted parent identity)
		constexpr uint8_t CREATED	= 1;
		constexpr uint8_t CLOSED	= 2;
	}

	namespace ResyncReason
	{
		constexpr uint8_t QUEUE_OVERFLOW	= 1;
		constexpr uint8_t GAP_DETECTED		= 2;
	}

	namespace ShutdownReason
	{
		constexpr uint8_t NORMAL	= 0;
		constexpr uint8_t ERROR		= 1;
	}

	// ── Protocol constants ──
	constexpr uint16_t	PROTOCOL_VERSION			= 1;
	constexpr uint16_t	IPC_SCHEMA_VERSION			= 4;
	constexpr uint32_t	MAX_PAYLOAD_SIZE			= 65536;
	constexpr size_t	RPC_CHUNK_SOFT_LIMIT		= 32 * 1024;  // 32 KiB
	constexpr size_t	MAX_PENDING_RPC_BYTES		= 16 * 1024 * 1024;  // 16 MiB
	constexpr size_t	FRAME_HEADER_SIZE			= 5;   // 4 (payload_length) + 1 (frame_type)
	constexpr size_t	MAX_STRING_LENGTH			= 256;
	constexpr size_t	SLOW_CLIENT_BUFFER_LIMIT	= 2 * 1024 * 1024;  // 2 MiB

	class ByteWriter
	{
	public:
		void WriteU8(uint8_t val);
		void WriteU16(uint16_t val);
		void WriteU32(uint32_t val);
		void WriteU64(uint64_t val);
		void WriteI64(int64_t val);

		void WriteString(std::string_view str);
		void WriteRaw(const void* data, size_t len);

		void WriteIPAddress(const flow::IPAddress& addr);

		void PrependFrameHeader(uint8_t frame_type);

		const std::vector<uint8_t>& Data() const { return m_data; }
		std::vector<uint8_t> TakeData() { return std::move(m_data); }
		void Clear() { m_data.clear(); }

	private:
		std::vector<uint8_t> m_data;
	};

	class ByteReader
	{
	public:
		ByteReader(const uint8_t* data, size_t len);

		std::optional<uint8_t> ReadU8();
		std::optional<uint16_t> ReadU16();
		std::optional<uint32_t> ReadU32();
		std::optional<uint64_t> ReadU64();
		std::optional<int64_t> ReadI64();

		std::optional<std::string> ReadString();
		std::optional<flow::IPAddress> ReadIPAddress();

		size_t Remaining() const { return m_len - m_pos; }
		size_t Position() const { return m_pos; }
	private:
		const uint8_t* m_data;
		size_t m_len;
		size_t m_pos;

	};
}

