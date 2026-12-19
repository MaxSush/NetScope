#include "IpcMapper.h"

#include <limits>
#include <logger/Logger.h>

namespace netscope::ipc
{
	namespace
	{
		void WriteSnapshotProcess(ByteWriter& w, const process::ProcessInfo& p)
		{
			w.WriteU32(p.pid);
			w.WriteU64(p.start_time);
			w.WriteU64(p.end_time.value_or(0));
			w.WriteU32(p.parent_pid);
			w.WriteU64(p.parent_start_time);
			w.WriteU8(p.uid.has_value() ? 1 : 0);
			w.WriteU32(p.uid.value_or(0));
			w.WriteString(p.name);
			w.WriteString(p.exe_path);
		}

		void WritePersistedFlow(ByteWriter& w, const query::PersistedFlowRecord& f)
		{
			w.WriteU64(static_cast<uint64_t>(f.dbFlowId));
			w.WriteU32(f.pid);
			w.WriteU64(f.processStartTime);
			w.WriteU8(f.uid.has_value() ? 1 : 0);
			w.WriteU32(f.uid.value_or(0));
			w.WriteU8(static_cast<uint8_t>(f.protocol));
			w.WriteString(f.interfaceName);
			w.WriteIPAddress(f.local.address);
			w.WriteU16(f.local.port);
			w.WriteIPAddress(f.remote.address);
			w.WriteU16(f.remote.port);
			w.WriteString(f.remoteHostname);
			w.WriteU64(f.uploadBytes);
			w.WriteU64(f.downloadBytes);
			w.WriteU64(f.uploadPackets);
			w.WriteU64(f.downloadPackets);
			w.WriteU64(f.firstSeenMs);
			w.WriteU64(f.lastSeenMs);
			w.WriteU8(static_cast<uint8_t>(f.state));
			w.WriteU8(static_cast<uint8_t>(f.closeReason));
		}

		void WriteProcessRollup(ByteWriter& w, const query::ProcessBandwidthRecord& r)
		{
			w.WriteI64(r.dbProcessId);
			const bool hasKey = r.pid.has_value() && r.processStartTime.has_value();
			w.WriteU8(hasKey ? 1 : 0);
			w.WriteU32(hasKey ? *r.pid : 0);
			w.WriteU64(hasKey ? *r.processStartTime : 0);
			w.WriteU8(r.uid.has_value() ? 1 : 0);
			w.WriteU32(r.uid.value_or(0));
			w.WriteString(r.processName.value_or(""));
			w.WriteI64(r.bucketTimestampMs);
			w.WriteU64(r.uploadBytes);
			w.WriteU64(r.downloadBytes);
			w.WriteU64(r.flowCount);
		}

		void WriteInterfaceRollup(ByteWriter& w, const query::InterfaceBandwidthRecord& r)
		{
			w.WriteString(r.interfaceName);
			w.WriteI64(r.bucketTimestampMs);
			w.WriteU64(r.txBytes);
			w.WriteU64(r.rxBytes);
			w.WriteU64(r.txPackets);
			w.WriteU64(r.rxPackets);
		}
	}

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
				{
					return SerializeFlowDelta(
						event.seq,
						FlowChangeType::CREATED,
						e.flowSnapshot,
						&e.process,
						e.process.start_time,
						e.process.uid);
				}
				else if constexpr (std::is_same_v<T, processing::FlowUpdatedEvent>)
				{
					return SerializeFlowDelta(
						event.seq,
						FlowChangeType::UPDATED,
						e.flowSnapshot,
						nullptr,
						e.flowSnapshot.process_start_time,
						e.flowSnapshot.uid);
				}
				else if constexpr (std::is_same_v<T, processing::FlowClosedEvent>)
				{
					return SerializeFlowDelta(
						event.seq,
						FlowChangeType::CLOSED,
						e.flowSnapshot,
						nullptr,
						e.flowSnapshot.process_start_time,
						e.flowSnapshot.uid);
				}
				else if constexpr (std::is_same_v<T, processing::ProcessDiscoveredEvent>)
				{
					return SerializeProcessEvent(event.seq, ProcessChangeType::CREATED, e.processInfo, false);
				}
				else if constexpr (std::is_same_v<T, processing::ProcessClosedEvent>)
				{
					return SerializeProcessEvent(event.seq, ProcessChangeType::CLOSED, e.processInfo, false);
				}
				else
				{
					LOG_WARN("[ipc] Skipped serialization for unknown domain event seq={}", event.seq);
					return {};
				}
			}, event.event);
	}

	std::vector<uint8_t> IpcMapper::BuildDaemonHello(
		uint64_t instancedId,
		uint16_t protocolVersion,
		uint16_t schemaVersion,
		uint32_t daemonPid,
		uint64_t uptimeMs,
		uint64_t currentSeq,
		uint32_t activeFlowCount,
		bool isAdmin,
		uint32_t clientUid)
	{
		ByteWriter w;
		w.WriteU64(instancedId);
		w.WriteU16(protocolVersion);
		w.WriteU16(schemaVersion);
		w.WriteU32(daemonPid);
		w.WriteU64(uptimeMs);
		w.WriteU64(currentSeq);
		w.WriteU32(activeFlowCount);
		w.WriteU8(isAdmin ? 1 : 0);
		w.WriteU32(clientUid);
		w.PrependFrameHeader(FrameType::DAEMON_HELLO);
		return w.TakeData();
	}

	std::vector<uint8_t> IpcMapper::BuildAck(
		uint64_t replayStartSeq,
		uint32_t replayCount,
		uint64_t replayEndSeq)
	{
		ByteWriter w;
		w.WriteU64(replayStartSeq);
		w.WriteU32(replayCount);
		w.WriteU64(replayEndSeq);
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

	std::vector<uint8_t> IpcMapper::BuildRpcError(uint64_t requestId, uint8_t errorCode, std::string_view message)
	{
		ByteWriter w;
		w.WriteU64(requestId);
		w.WriteU8(errorCode);
		w.WriteString(message);
		w.PrependFrameHeader(FrameType::RPC_ERROR);
		return w.TakeData();
	}

	std::vector<std::vector<uint8_t>> IpcMapper::BuildSnapshotChunks(
		uint64_t requestId,
		const query::SnapshotData& snap,
		bool isAdmin,
		uint32_t clientUid)
	{
		constexpr size_t kChunkHeaderBytes = 46 + 4; // metadata (46) + 2 u16 section counts (4)
		struct ChunkDraft
		{
			uint16_t procCount = 0;
			std::vector<uint8_t> procBytes;
			uint16_t flowCount = 0;
			std::vector<uint8_t> flowBytes;
		};

		std::vector<ChunkDraft> drafts;
		drafts.emplace_back();

		auto currentSize = [](const ChunkDraft& d) -> size_t
			{
				return kChunkHeaderBytes + d.procBytes.size() + d.flowBytes.size();
			};

		for (const auto& proc : snap.processes)
		{
			ByteWriter item;
			WriteSnapshotProcess(item, proc);
			const auto& bytes = item.Data();
			auto& cur = drafts.back();
			if ((cur.procCount > 0 || cur.flowCount > 0) &&
				(cur.procCount == std::numeric_limits<uint16_t>::max() ||
				 currentSize(cur) + bytes.size() > RPC_CHUNK_SOFT_LIMIT))
			{
				drafts.emplace_back();
			}
			auto& target = drafts.back();
			target.procBytes.insert(target.procBytes.end(), bytes.begin(), bytes.end());
			++target.procCount;
		}

		for (const auto& flow : snap.activeFlows)
		{
			ByteWriter item;
			WritePersistedFlow(item, flow);
			const auto& bytes = item.Data();
			auto& cur = drafts.back();
			if ((cur.procCount > 0 || cur.flowCount > 0) &&
				(cur.flowCount == std::numeric_limits<uint16_t>::max() ||
				 currentSize(cur) + bytes.size() > RPC_CHUNK_SOFT_LIMIT))
			{
				drafts.emplace_back();
			}
			auto& target = drafts.back();
			target.flowBytes.insert(target.flowBytes.end(), bytes.begin(), bytes.end());
			++target.flowCount;
		}

		std::vector<std::vector<uint8_t>> frames;
		frames.reserve(drafts.size());
		for (size_t i = 0; i < drafts.size(); ++i)
		{
			const bool isLast = (i + 1 == drafts.size());
			const auto& d = drafts[i];
			ByteWriter w;
			w.WriteU64(requestId);
			w.WriteU32(static_cast<uint32_t>(i));
			w.WriteU8(isLast ? 1 : 0);
			w.WriteU64(snap.instanceId);
			w.WriteU64(snap.committedWatermark);
			w.WriteU32(snap.daemonPid);
			w.WriteU64(snap.startedAtMs);
			w.WriteU8(isAdmin ? 1 : 0);
			w.WriteU32(clientUid);

			w.WriteU16(d.procCount);
			w.WriteRaw(d.procBytes.data(), d.procBytes.size());
			w.WriteU16(d.flowCount);
			w.WriteRaw(d.flowBytes.data(), d.flowBytes.size());

			w.PrependFrameHeader(FrameType::SNAPSHOT_RESP);
			frames.push_back(w.TakeData());
		}

		return frames;
	}

	std::vector<std::vector<uint8_t>> IpcMapper::BuildHistoryChunks(
		uint64_t requestId,
		const query::HistoryData& history,
		bool isAdmin)
	{
		constexpr size_t kChunkHeaderBytes = 15 + 10; // metadata (15) + 5 u16 section counts (10)
		struct SectionBuf
		{
			uint16_t count = 0;
			std::vector<uint8_t> bytes;
		};
		struct ChunkDraft
		{
			SectionBuf closedFlows;
			SectionBuf procHourly;
			SectionBuf procDaily;
			SectionBuf ifaceHourly;
			SectionBuf ifaceDaily;

			bool AnyNonEmpty() const
			{
				return closedFlows.count > 0 || procHourly.count > 0 || procDaily.count > 0 ||
					ifaceHourly.count > 0 || ifaceDaily.count > 0;
			}

			size_t TotalBytes() const
			{
				return kChunkHeaderBytes + closedFlows.bytes.size() + procHourly.bytes.size() +
					procDaily.bytes.size() + ifaceHourly.bytes.size() + ifaceDaily.bytes.size();
			}
		};

		std::vector<ChunkDraft> drafts;
		drafts.emplace_back();

		auto appendItem = [&](auto sectionPtr, const std::vector<uint8_t>& bytes)
			{
				auto& cur = drafts.back();
				auto& sec = cur.*sectionPtr;
				if (cur.AnyNonEmpty() &&
					(sec.count == std::numeric_limits<uint16_t>::max() ||
					 cur.TotalBytes() + bytes.size() > RPC_CHUNK_SOFT_LIMIT))
				{
					drafts.emplace_back();
				}
				auto& targetSec = drafts.back().*sectionPtr;
				targetSec.bytes.insert(targetSec.bytes.end(), bytes.begin(), bytes.end());
				++targetSec.count;
			};

		for (const auto& f : history.closedFlows)
		{
			ByteWriter item;
			WritePersistedFlow(item, f);
			appendItem(&ChunkDraft::closedFlows, item.Data());
		}
		for (const auto& r : history.processHourly)
		{
			ByteWriter item;
			WriteProcessRollup(item, r);
			appendItem(&ChunkDraft::procHourly, item.Data());
		}
		for (const auto& r : history.processDaily)
		{
			ByteWriter item;
			WriteProcessRollup(item, r);
			appendItem(&ChunkDraft::procDaily, item.Data());
		}
		for (const auto& r : history.interfaceHourly)
		{
			ByteWriter item;
			WriteInterfaceRollup(item, r);
			appendItem(&ChunkDraft::ifaceHourly, item.Data());
		}
		for (const auto& r : history.interfaceDaily)
		{
			ByteWriter item;
			WriteInterfaceRollup(item, r);
			appendItem(&ChunkDraft::ifaceDaily, item.Data());
		}

		std::vector<std::vector<uint8_t>> frames;
		frames.reserve(drafts.size());
		for (size_t i = 0; i < drafts.size(); ++i)
		{
			const bool isLast = (i + 1 == drafts.size());
			const auto& d = drafts[i];

			ByteWriter w;
			w.WriteU64(requestId);
			w.WriteU32(static_cast<uint32_t>(i));
			w.WriteU8(isLast ? 1 : 0);
			w.WriteU8(isAdmin ? 1 : 0);
			w.WriteU8(history.interfaceRollupsRestricted ? 1 : 0);

			auto writeSection = [&w](const SectionBuf& sec)
				{
					w.WriteU16(sec.count);
					w.WriteRaw(sec.bytes.data(), sec.bytes.size());
				};
			writeSection(d.closedFlows);
			writeSection(d.procHourly);
			writeSection(d.procDaily);
			writeSection(d.ifaceHourly);
			writeSection(d.ifaceDaily);

			w.PrependFrameHeader(FrameType::HISTORY_RESP);
			frames.push_back(w.TakeData());
		}

		return frames;
	}

	std::optional<ClientHelloData> IpcMapper::ParseClientHello(const uint8_t* payload, size_t len)
	{
		ByteReader r(payload, len);
		auto proto = r.ReadU16();
		auto fromSeq = r.ReadU64();
		if (!proto.has_value() || !fromSeq.has_value() || r.Remaining() != 0)
			return std::nullopt;
		return ClientHelloData{ *proto, *fromSeq };
	}

	std::optional<SnapshotRequestData> IpcMapper::ParseSnapshotRequest(const uint8_t* payload, size_t len)
	{
		ByteReader r(payload, len);
		auto reqId = r.ReadU64();
		auto flags = r.ReadU32();
		if (!reqId.has_value() || !flags.has_value() || r.Remaining() != 0 || *flags != 0)
		{
			return std::nullopt;
		}
		return SnapshotRequestData{ *reqId, *flags };
	}

	std::optional<HistoryRequestData> IpcMapper::ParseHistoryRequest(const uint8_t* payload, size_t len)
	{
		ByteReader r(payload, len);
		auto reqId = r.ReadU64();
		auto closedLimit = r.ReadU32();
		auto procHourlySince = r.ReadI64();
		auto procHourlyLimit = r.ReadU32();
		auto procDailySince = r.ReadI64();
		auto procDailyLimit = r.ReadU32();
		auto ifaceHourlySince = r.ReadI64();
		auto ifaceHourlyLimit = r.ReadU32();
		auto ifaceDailySince = r.ReadI64();
		auto ifaceDailyLimit = r.ReadU32();

		if (!reqId || !closedLimit || !procHourlySince || !procHourlyLimit ||
			!procDailySince || !procDailyLimit || !ifaceHourlySince || !ifaceHourlyLimit ||
			!ifaceDailySince || !ifaceDailyLimit || r.Remaining() != 0)
		{
			return std::nullopt;
		}

		HistoryRequestData out{};
		out.requestId = *reqId;
		out.query.closedFlowsLimit = *closedLimit;
		out.query.processHourlySinceMs = *procHourlySince;
		out.query.processHourlyLimit = *procHourlyLimit;
		out.query.processDailySinceMs = *procDailySince;
		out.query.processDailyLimit = *procDailyLimit;
		out.query.interfaceHourlySinceMs = *ifaceHourlySince;
		out.query.interfaceHourlyLimit = *ifaceHourlyLimit;
		out.query.interfaceDailySinceMs = *ifaceDailySince;
		out.query.interfaceDailyLimit = *ifaceDailyLimit;
		return out;
	}

	std::vector<uint8_t> IpcMapper::SerializeProcessEvent(
		uint64_t seq,
		uint8_t changeType,
		const process::ProcessInfo& info,
		bool redactParent) const
	{
		ByteWriter w;
		w.WriteU64(seq);
		w.WriteU8(changeType);
		w.WriteU32(info.pid);
		w.WriteU64(info.start_time);
		w.WriteU64(info.end_time.value_or(0));
		w.WriteU32(redactParent ? 0u : info.parent_pid);
		w.WriteU64(redactParent ? 0ULL : info.parent_start_time);
		w.WriteU8(info.uid.has_value() ? 1 : 0);
		w.WriteU32(info.uid.value_or(0));
		w.WriteString(info.name);
		w.WriteString(info.exe_path);
		w.PrependFrameHeader(FrameType::PROCESS_EVENT);
		return w.TakeData();
	}

	std::vector<uint8_t> IpcMapper::SerializeFlowDelta(
		uint64_t seq,
		uint8_t changeType,
		const flow::FlowSnapshot& snapshot,
		const process::ProcessInfo* process,
		uint64_t resolvedProcessStartTime,
		std::optional<uint32_t> resolvedUid) const
	{
		ByteWriter w;
		WriteFlowDeltaPayload(w, seq, changeType, snapshot, process, resolvedProcessStartTime, resolvedUid);
		return w.TakeData();
	}

	void IpcMapper::WriteFlowDeltaPayload(
		ByteWriter& w,
		uint64_t seq,
		uint8_t changeType,
		const flow::FlowSnapshot& snapshot,
		const process::ProcessInfo* process,
		uint64_t resolvedProcessStartTime,
		std::optional<uint32_t> resolvedUid) const
	{
		w.WriteU64(seq);
		w.WriteU8(changeType);
		w.WriteU64(snapshot.flow_id);

		const uint32_t pid = process ? process->pid : static_cast<uint32_t>(snapshot.pid);
		const uint64_t startTime = process
			? process->start_time
			: (snapshot.process_start_time != 0 ? snapshot.process_start_time : resolvedProcessStartTime);
		const std::optional<uint32_t> effectiveUid =
			(process && process->uid.has_value())
			? process->uid
			: (snapshot.uid.has_value() ? snapshot.uid : resolvedUid);

		w.WriteU32(pid);
		w.WriteU64(startTime);
		w.WriteU8(effectiveUid.has_value() ? 1 : 0);
		w.WriteU32(effectiveUid.value_or(0));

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
