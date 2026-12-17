#pragma once

#include <activity/DomainEvent.h>
#include <cache/DnsCache.h>
#include <protocol/WireProtocol.h>
#include <query/ITelemetryQueryProvider.h>

#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

namespace netscope::ipc
{
	struct ClientHelloData
	{
		uint16_t protocolVersion = 0;
		uint64_t fromSeq = 0;
	};

	struct SnapshotRequestData
	{
		uint64_t requestId = 0;
		uint32_t flags = 0;
	};

	struct HistoryRequestData
	{
		uint64_t requestId = 0;
		query::HistoryQuery query{};
	};

	class IpcMapper
	{
	public:
		explicit IpcMapper(const hostname::DnsCache& dnsCache);

		std::vector<uint8_t> Serialize(const processing::SequencedEvent& event) const;

		std::vector<uint8_t> SerializeProcessEvent(
			uint64_t seq,
			uint8_t changeType,
			const process::ProcessInfo& info,
			bool redactParent = false) const;

		std::vector<uint8_t> SerializeFlowDelta(
			uint64_t seq,
			uint8_t changeType,
			const flow::FlowSnapshot& snapshot,
			const process::ProcessInfo* process = nullptr,
			uint64_t resolvedProcessStartTime = 0,
			std::optional<uint32_t> resolvedUid = std::nullopt) const;

		static std::vector<uint8_t> BuildDaemonHello(
			uint64_t instancedId, uint16_t protocolVersion, uint16_t schemaVersion,
			uint32_t daemonPid, uint64_t uptimeMs, uint64_t currentSeq,
			uint32_t activeFlowCount, bool isAdmin, uint32_t clientUid);
		static std::vector<uint8_t> BuildAck(
			uint64_t replayStartSeq, uint32_t replayCount, uint64_t replayEndSeq);
		static std::vector<uint8_t> BuildErrVersion(uint16_t serverProto, uint16_t serverSchema);
		static std::vector<uint8_t> BuildErrSeqTooOld(uint64_t oldestAvailableSeq);
		static std::vector<uint8_t> BuildHeartbeat(uint64_t currentSeq, uint32_t activeFlowCount);
		static std::vector<uint8_t> BuildResyncRequired(uint8_t reasonCode);
		static std::vector<uint8_t> BuildShutdown(uint8_t reasonCode);
		static std::vector<uint8_t> BuildRpcError(uint64_t requestId, uint8_t errorCode, std::string_view message);

		static std::vector<std::vector<uint8_t>> BuildSnapshotChunks(
			uint64_t requestId,
			const query::SnapshotData& snap,
			bool isAdmin,
			uint32_t clientUid);

		static std::vector<std::vector<uint8_t>> BuildHistoryChunks(
			uint64_t requestId,
			const query::HistoryData& history,
			bool isAdmin);

		static std::optional<ClientHelloData> ParseClientHello(const uint8_t* payload, size_t len);
		static std::optional<SnapshotRequestData> ParseSnapshotRequest(const uint8_t* payload, size_t len);
		static std::optional<HistoryRequestData> ParseHistoryRequest(const uint8_t* payload, size_t len);

	private:
		const hostname::DnsCache& m_dnsCache;

		void WriteFlowDeltaPayload(
			ByteWriter& w,
			uint64_t seq,
			uint8_t changeType,
			const flow::FlowSnapshot& snapshot,
			const process::ProcessInfo* process,
			uint64_t resolvedProcessStartTime,
			std::optional<uint32_t> resolvedUid) const;
	};
}
