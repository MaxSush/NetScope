#pragma once

#include <optional>
#include <string_view>

namespace netscope::flow
{
	enum class FlowState
	{
		ACTIVE,
		IDLE,
		CLOSED
	};

	inline constexpr const char* ToFlowStateString(FlowState state)
	{
		switch (state)
		{
		case FlowState::ACTIVE:
			return "ACTIVE";
		case FlowState::IDLE:
			return "IDLE";
		case FlowState::CLOSED:
			return "CLOSED";
		default:
			return "UNKNOWN";
		}
	}

	inline std::optional<FlowState> FromFlowStateString(std::string_view str)
	{
		if (str == "ACTIVE") return FlowState::ACTIVE;
		if (str == "IDLE") return FlowState::IDLE;
		if (str == "CLOSED") return FlowState::CLOSED;
		return std::nullopt;
	}
}