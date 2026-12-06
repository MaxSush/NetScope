#pragma once

#include <activity/DomainEvent.h>
#include <cache/DnsCache.h>
#include <protocol/WireProtocol.h>

#include <cstdint>
#include <optional>
#include <vector>

namespace netscope::ipc
{
	struct ClientHelloData
	{
		uint16_t protocolVersion;
		uint64_t fromSeq;
	};

	class IpcMapper
	{
	public:
		explicit IpcMapper(const hostname::DnsCache& dnsCache);

		std::vector<uint8_t> Serialize(const processing::SequencedEvent& event) const;

		static std::vector<uint8_t> BuildDaemonHello(
			uint64_t instancedId, uint16_t protocolVersion, uint16_t schemaVersion,
			uint32_t daemonPid, uint64_t uptimeMs, uint64_t currentSeq, uint32_t activeFlowCount);
		static std::vector<uint8_t> BuildAck(uint64_t replayStartSeq, uint32_t replayCount);
		static std::vector<uint8_t> BuildErrVersion(uint16_t serverProto, uint16_t serverSchema);
		static std::vector<uint8_t> BuildErrSeqTooOld(uint64_t oldestAvailableSeq);
		static std::vector<uint8_t> BuildHeartbeat(uint64_t currentSeq, uint32_t activeFlowCount);
		static std::vector<uint8_t> BuildResyncRequired(uint8_t reasonCode);
		static std::vector<uint8_t> BuildShutdown(uint8_t reasonCode);

		static std::optional<ClientHelloData> ParseClientHello(const uint8_t* payload, size_t len);

	private:
		const hostname::DnsCache& m_dnsCache;

		std::vector<uint8_t> SerializeFlowCreated(uint64_t seq, const processing::FlowCreatedEvent& event) const;
		std::vector<uint8_t> SerializeFlowUpdated(uint64_t seq, const processing::FlowUpdatedEvent& event) const;
		std::vector<uint8_t> SerializeFlowClosed(uint64_t seq, const processing::FlowClosedEvent& event) const;
		std::vector<uint8_t> SerializeProcessEvent(uint64_t seq, uint8_t changeType, const process::ProcessInfo& info) const;

		void WriteFlowDeltaPayload(ByteWriter& w, uint64_t seq, uint8_t changeType,
			const flow::FlowSnapshot& snapshot, const process::ProcessInfo* process) const;
	};
}