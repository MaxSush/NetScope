#include "IpcMapper.h"

namespace netscope::ipc
{
	IpcMapper::IpcMapper(const hostname::DnsCache& dnsCache)
		: m_dnsCache(dnsCache)
	{
	}

	std::vector<uint8_t> IpcMapper::Serialize(const processing::SequencedEvent& event) const
	{
		return std::visit([this, &event](const auto& e) -> std::vector<uint8_t>
			{
				using T = std::decay_t<decltype(e)>;
				if constexpr (std::is_same_v<T, processing::FlowCreatedEvent>)
					return SerializeFlowCreated(event.seq, e);
				else if constexpr (std::is_same_v<T, processing::FlowUpdatedEvent>)
					return SerializeFlowUpdated(event.seq, e);
				else if constexpr (std::is_same_v<T, processing::FlowClosedEvent>)
					return SerializeFlowClosed(event.seq, e);
				else if constexpr (std::is_same_v<T, processing::ProcessDiscoveredEvent>)
					return SerializeProcessEvent(event.seq, ProcessChangeType::CREATED, e.processInfo);
				else if constexpr (std::is_same_v<T, processing::ProcessClosedEvent>)
					return SerializeProcessEvent(event.seq, ProcessChangeType::CLOSED, e.processInfo);
				else
					return {};
			}, event.event);
	}

	std::vector<uint8_t> IpcMapper::BuildDaemonHello(uint64_t instancedId, uint16_t protocolVersion, uint16_t schemaVersion, uint32_t daemonPid, uint64_t uptimeMs, uint64_t currentSeq, uint32_t activeFlowCount)
	{
		ByteWriter w;
		w.WriteU64(instancedId);
		w.WriteU16(protocolVersion);
		w.WriteU16(schemaVersion);
		w.WriteU32(daemonPid);
		w.WriteU64(uptimeMs);
		w.WriteU64(currentSeq);
		w.WriteU32(activeFlowCount);
		w.PrependFrameHeader(FrameType::DAEMON_HELLO);
		return w.TakeData();
	}

	std::vector<uint8_t> IpcMapper::BuildAck(uint64_t replayStartSeq, uint32_t replayCount)
	{
		ByteWriter w;
		w.WriteU64(replayStartSeq);
		w.WriteU32(replayCount);
		w.PrependFrameHeader(FrameType::ACK);
		return w.TakeData();
	}

	std::vector<uint8_t> IpcMapper::BuildErrVersion(uint16_t serverProto, uint16_t serverSchema)
	{
		ByteWriter w;
		w.WriteU16(serverProto);
		w.WriteU16(serverSchema);
		w.PrependFrameHeader(FrameType::ERR_VERSION);
		return w.TakeData();
	}

	std::vector<uint8_t> IpcMapper::BuildErrSeqTooOld(uint64_t oldestAvailableSeq)
	{
		ByteWriter w;
		w.WriteU64(oldestAvailableSeq);
		w.PrependFrameHeader(FrameType::ERR_SEQ_TOO_OLD);
		return w.TakeData();
	}

	std::vector<uint8_t> IpcMapper::BuildHeartbeat(uint64_t currentSeq, uint32_t activeFlowCount)
	{
		ByteWriter w;
		w.WriteU64(currentSeq);
		w.WriteU32(activeFlowCount);
		w.PrependFrameHeader(FrameType::HEARTBEAT);
		return w.TakeData();
	}

	std::vector<uint8_t> IpcMapper::BuildResyncRequired(uint8_t reasonCode)
	{
		ByteWriter w;
		w.WriteU8(reasonCode);
		w.PrependFrameHeader(FrameType::RESYNC_REQUIRED);
		return w.TakeData();
	}

	std::vector<uint8_t> IpcMapper::BuildShutdown(uint8_t reasonCode)
	{
		ByteWriter w;
		w.WriteU8(reasonCode);
		w.PrependFrameHeader(FrameType::SHUTDOWN_FRAME);
		return w.TakeData();
	}

	std::optional<ClientHelloData> IpcMapper::ParseClientHello(const uint8_t* payload, size_t len)
	{
		ByteReader r(payload, len);
		auto proto = r.ReadU16();
		auto fromSeq = r.ReadU64();
		if (!proto.has_value() || !fromSeq.has_value())
			return std::nullopt;
		return ClientHelloData{ *proto, *fromSeq };
	}

	std::vector<uint8_t> IpcMapper::SerializeFlowCreated(uint64_t seq, const processing::FlowCreatedEvent& event) const
	{
		ByteWriter w;
		WriteFlowDeltaPayload(w, seq, FlowChangeType::CREATED, event.flowSnapshot, &event.process);
		return w.TakeData();
	}

	std::vector<uint8_t> IpcMapper::SerializeFlowUpdated(uint64_t seq, const processing::FlowUpdatedEvent& event) const
	{
		ByteWriter w;
		WriteFlowDeltaPayload(w, seq, FlowChangeType::UPDATED, event.flowSnapshot, nullptr);
		return w.TakeData();
	}

	std::vector<uint8_t> IpcMapper::SerializeFlowClosed(uint64_t seq, const processing::FlowClosedEvent& event) const
	{
		ByteWriter w;
		WriteFlowDeltaPayload(w, seq, FlowChangeType::CLOSED, event.flowSnapshot, nullptr);
		return w.TakeData();
	}

	std::vector<uint8_t> IpcMapper::SerializeProcessEvent(uint64_t seq, uint8_t changeType, const process::ProcessInfo& info) const
	{
		ByteWriter w;
		w.WriteU64(seq);
		w.WriteU8(changeType);
		w.WriteU32(info.pid);
		w.WriteU64(info.start_time);
		w.WriteU64(info.end_time.value_or(0));
		w.WriteU32(info.parent_pid);
		w.WriteU64(info.parent_start_time);
		w.WriteString(info.name);
		w.WriteString(info.exe_path);
		w.PrependFrameHeader(FrameType::PROCESS_EVENT);
		return w.TakeData();
	}

	void IpcMapper::WriteFlowDeltaPayload(ByteWriter& w, uint64_t seq, uint8_t changeType, 
		const flow::FlowSnapshot& snapshot, const process::ProcessInfo* process) const
	{
		w.WriteU64(seq);
		w.WriteU8(changeType);
		w.WriteU64(snapshot.flow_id);

		// Process instance identity: (pid, start_time)
		if (process)
		{
			w.WriteU32(process->pid);
			w.WriteU64(process->start_time);
		}
		else
		{
			w.WriteU32(snapshot.pid);
			w.WriteU64(0);  // unknown start_time
		}

		// Source endpoint
		w.WriteIPAddress(snapshot.source.address);
		w.WriteU16(snapshot.source.port);

		// Destination endpoint
		w.WriteIPAddress(snapshot.destination.address);
		w.WriteU16(snapshot.destination.port);

		// Protocol
		w.WriteU8(static_cast<uint8_t>(snapshot.protocol));

		// Statistics
		w.WriteU64(snapshot.statistics.uploadBytes);
		w.WriteU64(snapshot.statistics.downloadBytes);
		w.WriteU64(snapshot.statistics.uploadPackets);
		w.WriteU64(snapshot.statistics.downloadPackets);

		// Timestamps
		w.WriteU64(static_cast<uint64_t>(ToUnixMilliseconds(snapshot.firstSeen)));
		w.WriteU64(static_cast<uint64_t>(ToUnixMilliseconds(snapshot.lastSeen)));

		// State + close reason
		w.WriteU8(static_cast<uint8_t>(snapshot.state));
		w.WriteU8(static_cast<uint8_t>(snapshot.terminationInfo.closeReason));

		// Hostname lookup from DnsCache
		auto hostname = m_dnsCache.Lookup(snapshot.destination.address);
		w.WriteString(hostname.value_or(""));

		// Interface index
		w.WriteU32(snapshot.ifindex);

		w.PrependFrameHeader(FrameType::FLOW_DELTA);
	}

}