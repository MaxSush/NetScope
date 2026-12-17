#pragma once

#include <event/CloseReason.h>
#include <model/Endpoint.h>
#include <model/FlowState.h>
#include <model/ProcessInfo.h>
#include <model/Protocol.h>
#include <utilities/Expected.h>

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace netscope::query
{
	enum class TelemetryQueryErrorCode : uint8_t
	{
		UNAVAILABLE = 1,
		QUERY_FAILED = 2,
		INVALID_REQUEST = 3
	};

	struct TelemetryQueryError
	{
		TelemetryQueryErrorCode code{ TelemetryQueryErrorCode::QUERY_FAILED };
		std::string message;
	};

	struct PersistedFlowRecord
	{
		int64_t dbFlowId = 0;
		uint32_t pid = 0;
		uint64_t processStartTime = 0;
		std::optional<uint32_t> uid;
		flow::Protocol protocol{ flow::Protocol::UNKNOWN };
		std::string interfaceName;
		flow::Endpoint local{};
		flow::Endpoint remote{};
		std::string remoteHostname;
		uint64_t uploadBytes = 0;
		uint64_t downloadBytes = 0;
		uint64_t uploadPackets = 0;
		uint64_t downloadPackets = 0;
		uint64_t firstSeenMs = 0;
		uint64_t lastSeenMs = 0;
		flow::FlowState state{ flow::FlowState::ACTIVE };
		CloseReason closeReason{ CloseReason::NOT_CLOSED };
	};

	struct SnapshotData
	{
		uint64_t instanceId = 0;
		uint64_t committedWatermark = 0;
		uint32_t daemonPid = 0;
		uint64_t startedAtMs = 0;
		std::vector<process::ProcessInfo> processes;
		std::vector<PersistedFlowRecord> activeFlows;
	};

	struct ProcessBandwidthRecord
	{
		int64_t dbProcessId = 0;
		std::optional<uint32_t> pid;
		std::optional<uint64_t> processStartTime;
		std::optional<uint32_t> uid;
		std::optional<std::string> processName;
		int64_t bucketTimestampMs = 0;
		uint64_t uploadBytes = 0;
		uint64_t downloadBytes = 0;
		uint64_t flowCount = 0;
	};

	struct InterfaceBandwidthRecord
	{
		std::string interfaceName;
		int64_t bucketTimestampMs = 0;
		uint64_t txBytes = 0;
		uint64_t rxBytes = 0;
		uint64_t txPackets = 0;
		uint64_t rxPackets = 0;
	};

	struct HistoryQuery
	{
		uint32_t closedFlowsLimit = 200;
		int64_t processHourlySinceMs = 0;
		uint32_t processHourlyLimit = 200;
		int64_t processDailySinceMs = 0;
		uint32_t processDailyLimit = 100;
		int64_t interfaceHourlySinceMs = 0;
		uint32_t interfaceHourlyLimit = 200;
		int64_t interfaceDailySinceMs = 0;
		uint32_t interfaceDailyLimit = 100;
	};

	struct HistoryData
	{
		bool interfaceRollupsRestricted = false;
		std::vector<PersistedFlowRecord> closedFlows;
		std::vector<ProcessBandwidthRecord> processHourly;
		std::vector<ProcessBandwidthRecord> processDaily;
		std::vector<InterfaceBandwidthRecord> interfaceHourly;
		std::vector<InterfaceBandwidthRecord> interfaceDaily;
	};

	/// Abstract read-only query interface implemented by NetScopeStorage and consumed by NetScopeIpc.
	/// uidFilter == std::nullopt denotes admin (whole-system view);
	/// uidFilter == uid strictly restricts returned telemetry to rows owned by that UID.
	class ITelemetryQueryProvider
	{
	public:
		virtual ~ITelemetryQueryProvider() = default;

		virtual Expected<SnapshotData, TelemetryQueryError> QuerySnapshot(
			std::optional<uint32_t> uidFilter) = 0;

		virtual Expected<HistoryData, TelemetryQueryError> QueryHistory(
			std::optional<uint32_t> uidFilter,
			const HistoryQuery& query) = 0;
	};
}
