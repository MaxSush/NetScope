#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

namespace netscope
{
	enum class CloseReason : uint8_t
	{
		NOT_CLOSED = 0,
		TCP_FIN,
		TCP_RESET,
		CONNECTION_REFUSED,
		TCP_TIMEOUT,

		PROCESS_EXITED,
		IDLE_TIMEOUT,
		KERNEL_ERROR,

		CAPTURE_STOPPED,
		UNKNOWN,
		DAEMON_RESTARTED
	};

	inline constexpr const char* ToCloseReasonString(CloseReason reason)
	{
		switch (reason)
		{
		case CloseReason::NOT_CLOSED:
			return "NOT_CLOSED";
		case CloseReason::TCP_FIN:
			return "TCP_FIN";
		case CloseReason::TCP_RESET:
			return "TCP_RESET";
		case CloseReason::CONNECTION_REFUSED:
			return "CONNECTION_REFUSED";
		case CloseReason::TCP_TIMEOUT:
			return "TCP_TIMEOUT";
		case CloseReason::PROCESS_EXITED:
			return "PROCESS_EXITED";
		case CloseReason::IDLE_TIMEOUT:
			return "IDLE_TIMEOUT";
		case CloseReason::KERNEL_ERROR:
			return "KERNEL_ERROR";
		case CloseReason::CAPTURE_STOPPED:
			return "CAPTURE_STOPPED";
		case CloseReason::UNKNOWN:
			return "UNKNOWN";
		case CloseReason::DAEMON_RESTARTED: 
			return "DAEMON_RESTARTED";
		default:
			return "UNKNOWN";
		}
	}

	inline std::optional<CloseReason> FromCloseReasonString(std::string_view str)
	{
		if (str == "NOT_CLOSED") return CloseReason::NOT_CLOSED;
		if (str == "TCP_FIN") return CloseReason::TCP_FIN;
		if (str == "TCP_RESET") return CloseReason::TCP_RESET;
		if (str == "CONNECTION_REFUSED") return CloseReason::CONNECTION_REFUSED;
		if (str == "TCP_TIMEOUT") return CloseReason::TCP_TIMEOUT;
		if (str == "PROCESS_EXITED") return CloseReason::PROCESS_EXITED;
		if (str == "IDLE_TIMEOUT") return CloseReason::IDLE_TIMEOUT;
		if (str == "KERNEL_ERROR") return CloseReason::KERNEL_ERROR;
		if (str == "CAPTURE_STOPPED") return CloseReason::CAPTURE_STOPPED;
		if (str == "UNKNOWN") return CloseReason::UNKNOWN;
		if (str == "DAEMON_RESTARTED") return CloseReason::DAEMON_RESTARTED;
		return std::nullopt;
	}
}