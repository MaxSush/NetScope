#include <gtest/gtest.h>

#include <config/Config.h>
#include <time/TimeUtils.h>
#include <activity/DomainEvent.h>
#include <model/IPAddress.h>
#include <cache/DnsCache.h>
#include <resolver/RdnsResolver.h>
#include <coordinator/NetworkCoordinator.h>
#include <database/SQLiteDatabase.h>
#include <schema/SchemaManager.h>
#include <persistence/PersistenceService.h>
#include <repository/AppStateRepository.h>
#include <protocol/WireProtocol.h>
#include <mapper/IpcMapper.h>
#include <connection/ReplayBuffer.h>
#include <server/IpcStreamServer.h>
#include <pipeline/LifecycleContext.h>
#include <query/ITelemetryQueryProvider.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstring>
#include <filesystem>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace
{
	using namespace netscope;
	using namespace netscope::ipc;

	struct DecodedFrame
	{
		uint32_t payloadLength = 0;
		uint8_t frameType = 0;
		std::vector<uint8_t> body;
	};

	struct DecodedDaemonHello
	{
		uint64_t instanceId = 0;
		uint16_t protocolVersion = 0;
		uint16_t schemaVersion = 0;
		uint32_t daemonPid = 0;
		uint64_t uptimeMs = 0;
		uint64_t currentSeq = 0;
		uint32_t activeFlowCount = 0;
		bool isAdmin = false;
		uint32_t clientUid = 0;
	};

	struct DecodedAck
	{
		uint64_t replayStartSeq = 0;
		uint32_t replayCount = 0;
		uint64_t replayEndSeq = 0;
	};

	struct DecodedFlowDelta
	{
		uint64_t seq = 0;
		uint8_t changeType = 0;
		uint64_t flowId = 0;
		uint32_t pid = 0;
		uint64_t processStartTime = 0;
		bool uidKnown = false;
		uint32_t uid = 0;
		flow::IPAddress srcAddr;
		uint16_t srcPort = 0;
		flow::IPAddress dstAddr;
		uint16_t dstPort = 0;
		uint8_t protocol = 0;
		uint64_t uploadBytes = 0;
		uint64_t downloadBytes = 0;
		uint64_t uploadPackets = 0;
		uint64_t downloadPackets = 0;
		uint64_t firstSeenMs = 0;
		uint64_t lastSeenMs = 0;
		uint8_t state = 0;
		uint8_t closeReason = 0;
		std::string hostname;
		uint32_t ifindex = 0;
	};

	struct DecodedProcessEvent
	{
		uint64_t seq = 0;
		uint8_t changeType = 0;
		uint32_t pid = 0;
		uint64_t startTime = 0;
		uint64_t endTime = 0;
		uint32_t parentPid = 0;
		uint64_t parentStartTime = 0;
		bool uidKnown = false;
		uint32_t uid = 0;
		std::string name;
		std::string exePath;
	};

	struct DecodedRpcError
	{
		uint64_t requestId = 0;
		uint8_t errorCode = 0;
		std::string message;
	};

	flow::IPAddress MakeIPv4(const char* dotted)
	{
		uint32_t raw = 0;
		EXPECT_EQ(inet_pton(AF_INET, dotted, &raw), 1);
		return flow::IPAddress::IPv4(raw);
	}

	flow::IPAddress MakeIPv6(const char* addrStr)
	{
		std::array<uint8_t, 16> raw{};
		EXPECT_EQ(inet_pton(AF_INET6, addrStr, raw.data()), 1);
		return flow::IPAddress::IPv6(raw);
	}

	NetworkEvent MakePacketEvent(uint32_t pid, const char* dstIp, uint16_t srcPort, uint16_t dstPort, uint64_t bytes)
	{
		NetworkEvent ev{};
		ev.pid = pid;
		ev.tid = pid;
		ev.bytes = bytes;
		ev.type = NetworkEventType::PACKET;
		ev.protocol = flow::Protocol::TCP;
		ev.direction = Direction::OUTGOING;
		ev.family = flow::AddressFamily::IPv4;
		ev.sourcePort = srcPort;
		ev.destinationPort = dstPort;
		ev.sourceAddress = MakeIPv4("10.0.0.2");
		ev.destinationAddress = MakeIPv4(dstIp);
		ev.ifindex = 2;
		return ev;
	}

	processing::FlowCreatedEvent MakeFlowCreated(
		uint64_t flowId,
		uint32_t pid,
		uint16_t srcPort,
		uint64_t bytes,
		std::optional<uint32_t> uid = std::nullopt,
		uint64_t processStartTime = 0)
	{
		const uint64_t startTime = (processStartTime != 0) ? processStartTime : (1700000000000ULL + pid);
		NetworkEvent ev = MakePacketEvent(pid, "93.184.216.34", srcPort, 443, bytes);
		flow::FlowSnapshot snap(ev);
		snap.flow_id = flowId;
		snap.process_start_time = startTime;
		snap.uid = uid;
		snap.key = flow::FlowKey::Create(snap.source, snap.destination, snap.protocol);
		snap.firstSeen = System_Clock::now();
		snap.lastSeen = snap.firstSeen;
		snap.statistics.uploadBytes = bytes;
		snap.statistics.uploadPackets = 1;
		snap.state = flow::FlowState::ACTIVE;

		process::ProcessInfo proc{};
		proc.pid = pid;
		proc.start_time = startTime;
		proc.uid = uid;
		proc.name = "curl";
		proc.exe_path = "/usr/bin/curl";

		return processing::FlowCreatedEvent{ std::move(snap), std::move(proc) };
	}

	processing::FlowUpdatedEvent MakeFlowUpdated(
		uint64_t flowId,
		uint32_t pid,
		uint16_t srcPort,
		uint64_t totalBytes,
		uint64_t processStartTime = 0,
		std::optional<uint32_t> uid = std::nullopt)
	{
		NetworkEvent ev = MakePacketEvent(pid, "93.184.216.34", srcPort, 443, totalBytes);
		flow::FlowSnapshot snap(ev);
		snap.flow_id = flowId;
		snap.process_start_time = processStartTime;
		snap.uid = uid;
		snap.key = flow::FlowKey::Create(snap.source, snap.destination, snap.protocol);
		snap.firstSeen = System_Clock::now();
		snap.lastSeen = snap.firstSeen;
		snap.statistics.uploadBytes = totalBytes;
		snap.statistics.uploadPackets = 2;
		snap.state = flow::FlowState::ACTIVE;

		return processing::FlowUpdatedEvent{ std::move(snap) };
	}

	bool ReadExact(int fd, uint8_t* dst, size_t len)
	{
		size_t offset = 0;
		while (offset < len)
		{
			ssize_t n = recv(fd, dst + offset, len - offset, 0);
			if (n > 0)
			{
				offset += static_cast<size_t>(n);
			}
			else if (n == 0)
			{
				return false; // EOF
			}
			else
			{
				if (errno == EINTR) continue;
				return false;
			}
		}
		return true;
	}

	bool SendAll(int fd, const std::vector<uint8_t>& bytes)
	{
		size_t offset = 0;
		while (offset < bytes.size())
		{
			ssize_t n = send(fd, bytes.data() + offset, bytes.size() - offset, MSG_NOSIGNAL);
			if (n > 0)
			{
				offset += static_cast<size_t>(n);
			}
			else if (n == -1 && errno == EINTR)
			{
				continue;
			}
			else
			{
				return false;
			}
		}
		return true;
	}

	std::optional<DecodedFrame> ReadFrame(int fd)
	{
		uint8_t hdr[5]{};
		if (!ReadExact(fd, hdr, 5))
		{
			return std::nullopt;
		}

		uint32_t payloadLen =
			static_cast<uint32_t>(hdr[0]) |
			(static_cast<uint32_t>(hdr[1]) << 8) |
			(static_cast<uint32_t>(hdr[2]) << 16) |
			(static_cast<uint32_t>(hdr[3]) << 24);

		if (payloadLen < 1 || payloadLen > MAX_PAYLOAD_SIZE)
		{
			return std::nullopt;
		}

		DecodedFrame frame;
		frame.payloadLength = payloadLen;
		frame.frameType = hdr[4];
		frame.body.resize(payloadLen - 1);

		if (!frame.body.empty() && !ReadExact(fd, frame.body.data(), frame.body.size()))
		{
			return std::nullopt;
		}

		return frame;
	}

	std::vector<uint8_t> BuildClientHello(uint16_t protoVersion, uint64_t fromSeq)
	{
		ByteWriter w;
		w.WriteU16(protoVersion);
		w.WriteU64(fromSeq);
		w.PrependFrameHeader(FrameType::CLIENT_HELLO);
		return w.TakeData();
	}

	std::vector<uint8_t> BuildSnapshotReq(uint64_t requestId, uint32_t flags = 0)
	{
		ByteWriter w;
		w.WriteU64(requestId);
		w.WriteU32(flags);
		w.PrependFrameHeader(FrameType::SNAPSHOT_REQ);
		return w.TakeData();
	}

	std::vector<uint8_t> BuildHistoryReq(uint64_t requestId, const query::HistoryQuery& q = {})
	{
		ByteWriter w;
		w.WriteU64(requestId);
		w.WriteU32(q.closedFlowsLimit);
		w.WriteI64(q.processHourlySinceMs);
		w.WriteU32(q.processHourlyLimit);
		w.WriteI64(q.processDailySinceMs);
		w.WriteU32(q.processDailyLimit);
		w.WriteI64(q.interfaceHourlySinceMs);
		w.WriteU32(q.interfaceHourlyLimit);
		w.WriteI64(q.interfaceDailySinceMs);
		w.WriteU32(q.interfaceDailyLimit);
		w.PrependFrameHeader(FrameType::HISTORY_REQ);
		return w.TakeData();
	}

	std::optional<DecodedDaemonHello> DecodeDaemonHello(const DecodedFrame& f)
	{
		if (f.frameType != FrameType::DAEMON_HELLO) return std::nullopt;
		ByteReader r(f.body.data(), f.body.size());
		DecodedDaemonHello h{};
		auto instanceId = r.ReadU64();
		auto proto = r.ReadU16();
		auto schema = r.ReadU16();
		auto pid = r.ReadU32();
		auto uptime = r.ReadU64();
		auto curSeq = r.ReadU64();
		auto active = r.ReadU32();
		auto isAdmin = r.ReadU8();
		auto clientUid = r.ReadU32();
		if (!instanceId || !proto || !schema || !pid || !uptime || !curSeq || !active ||
			!isAdmin || !clientUid || r.Remaining() != 0)
		{
			return std::nullopt;
		}
		h.instanceId = *instanceId;
		h.protocolVersion = *proto;
		h.schemaVersion = *schema;
		h.daemonPid = *pid;
		h.uptimeMs = *uptime;
		h.currentSeq = *curSeq;
		h.activeFlowCount = *active;
		h.isAdmin = (*isAdmin != 0);
		h.clientUid = *clientUid;
		return h;
	}

	std::optional<DecodedAck> DecodeAck(const DecodedFrame& f)
	{
		if (f.frameType != FrameType::ACK) return std::nullopt;
		ByteReader r(f.body.data(), f.body.size());
		auto startSeq = r.ReadU64();
		auto count = r.ReadU32();
		auto endSeq = r.ReadU64();
		if (!startSeq || !count || !endSeq || r.Remaining() != 0)
		{
			return std::nullopt;
		}
		return DecodedAck{ *startSeq, *count, *endSeq };
	}

	std::optional<DecodedFlowDelta> DecodeFlowDelta(const DecodedFrame& f)
	{
		if (f.frameType != FrameType::FLOW_DELTA) return std::nullopt;
		ByteReader r(f.body.data(), f.body.size());
		DecodedFlowDelta d{};
		auto seq = r.ReadU64();
		auto changeType = r.ReadU8();
		auto flowId = r.ReadU64();
		auto pid = r.ReadU32();
		auto startTime = r.ReadU64();
		auto uidKnown = r.ReadU8();
		auto uid = r.ReadU32();
		auto srcAddr = r.ReadIPAddress();
		auto srcPort = r.ReadU16();
		auto dstAddr = r.ReadIPAddress();
		auto dstPort = r.ReadU16();
		auto proto = r.ReadU8();
		auto upBytes = r.ReadU64();
		auto downBytes = r.ReadU64();
		auto upPkts = r.ReadU64();
		auto downPkts = r.ReadU64();
		auto firstSeen = r.ReadU64();
		auto lastSeen = r.ReadU64();
		auto state = r.ReadU8();
		auto closeReason = r.ReadU8();
		auto hostname = r.ReadString();
		auto ifindex = r.ReadU32();

		if (!seq || !changeType || !flowId || !pid || !startTime || !uidKnown || !uid ||
			!srcAddr || !srcPort || !dstAddr || !dstPort || !proto ||
			!upBytes || !downBytes || !upPkts || !downPkts ||
			!firstSeen || !lastSeen || !state || !closeReason ||
			!hostname || !ifindex || r.Remaining() != 0)
		{
			return std::nullopt;
		}

		d.seq = *seq;
		d.changeType = *changeType;
		d.flowId = *flowId;
		d.pid = *pid;
		d.processStartTime = *startTime;
		d.uidKnown = (*uidKnown != 0);
		d.uid = *uid;
		d.srcAddr = *srcAddr;
		d.srcPort = *srcPort;
		d.dstAddr = *dstAddr;
		d.dstPort = *dstPort;
		d.protocol = *proto;
		d.uploadBytes = *upBytes;
		d.downloadBytes = *downBytes;
		d.uploadPackets = *upPkts;
		d.downloadPackets = *downPkts;
		d.firstSeenMs = *firstSeen;
		d.lastSeenMs = *lastSeen;
		d.state = *state;
		d.closeReason = *closeReason;
		d.hostname = *hostname;
		d.ifindex = *ifindex;
		return d;
	}

	std::optional<DecodedProcessEvent> DecodeProcessEvent(const DecodedFrame& f)
	{
		if (f.frameType != FrameType::PROCESS_EVENT) return std::nullopt;
		ByteReader r(f.body.data(), f.body.size());
		DecodedProcessEvent p{};
		auto seq = r.ReadU64();
		auto change = r.ReadU8();
		auto pid = r.ReadU32();
		auto startTime = r.ReadU64();
		auto endTime = r.ReadU64();
		auto parentPid = r.ReadU32();
		auto parentStart = r.ReadU64();
		auto uidKnown = r.ReadU8();
		auto uid = r.ReadU32();
		auto name = r.ReadString();
		auto exe = r.ReadString();

		if (!seq || !change || !pid || !startTime || !endTime ||
			!parentPid || !parentStart || !uidKnown || !uid || !name || !exe || r.Remaining() != 0)
		{
			return std::nullopt;
		}

		p.seq = *seq;
		p.changeType = *change;
		p.pid = *pid;
		p.startTime = *startTime;
		p.endTime = *endTime;
		p.parentPid = *parentPid;
		p.parentStartTime = *parentStart;
		p.uidKnown = (*uidKnown != 0);
		p.uid = *uid;
		p.name = *name;
		p.exePath = *exe;
		return p;
	}

	std::optional<DecodedRpcError> DecodeRpcError(const DecodedFrame& f)
	{
		if (f.frameType != FrameType::RPC_ERROR) return std::nullopt;
		ByteReader r(f.body.data(), f.body.size());
		auto reqId = r.ReadU64();
		auto code = r.ReadU8();
		auto msg = r.ReadString();
		if (!reqId || !code || !msg || r.Remaining() != 0)
		{
			return std::nullopt;
		}
		return DecodedRpcError{ *reqId, *code, *msg };
	}

	std::optional<query::PersistedFlowRecord> ReadPersistedFlow(ByteReader& r)
	{
		auto dbFlowId = r.ReadU64();
		auto pid = r.ReadU32();
		auto procStart = r.ReadU64();
		auto uidKnown = r.ReadU8();
		auto uid = r.ReadU32();
		auto proto = r.ReadU8();
		auto iface = r.ReadString();
		auto localIp = r.ReadIPAddress();
		auto localPort = r.ReadU16();
		auto remoteIp = r.ReadIPAddress();
		auto remotePort = r.ReadU16();
		auto hostname = r.ReadString();
		auto upBytes = r.ReadU64();
		auto downBytes = r.ReadU64();
		auto upPkts = r.ReadU64();
		auto downPkts = r.ReadU64();
		auto firstSeen = r.ReadU64();
		auto lastSeen = r.ReadU64();
		auto state = r.ReadU8();
		auto closeReason = r.ReadU8();
		if (!dbFlowId || !pid || !procStart || !uidKnown || !uid || !proto ||
			!iface || !localIp || !localPort || !remoteIp || !remotePort || !hostname ||
			!upBytes || !downBytes || !upPkts || !downPkts || !firstSeen || !lastSeen ||
			!state || !closeReason)
		{
			return std::nullopt;
		}

		query::PersistedFlowRecord rec{};
		rec.dbFlowId = static_cast<int64_t>(*dbFlowId);
		rec.pid = *pid;
		rec.processStartTime = *procStart;
		rec.uid = (*uidKnown != 0) ? std::optional<uint32_t>{ *uid } : std::nullopt;
		rec.protocol = static_cast<flow::Protocol>(*proto);
		rec.interfaceName = *iface;
		rec.local = flow::Endpoint{ *localIp, *localPort };
		rec.remote = flow::Endpoint{ *remoteIp, *remotePort };
		rec.remoteHostname = *hostname;
		rec.uploadBytes = *upBytes;
		rec.downloadBytes = *downBytes;
		rec.uploadPackets = *upPkts;
		rec.downloadPackets = *downPkts;
		rec.firstSeenMs = *firstSeen;
		rec.lastSeenMs = *lastSeen;
		rec.state = static_cast<flow::FlowState>(*state);
		rec.closeReason = static_cast<CloseReason>(*closeReason);
		return rec;
	}

	struct DecodedSnapshotResult
	{
		uint64_t requestId = 0;
		bool isAdmin = false;
		uint32_t clientUid = 0;
		query::SnapshotData data;
		uint32_t chunkCount = 0;
	};

	std::optional<DecodedSnapshotResult> ReadSnapshotResponse(int fd)
	{
		DecodedSnapshotResult out{};
		uint32_t expectedIndex = 0;
		while (true)
		{
			auto f = ReadFrame(fd);
			if (!f || f->frameType != FrameType::SNAPSHOT_RESP)
			{
				return std::nullopt;
			}
			ByteReader r(f->body.data(), f->body.size());
			auto reqId = r.ReadU64();
			auto chunkIdx = r.ReadU32();
			auto isLast = r.ReadU8();
			auto instId = r.ReadU64();
			auto watermark = r.ReadU64();
			auto daemonPid = r.ReadU32();
			auto startedAt = r.ReadU64();
			auto isAdmin = r.ReadU8();
			auto clientUid = r.ReadU32();
			auto procCount = r.ReadU16();
			if (!reqId || !chunkIdx || !isLast || !instId || !watermark || !daemonPid ||
				!startedAt || !isAdmin || !clientUid || !procCount)
			{
				return std::nullopt;
			}
			if (*chunkIdx != expectedIndex)
			{
				return std::nullopt;
			}
			if (expectedIndex == 0)
			{
				out.requestId = *reqId;
				out.isAdmin = (*isAdmin != 0);
				out.clientUid = *clientUid;
				out.data.instanceId = *instId;
				out.data.committedWatermark = *watermark;
				out.data.daemonPid = *daemonPid;
				out.data.startedAtMs = *startedAt;
			}
			for (uint16_t i = 0; i < *procCount; ++i)
			{
				auto pid = r.ReadU32();
				auto startTime = r.ReadU64();
				auto endTime = r.ReadU64();
				auto parentPid = r.ReadU32();
				auto parentStart = r.ReadU64();
				auto uidKnown = r.ReadU8();
				auto uid = r.ReadU32();
				auto name = r.ReadString();
				auto exe = r.ReadString();
				if (!pid || !startTime || !endTime || !parentPid || !parentStart ||
					!uidKnown || !uid || !name || !exe)
				{
					return std::nullopt;
				}
				process::ProcessInfo p{};
				p.pid = *pid;
				p.start_time = *startTime;
				p.end_time = (*endTime == 0) ? std::nullopt : std::optional<uint64_t>{ *endTime };
				p.parent_pid = *parentPid;
				p.parent_start_time = *parentStart;
				p.uid = (*uidKnown != 0) ? std::optional<uint32_t>{ *uid } : std::nullopt;
				p.name = *name;
				p.exe_path = *exe;
				out.data.processes.push_back(std::move(p));
			}
			auto flowCount = r.ReadU16();
			if (!flowCount)
			{
				return std::nullopt;
			}
			for (uint16_t i = 0; i < *flowCount; ++i)
			{
				auto rec = ReadPersistedFlow(r);
				if (!rec) return std::nullopt;
				out.data.activeFlows.push_back(std::move(*rec));
			}
			if (r.Remaining() != 0) return std::nullopt;
			++expectedIndex;
			++out.chunkCount;
			if (*isLast != 0)
			{
				return out;
			}
		}
	}

	struct DecodedHistoryResult
	{
		uint64_t requestId = 0;
		bool isAdmin = false;
		query::HistoryData data;
		uint32_t chunkCount = 0;
	};

	std::optional<DecodedHistoryResult> ReadHistoryResponse(int fd)
	{
		DecodedHistoryResult out{};
		uint32_t expectedIndex = 0;
		while (true)
		{
			auto f = ReadFrame(fd);
			if (!f) return std::nullopt;
			if (f->frameType == FrameType::HEARTBEAT) continue;
			if (f->frameType != FrameType::HISTORY_RESP) return std::nullopt;
			ByteReader r(f->body.data(), f->body.size());
			auto reqId = r.ReadU64();
			auto chunkIdx = r.ReadU32();
			auto isLast = r.ReadU8();
			auto isAdmin = r.ReadU8();
			auto restricted = r.ReadU8();
			if (!reqId || !chunkIdx || !isLast || !isAdmin || !restricted || *chunkIdx != expectedIndex)
			{
				return std::nullopt;
			}
			if (expectedIndex == 0)
			{
				out.requestId = *reqId;
				out.isAdmin = (*isAdmin != 0);
				out.data.interfaceRollupsRestricted = (*restricted != 0);
			}
			auto closedCount = r.ReadU16();
			if (!closedCount) return std::nullopt;
			for (uint16_t i = 0; i < *closedCount; ++i)
			{
				auto rec = ReadPersistedFlow(r);
				if (!rec) return std::nullopt;
				out.data.closedFlows.push_back(std::move(*rec));
			}
			auto readProcSection = [&](std::vector<query::ProcessBandwidthRecord>& dest) -> bool
				{
					auto cnt = r.ReadU16();
					if (!cnt) return false;
					for (uint16_t i = 0; i < *cnt; ++i)
					{
						auto dbProcId = r.ReadI64();
						auto hasKey = r.ReadU8();
						auto pid = r.ReadU32();
						auto procStart = r.ReadU64();
						auto uidKnown = r.ReadU8();
						auto uid = r.ReadU32();
						auto procName = r.ReadString();
						auto bucketMs = r.ReadI64();
						auto up = r.ReadU64();
						auto down = r.ReadU64();
						auto flows = r.ReadU64();
						if (!dbProcId || !hasKey || !pid || !procStart || !uidKnown || !uid ||
							!procName || !bucketMs || !up || !down || !flows)
						{
							return false;
						}
						query::ProcessBandwidthRecord rec{};
						rec.dbProcessId = *dbProcId;
						if (*hasKey != 0)
						{
							rec.pid = *pid;
							rec.processStartTime = *procStart;
						}
						rec.uid = (*uidKnown != 0) ? std::optional<uint32_t>{ *uid } : std::nullopt;
						if (!procName->empty())
						{
							rec.processName = *procName;
						}
						rec.bucketTimestampMs = *bucketMs;
						rec.uploadBytes = *up;
						rec.downloadBytes = *down;
						rec.flowCount = *flows;
						dest.push_back(std::move(rec));
					}
					return true;
				};
			if (!readProcSection(out.data.processHourly) || !readProcSection(out.data.processDaily))
			{
				return std::nullopt;
			}
			auto readIfaceSection = [&](std::vector<query::InterfaceBandwidthRecord>& dest) -> bool
				{
					auto cnt = r.ReadU16();
					if (!cnt) return false;
					for (uint16_t i = 0; i < *cnt; ++i)
					{
						auto name = r.ReadString();
						auto bucketMs = r.ReadI64();
						auto txB = r.ReadU64();
						auto rxB = r.ReadU64();
						auto txP = r.ReadU64();
						auto rxP = r.ReadU64();
						if (!name || !bucketMs || !txB || !rxB || !txP || !rxP) return false;
						dest.push_back(query::InterfaceBandwidthRecord{ *name, *bucketMs, *txB, *rxB, *txP, *rxP });
					}
					return true;
				};
			if (!readIfaceSection(out.data.interfaceHourly) || !readIfaceSection(out.data.interfaceDaily) ||
				r.Remaining() != 0)
			{
				return std::nullopt;
			}
			++expectedIndex;
			++out.chunkCount;
			if (*isLast != 0)
			{
				return out;
			}
		}
	}

	int ConnectToSocketWithRetry(const std::string& path, int timeoutMs = 2000)
	{
		auto deadline = Steady_Clock::now() + Milliseconds(timeoutMs);
		while (Steady_Clock::now() < deadline)
		{
			int fd = socket(AF_UNIX, SOCK_STREAM, 0);
			if (fd < 0) return -1;

			struct timeval tv {};
			tv.tv_sec = 5;
			tv.tv_usec = 0;
			setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
			setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

			struct sockaddr_un addr {};
			addr.sun_family = AF_UNIX;
			std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);

			if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0)
			{
				return fd;
			}
			close(fd);
			std::this_thread::sleep_for(Milliseconds(10));
		}
		return -1;
	}

	std::string UniqueSocketPath(const char* name)
	{
		static std::atomic<int> counter{ 0 };
		return "/tmp/netscope_test_" + std::string(name) + "_" +
			std::to_string(getpid()) + "_" + std::to_string(counter.fetch_add(1)) + ".sock";
	}
}

// ───────────────────────────────────────────────────────────────────────────
// 1. WireProtocol unit tests
// ───────────────────────────────────────────────────────────────────────────
TEST(WireProtocolTest, RoundTripIntegersStringsAndIPAddresses)
{
	ByteWriter w;
	w.WriteU8(0xAA);
	w.WriteU16(0x1234);
	w.WriteU32(0xDEADBEEF);
	w.WriteU64(0x0123456789ABCDEFULL);
	w.WriteString("example.org");
	w.WriteIPAddress(MakeIPv4("192.168.10.42"));
	w.WriteIPAddress(MakeIPv6("2001:db8::1"));
	w.PrependFrameHeader(FrameType::FLOW_DELTA);

	const auto& buf = w.Data();
	ASSERT_GT(buf.size(), FRAME_HEADER_SIZE);

	ByteReader hdrReader(buf.data(), buf.size());
	auto payloadLen = hdrReader.ReadU32();
	auto frameType = hdrReader.ReadU8();
	ASSERT_TRUE(payloadLen.has_value());
	ASSERT_TRUE(frameType.has_value());
	EXPECT_EQ(*frameType, FrameType::FLOW_DELTA);
	EXPECT_EQ(*payloadLen, buf.size() - 4);

	EXPECT_EQ(hdrReader.ReadU8(), 0xAA);
	EXPECT_EQ(hdrReader.ReadU16(), 0x1234);
	EXPECT_EQ(hdrReader.ReadU32(), 0xDEADBEEFU);
	EXPECT_EQ(hdrReader.ReadU64(), 0x0123456789ABCDEFULL);
	EXPECT_EQ(hdrReader.ReadString(), "example.org");

	auto ipv4 = hdrReader.ReadIPAddress();
	ASSERT_TRUE(ipv4.has_value());
	EXPECT_EQ(ipv4->ToString(), "192.168.10.42");

	auto ipv6 = hdrReader.ReadIPAddress();
	ASSERT_TRUE(ipv6.has_value());
	EXPECT_EQ(ipv6->ToString(), "2001:db8::1");

	EXPECT_EQ(hdrReader.Remaining(), 0u);
}

TEST(WireProtocolTest, StringTruncationAndUnderflowGuards)
{
	std::string oversized(MAX_STRING_LENGTH + 50, 'x');
	ByteWriter w;
	w.WriteString(oversized);

	ByteReader r(w.Data().data(), w.Data().size());
	auto str = r.ReadString();
	ASSERT_TRUE(str.has_value());
	EXPECT_EQ(str->size(), MAX_STRING_LENGTH);
	EXPECT_EQ(r.Remaining(), 0u);

	EXPECT_FALSE(r.ReadU8().has_value());
	EXPECT_FALSE(r.ReadU16().has_value());
	EXPECT_FALSE(r.ReadU32().has_value());
	EXPECT_FALSE(r.ReadU64().has_value());
	EXPECT_FALSE(r.ReadIPAddress().has_value());
}

// ───────────────────────────────────────────────────────────────────────────
// 2. ReplayBuffer dual-bound validation, eviction & gap safety
// ───────────────────────────────────────────────────────────────────────────
TEST(ReplayBufferTest, DualBoundValidationAndContiguity)
{
	ReplayBuffer buf(4, 1024);

	for (uint64_t s = 1; s <= 4; ++s)
	{
		buf.Push(SerializedFrame{ s, std::nullopt, { 1, 2, 3, 4 }, {} });
	}

	EXPECT_EQ(buf.OldestSeq(), 1u);
	EXPECT_EQ(buf.NewestSeq(), 4u);
	EXPECT_FALSE(buf.HasGap());

	// Upper bound: future sequence rejected
	EXPECT_EQ(buf.ValidateAndReplay(5, 4).status, ReplayStatus::INVALID_SEQ);
	// Overflow guard
	EXPECT_EQ(buf.ValidateAndReplay(UINT64_MAX, 4).status, ReplayStatus::INVALID_SEQ);
	// Already caught up
	EXPECT_EQ(buf.ValidateAndReplay(4, 4).status, ReplayStatus::EMPTY);

	// from_seq = 0 replays all 1..4
	{
		auto res = buf.ValidateAndReplay(0, 4);
		ASSERT_EQ(res.status, ReplayStatus::OK);
		ASSERT_EQ(res.frames.size(), 4u);
		EXPECT_EQ(res.frames.front()->seq, 1u);
		EXPECT_EQ(res.frames.back()->seq, 4u);
	}

	// Evict 1 and 2 via maxEntries=4
	buf.Push(SerializedFrame{ 5, std::nullopt, { 1, 2, 3, 4 }, {} });
	buf.Push(SerializedFrame{ 6, std::nullopt, { 1, 2, 3, 4 }, {} });
	EXPECT_EQ(buf.OldestSeq(), 3u);

	// Stale from_seq = 1 needs seq 2 (< OldestSeq 3) -> TOO_OLD
	auto stale = buf.ValidateAndReplay(1, 6);
	EXPECT_EQ(stale.status, ReplayStatus::TOO_OLD);
	EXPECT_EQ(stale.oldestAvailableSeq, 3u);

	// Exact boundary: from_seq = 2 needs seq 3 (== OldestSeq 3) -> OK
	auto boundary = buf.ValidateAndReplay(2, 6);
	ASSERT_EQ(boundary.status, ReplayStatus::OK);
	ASSERT_EQ(boundary.frames.size(), 4u);
	EXPECT_EQ(boundary.frames.front()->seq, 3u);

	// Pushing non-contiguous seq (gap at 7) invalidates pre-gap frames
	buf.Push(SerializedFrame{ 8, std::nullopt, { 1, 2, 3, 4 }, {} });
	EXPECT_FALSE(buf.HasGap());
	EXPECT_EQ(buf.OldestSeq(), 8u);
	EXPECT_EQ(buf.ValidateAndReplay(6, 8).status, ReplayStatus::TOO_OLD);
}

// ───────────────────────────────────────────────────────────────────────────
// 3. NetworkCoordinator concurrent ordered publication
// ───────────────────────────────────────────────────────────────────────────
TEST(NetworkCoordinatorTest, ConcurrentPublicationStrictMonotonicity)
{
	class RecordingSubscriber : public core::IOrderedEventSubscriber
	{
	public:
		void OnOrderedEvent(const processing::SequencedEvent& event) override
		{
			seqs.push_back(event.seq);
		}
		std::vector<uint64_t> seqs;
	};

	processing::NetworkCoordinator coordinator;
	RecordingSubscriber sub;
	coordinator.SubscribeOrdered(sub);

	constexpr int kCount = 500;

	std::thread t1([&]()
		{
			for (int i = 0; i < kCount; ++i)
			{
				NetworkEvent ev = MakePacketEvent(100, "1.1.1.1", 50000 + i, 443, 64);
				processing::ProcessingContext ctx(ev);
				flow::FlowSnapshot snap(ev);
				snap.flow_id = static_cast<uint64_t>(i + 1);
				snap.key = flow::FlowKey::Create(snap.source, snap.destination, snap.protocol);
				snap.firstSeen = System_Clock::now();
				snap.lastSeen = snap.firstSeen;
				ctx.flow = flow::FlowResult{ snap, flow::FlowChange::UPDATED };
				coordinator.Coordinate(ctx);
			}
		});

	std::thread t2([&]()
		{
			for (int i = 0; i < kCount; ++i)
			{
				NetworkEvent ev = MakePacketEvent(200, "8.8.8.8", 40000 + i, 53, 32);
				processing::LifecycleContext ctx(Steady_Clock::now());
				flow::FlowSnapshot snap(ev);
				snap.flow_id = static_cast<uint64_t>(kCount + i + 1);
				snap.key = flow::FlowKey::Create(snap.source, snap.destination, snap.protocol);
				snap.firstSeen = System_Clock::now();
				snap.lastSeen = snap.firstSeen;
				snap.state = flow::FlowState::IDLE;
				ctx.flowChanges.push_back(flow::FlowResult{ snap, flow::FlowChange::IDLE });
				coordinator.Coordinate(ctx);
			}
		});

	t1.join();
	t2.join();

	ASSERT_EQ(sub.seqs.size(), static_cast<size_t>(2 * kCount));
	for (size_t i = 0; i < sub.seqs.size(); ++i)
	{
		EXPECT_EQ(sub.seqs[i], static_cast<uint64_t>(i + 1));
	}
}

// ───────────────────────────────────────────────────────────────────────────
// 4. PersistenceService Watermark & Optimize() Coalescing
// ───────────────────────────────────────────────────────────────────────────
TEST(PersistenceServiceWatermarkTest, CoalescedFlowUpdatesAdvanceWatermarkCorrectly)
{
	Config cfg;
	cfg.persistenceBatchSize = 10;
	cfg.persistenceBatchDelay = Milliseconds(25);
	Config::Initialize(cfg);

	storage::SQLiteDatabase db;
	ASSERT_TRUE(static_cast<bool>(db.Open(":memory:")));
	storage::SchemaManager schema;
	ASSERT_TRUE(static_cast<bool>(schema.Initialize(db)));

	storage::AppStateRepository appState(db);
	ASSERT_TRUE(static_cast<bool>(appState.Set("instance_id", "9999")));
	ASSERT_TRUE(static_cast<bool>(appState.Set("committed_watermark", "0")));

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	// Push FlowCreated(seq=1), FlowUpdated(seq=2), FlowUpdated(seq=3) on the SAME flow
	// Optimize() merges seq=2,3 into FlowCreated(seq=1); watermark MUST still commit as "3"
	persistence.OnOrderedEvent(processing::SequencedEvent{ 1, MakeFlowCreated(1, 1001, 51000, 100) });
	persistence.OnOrderedEvent(processing::SequencedEvent{ 2, MakeFlowUpdated(1, 1001, 51000, 300) });
	persistence.OnOrderedEvent(processing::SequencedEvent{ 3, MakeFlowUpdated(1, 1001, 51000, 750) });

	persistence.Run();

	auto wm = appState.Get("committed_watermark");
	ASSERT_TRUE(wm.has_value());
	EXPECT_EQ(*wm, "3");

	// Verify persisted flow bytes reflect seq=3
	std::unique_ptr<storage::Statement> stmt;
	ASSERT_TRUE(static_cast<bool>(db.Prepare("SELECT upload_bytes FROM flows LIMIT 1;", stmt)));
	ASSERT_EQ(stmt->Execute(), storage::StepResult::ROW);
	EXPECT_EQ(stmt->GetInt64(0), 750u);
}

TEST(PersistenceServiceWatermarkTest, FailedPersistDoesNotAdvanceWatermark)
{
	Config cfg;
	cfg.persistenceBatchSize = 10;
	cfg.persistenceBatchDelay = Milliseconds(20);
	Config::Initialize(cfg);

	storage::SQLiteDatabase db;
	ASSERT_TRUE(static_cast<bool>(db.Open(":memory:")));
	storage::SchemaManager schema;
	ASSERT_TRUE(static_cast<bool>(schema.Initialize(db)));

	storage::AppStateRepository appState(db);
	ASSERT_TRUE(static_cast<bool>(appState.Set("committed_watermark", "0")));

	hostname::DnsCache dnsCache;
	hostname::RdnsResolver rdns(dnsCache);
	storage::PersistenceService persistence(db, dnsCache, rdns);

	// FlowUpdated without prior FlowCreated has uncached pid -> Persist fails & rolls back
	persistence.OnOrderedEvent(processing::SequencedEvent{ 42, MakeFlowUpdated(9, 9999, 55555, 100) });
	persistence.Run();

	auto wm = appState.Get("committed_watermark");
	ASSERT_TRUE(wm.has_value());
	EXPECT_EQ(*wm, "0");
}

// ───────────────────────────────────────────────────────────────────────────
// 5. Full IpcStreamServer Integration Tests (Task 14 Scenarios)
// ───────────────────────────────────────────────────────────────────────────
class IpcStreamServerTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		std::signal(SIGPIPE, SIG_IGN);
		m_sockPath = UniqueSocketPath("ipc");

		Config cfg;
		cfg.socketPath = m_sockPath;
		cfg.heartbeatInterval = Seconds(1);
		cfg.ipcQueueCapacity = 32768;
		Config::Initialize(cfg);
	}

	void TearDown() override
	{
		if (m_server)
		{
			m_server->Stop();
		}
		if (m_serverThread.joinable())
		{
			m_serverThread.join();
		}
		std::filesystem::remove(m_sockPath);
	}

	void StartServer(
		size_t queueCapacity = 32768,
		uint64_t instanceId = 0xCAFEBABE12345678ULL,
		query::ITelemetryQueryProvider* queryProvider = nullptr,
		LiveFlowsSnapshotFn liveFlowsFn = {},
		PeerCredResolverFn peerCredFn = [](int) -> std::optional<PeerCredentials>
		{
			return PeerCredentials{ 0, 1234, true };
		})
	{
		m_instanceId = instanceId;
		m_server = std::make_unique<IpcStreamServer>(
			m_dnsCache,
			m_sockPath,
			m_instanceId,
			static_cast<uint32_t>(getpid()),
			queueCapacity,
			queryProvider,
			std::move(liveFlowsFn),
			std::move(peerCredFn));
		m_server->SetActiveFlowCount(7);
		m_serverThread = std::thread([this]() { m_server->Run(); });
	}

	void StartServerRealPeerCred(
		size_t queueCapacity = 32768,
		query::ITelemetryQueryProvider* queryProvider = nullptr,
		LiveFlowsSnapshotFn liveFlowsFn = {})
	{
		m_instanceId = 0xCAFEBABE12345678ULL;
		m_server = std::make_unique<IpcStreamServer>(
			m_dnsCache,
			m_sockPath,
			m_instanceId,
			static_cast<uint32_t>(getpid()),
			queueCapacity,
			queryProvider,
			std::move(liveFlowsFn),
			PeerCredResolverFn{});
		m_server->SetActiveFlowCount(7);
		m_serverThread = std::thread([this]() { m_server->Run(); });
	}

	std::string m_sockPath;
	uint64_t m_instanceId = 0;
	hostname::DnsCache m_dnsCache;
	std::unique_ptr<IpcStreamServer> m_server;
	std::thread m_serverThread;
};

// Task 14 items 1, 2, 3, 4, 5, 6
TEST_F(IpcStreamServerTest, HandshakeFlowDeltaProcessEventAndHeartbeat)
{
	m_dnsCache.Insert(MakeIPv4("93.184.216.34"), "example.com", hostname::ResolutionSource::SNI, Seconds(60));
	StartServer();

	int fd = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd, 0);

	// 1-2. Read and validate DAEMON_HELLO
	auto helloFrame = ReadFrame(fd);
	ASSERT_TRUE(helloFrame.has_value());
	auto hello = DecodeDaemonHello(*helloFrame);
	ASSERT_TRUE(hello.has_value());
	EXPECT_EQ(hello->instanceId, m_instanceId);
	EXPECT_EQ(hello->protocolVersion, PROTOCOL_VERSION);
	EXPECT_EQ(hello->schemaVersion, IPC_SCHEMA_VERSION);
	EXPECT_EQ(hello->daemonPid, static_cast<uint32_t>(getpid()));
	EXPECT_EQ(hello->activeFlowCount, 7u);
	EXPECT_TRUE(hello->isAdmin);
	EXPECT_EQ(hello->clientUid, 0u);

	// 3. Send CLIENT_HELLO(from_seq = 0)
	ASSERT_TRUE(SendAll(fd, BuildClientHello(PROTOCOL_VERSION, 0)));

	// 4. Receive ACK
	auto ackFrame = ReadFrame(fd);
	ASSERT_TRUE(ackFrame.has_value());
	auto ack = DecodeAck(*ackFrame);
	ASSERT_TRUE(ack.has_value());
	EXPECT_EQ(ack->replayStartSeq, 0u);
	EXPECT_EQ(ack->replayCount, 0u);
	EXPECT_EQ(ack->replayEndSeq, 0u);

	// Publish seq 1 (FlowCreated), seq 2 (FlowUpdated), seq 3 (ProcessClosed)
	m_server->OnOrderedEvent(processing::SequencedEvent{ 1, MakeFlowCreated(10, 1234, 50001, 256) });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 2, MakeFlowUpdated(10, 1234, 50001, 1024) });

	process::ProcessInfo closedProc{};
	closedProc.pid = 1234;
	closedProc.start_time = 1700000001234ULL;
	closedProc.end_time = 1700000009999ULL;
	closedProc.name = "curl";
	closedProc.exe_path = "/usr/bin/curl";
	m_server->OnOrderedEvent(processing::SequencedEvent{ 3, processing::ProcessClosedEvent{ closedProc } });

	uint64_t prevSeq = 0;

	// Read seq 1 (FLOW_DELTA CREATED)
	auto f1 = ReadFrame(fd);
	ASSERT_TRUE(f1.has_value());
	auto d1 = DecodeFlowDelta(*f1);
	ASSERT_TRUE(d1.has_value());
	EXPECT_EQ(d1->seq, 1u);
	EXPECT_GT(d1->seq, prevSeq);
	prevSeq = d1->seq;
	EXPECT_EQ(d1->changeType, FlowChangeType::CREATED);
	EXPECT_EQ(d1->flowId, 10u);
	EXPECT_EQ(d1->pid, 1234u);
	EXPECT_EQ(d1->processStartTime, 1700000001234ULL);
	EXPECT_FALSE(d1->uidKnown);
	EXPECT_EQ(d1->dstAddr.ToString(), "93.184.216.34");
	EXPECT_EQ(d1->hostname, "example.com");
	EXPECT_EQ(d1->uploadBytes, 256u);

	// Read seq 2 (FLOW_DELTA UPDATED) -- processStartTime is carried over from tracked state!
	auto f2 = ReadFrame(fd);
	ASSERT_TRUE(f2.has_value());
	auto d2 = DecodeFlowDelta(*f2);
	ASSERT_TRUE(d2.has_value());
	EXPECT_EQ(d2->seq, 2u);
	EXPECT_GT(d2->seq, prevSeq);
	prevSeq = d2->seq;
	EXPECT_EQ(d2->changeType, FlowChangeType::UPDATED);
	EXPECT_EQ(d2->processStartTime, 1700000001234ULL);
	EXPECT_EQ(d2->uploadBytes, 1024u);

	// Read seq 3 (PROCESS_EVENT CLOSED)
	auto f3 = ReadFrame(fd);
	ASSERT_TRUE(f3.has_value());
	auto p3 = DecodeProcessEvent(*f3);
	ASSERT_TRUE(p3.has_value());
	EXPECT_EQ(p3->seq, 3u);
	EXPECT_GT(p3->seq, prevSeq);
	EXPECT_EQ(p3->changeType, ProcessChangeType::CLOSED);
	EXPECT_EQ(p3->pid, 1234u);
	EXPECT_EQ(p3->parentPid, 0u);
	EXPECT_EQ(p3->parentStartTime, 0u);
	EXPECT_EQ(p3->name, "curl");
	EXPECT_EQ(p3->exePath, "/usr/bin/curl");

	// Read HEARTBEAT (config interval = 1s in fixture)
	auto hb = ReadFrame(fd);
	ASSERT_TRUE(hb.has_value());
	EXPECT_EQ(hb->frameType, FrameType::HEARTBEAT);
	ByteReader hbr(hb->body.data(), hb->body.size());
	EXPECT_EQ(hbr.ReadU64(), 3u);
	EXPECT_EQ(hbr.ReadU32(), 7u);
	EXPECT_EQ(hbr.Remaining(), 0u);

	close(fd);
}

// Task 14 item 7 + replay-to-live handoff concurrency
TEST_F(IpcStreamServerTest, DisconnectReconnectWithReplayAndPreFlushZeroSeq)
{
	StartServer();

	// Publish seq 1..3 BEFORE client even sends CLIENT_HELLO (verifies from_seq=0 replays 1..3!)
	m_server->OnOrderedEvent(processing::SequencedEvent{ 1, MakeFlowCreated(1, 101, 50001, 100) });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 2, MakeFlowUpdated(1, 101, 50001, 200) });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 3, MakeFlowUpdated(1, 101, 50001, 300) });

	// Connect client 1 with from_seq = 0
	int fd1 = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd1, 0);
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd1)).has_value());
	ASSERT_TRUE(SendAll(fd1, BuildClientHello(PROTOCOL_VERSION, 0)));

	auto ack1 = ReadFrame(fd1);
	ASSERT_TRUE(ack1.has_value());
	ASSERT_EQ(ack1->frameType, FrameType::ACK);

	// Wait through seq 3 (skip heartbeats if any)
	uint64_t lastSeenSeq = 0;
	while (lastSeenSeq < 3)
	{
		auto f = ReadFrame(fd1);
		ASSERT_TRUE(f.has_value());
		if (f->frameType == FrameType::FLOW_DELTA)
		{
			auto d = DecodeFlowDelta(*f);
			ASSERT_TRUE(d.has_value());
			EXPECT_EQ(d->seq, lastSeenSeq + 1);
			lastSeenSeq = d->seq;
		}
	}
	close(fd1);

	// While disconnected, daemon emits seq 4..7
	for (uint64_t s = 4; s <= 7; ++s)
	{
		m_server->OnOrderedEvent(processing::SequencedEvent{ s, MakeFlowUpdated(1, 101, 50001, s * 100) });
	}
	std::this_thread::sleep_for(Milliseconds(150));

	// Reconnect and request replay from_seq = 3
	int fd2 = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd2, 0);
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd2)).has_value());
	ASSERT_TRUE(SendAll(fd2, BuildClientHello(PROTOCOL_VERSION, 3)));

	auto ack2 = ReadFrame(fd2);
	ASSERT_TRUE(ack2.has_value());
	auto decAck2 = DecodeAck(*ack2);
	ASSERT_TRUE(decAck2.has_value());
	EXPECT_EQ(decAck2->replayStartSeq, 4u);
	EXPECT_EQ(decAck2->replayCount, 4u);
	EXPECT_EQ(decAck2->replayEndSeq, 7u);

	// Publish seq 8 concurrently during/after replay handoff
	m_server->OnOrderedEvent(processing::SequencedEvent{ 8, MakeFlowUpdated(1, 101, 50001, 800) });

	// Verify exact contiguous sequence 4, 5, 6, 7, 8 with no gaps or duplicates
	uint64_t expected = 4;
	while (expected <= 8)
	{
		auto f = ReadFrame(fd2);
		ASSERT_TRUE(f.has_value());
		if (f->frameType == FrameType::HEARTBEAT) continue;
		ASSERT_EQ(f->frameType, FrameType::FLOW_DELTA);
		auto d = DecodeFlowDelta(*f);
		ASSERT_TRUE(d.has_value());
		EXPECT_EQ(d->seq, expected);
		expected++;
	}

	close(fd2);
}

// Task 14 item 8: ERR_SEQ_TOO_OLD (evicted + future sequence)
TEST_F(IpcStreamServerTest, ErrSeqTooOldOnEvictionAndFutureSeq)
{
	StartServer(32768);

	// Push > 16384 events in chunks so IPC thread drains queue into ReplayBuffer without queue overflow
	constexpr uint64_t kTotal = 16500;
	for (uint64_t s = 1; s <= kTotal; ++s)
	{
		m_server->OnOrderedEvent(processing::SequencedEvent{ s, MakeFlowUpdated(1, 101, 50001, s) });
		if (s % 4000 == 0)
		{
			std::this_thread::sleep_for(Milliseconds(120));
		}
	}
	std::this_thread::sleep_for(Milliseconds(200));

	// 1. Stale from_seq = 1 (evicted from 16384-entry ReplayBuffer)
	{
		int fd = ConnectToSocketWithRetry(m_sockPath);
		ASSERT_GE(fd, 0);
		ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd)).has_value());
		ASSERT_TRUE(SendAll(fd, BuildClientHello(PROTOCOL_VERSION, 1)));

		auto err = ReadFrame(fd);
		ASSERT_TRUE(err.has_value());
		EXPECT_EQ(err->frameType, FrameType::ERR_SEQ_TOO_OLD);
		ByteReader r(err->body.data(), err->body.size());
		auto oldest = r.ReadU64();
		ASSERT_TRUE(oldest.has_value());
		EXPECT_GT(*oldest, 1u);
		EXPECT_EQ(r.Remaining(), 0u);

		// Server must disconnect after ERR_SEQ_TOO_OLD
		EXPECT_FALSE(ReadFrame(fd).has_value());
		close(fd);
	}

	// 2. Future sequence (from_seq > current_seq) rejected cleanly (also guards UAF fix!)
	{
		int fd = ConnectToSocketWithRetry(m_sockPath);
		ASSERT_GE(fd, 0);
		ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd)).has_value());
		ASSERT_TRUE(SendAll(fd, BuildClientHello(PROTOCOL_VERSION, kTotal + 9999)));

		auto err = ReadFrame(fd);
		ASSERT_TRUE(err.has_value());
		EXPECT_EQ(err->frameType, FrameType::ERR_SEQ_TOO_OLD);
		EXPECT_FALSE(ReadFrame(fd).has_value());
		close(fd);
	}
}

// Task 14 item 9: ERR_VERSION
TEST_F(IpcStreamServerTest, ErrVersionOnProtocolMismatch)
{
	StartServer();

	int fd = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd, 0);
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd)).has_value());

	ASSERT_TRUE(SendAll(fd, BuildClientHello(PROTOCOL_VERSION + 99, 0)));

	auto err = ReadFrame(fd);
	ASSERT_TRUE(err.has_value());
	EXPECT_EQ(err->frameType, FrameType::ERR_VERSION);
	ByteReader r(err->body.data(), err->body.size());
	EXPECT_EQ(r.ReadU16(), PROTOCOL_VERSION);
	ASSERT_TRUE(r.ReadU16().has_value());
	EXPECT_EQ(r.Remaining(), 0u);

	// Server must close connection without crashing
	EXPECT_FALSE(ReadFrame(fd).has_value());
	close(fd);
}

// Task 14 item 10: Unknown frames skipped without disconnect
TEST_F(IpcStreamServerTest, UnknownFrameSkippedWithoutDisconnect)
{
	StartServer();

	int fd = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd, 0);
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd)).has_value());
	ASSERT_TRUE(SendAll(fd, BuildClientHello(PROTOCOL_VERSION, 0)));
	ASSERT_EQ(ReadFrame(fd)->frameType, FrameType::ACK);

	// Send an unknown frame type (0x7F) from client to server while LIVE
	ByteWriter unknown;
	unknown.WriteU32(0x11223344);
	unknown.WriteString("future_extension");
	unknown.PrependFrameHeader(0x7F);
	ASSERT_TRUE(SendAll(fd, unknown.TakeData()));

	// Server must stay connected and deliver next FLOW_DELTA
	std::this_thread::sleep_for(Milliseconds(50));
	m_server->OnOrderedEvent(processing::SequencedEvent{ 1, MakeFlowCreated(55, 2222, 60000, 512) });

	auto f = ReadFrame(fd);
	ASSERT_TRUE(f.has_value());
	if (f->frameType == FrameType::HEARTBEAT)
	{
		f = ReadFrame(fd);
		ASSERT_TRUE(f.has_value());
	}
	EXPECT_EQ(f->frameType, FrameType::FLOW_DELTA);
	auto d = DecodeFlowDelta(*f);
	ASSERT_TRUE(d.has_value());
	EXPECT_EQ(d->flowId, 55u);

	close(fd);
}

// Overflow -> RESYNC_REQUIRED + disconnect
TEST_F(IpcStreamServerTest, QueueOverflowSendsResyncRequiredAndDisconnects)
{
	StartServer(/*queueCapacity=*/4);

	int fd = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd, 0);
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd)).has_value());
	ASSERT_TRUE(SendAll(fd, BuildClientHello(PROTOCOL_VERSION, 0)));
	ASSERT_EQ(ReadFrame(fd)->frameType, FrameType::ACK);

	// Wait slightly so server enters epoll_wait(100ms), then push > capacity events at once
	std::this_thread::sleep_for(Milliseconds(20));
	for (uint64_t s = 1; s <= 128; ++s)
	{
		m_server->OnOrderedEvent(processing::SequencedEvent{ s, MakeFlowUpdated(1, 101, 50001, s) });
	}

	bool sawResync = false;
	while (auto f = ReadFrame(fd))
	{
		if (f->frameType == FrameType::RESYNC_REQUIRED)
		{
			sawResync = true;
			ByteReader r(f->body.data(), f->body.size());
			EXPECT_EQ(r.ReadU8(), ResyncReason::QUEUE_OVERFLOW);
			break;
		}
	}
	EXPECT_TRUE(sawResync);
	EXPECT_FALSE(ReadFrame(fd).has_value());
	close(fd);
}

// Slow client (> 64 KiB pending buffer) is disconnected without starving healthy clients
TEST_F(IpcStreamServerTest, SlowClientEvictedWithoutDroppingFastClient)
{
	// Long hostname increases frame size (~200 bytes) to fill socket + 64KiB buffer quickly
	m_dnsCache.Insert(MakeIPv4("93.184.216.34"), std::string(180, 'a'), hostname::ResolutionSource::SNI, Seconds(60));
	StartServer(32768);

	int slowFd = ConnectToSocketWithRetry(m_sockPath);
	int fastFd = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(slowFd, 0);
	ASSERT_GE(fastFd, 0);

	// Handshake both
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(slowFd)).has_value());
	ASSERT_TRUE(SendAll(slowFd, BuildClientHello(PROTOCOL_VERSION, 0)));
	ASSERT_EQ(ReadFrame(slowFd)->frameType, FrameType::ACK);

	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fastFd)).has_value());
	ASSERT_TRUE(SendAll(fastFd, BuildClientHello(PROTOCOL_VERSION, 0)));
	ASSERT_EQ(ReadFrame(fastFd)->frameType, FrameType::ACK);

	// Fast client drains continuously in a reader thread; slow client stops reading completely
	std::atomic<uint64_t> fastCount{ 0 };
	std::thread reader([&]()
		{
			while (auto f = ReadFrame(fastFd))
			{
				if (f->frameType == FrameType::FLOW_DELTA)
				{
					fastCount.fetch_add(1);
				}
			}
		});

	constexpr uint64_t kBurst = 6000; // ~1.8 MiB > Linux AF_UNIX sndbuf + 64 KiB
	for (uint64_t s = 1; s <= kBurst; ++s)
	{
		m_server->OnOrderedEvent(processing::SequencedEvent{ s, MakeFlowUpdated(1, 101, 50001, s) });
		if (s % 250 == 0)
		{
			std::this_thread::sleep_for(Milliseconds(5));
		}
	}

	auto deadline = Steady_Clock::now() + Seconds(5);
	while (fastCount.load() < kBurst && Steady_Clock::now() < deadline)
	{
		std::this_thread::sleep_for(Milliseconds(20));
	}
	EXPECT_EQ(fastCount.load(), kBurst);

	// Slow client should eventually hit EOF after server closed it (may read buffered frames first)
	while (ReadFrame(slowFd).has_value()) {}
	close(slowFd);

	// Fast client socket closed cleanly during TearDown
	shutdown(fastFd, SHUT_RDWR);
	close(fastFd);
	reader.join();
}

TEST(WireProtocolTest, IpcV4ProcessEventAndFlowDeltaRoundTrip)
{
	EXPECT_EQ(IPC_SCHEMA_VERSION, 4u);

	hostname::DnsCache dnsCache;
	IpcMapper mapper(dnsCache);

	auto decodeRawFrame = [](const std::vector<uint8_t>& bytes) -> DecodedFrame
	{
		ByteReader hdr(bytes.data(), bytes.size());
		auto len = hdr.ReadU32();
		auto type = hdr.ReadU8();
		EXPECT_TRUE(len.has_value());
		EXPECT_TRUE(type.has_value());
		DecodedFrame f;
		f.payloadLength = *len;
		f.frameType = *type;
		f.body.assign(bytes.begin() + 5, bytes.end());
		return f;
	};

	// Root process CREATED -> (0, 0) parent, end_time = 0, explicit UID 0
	process::ProcessInfo rootProc{ 5000, 100, std::nullopt, "spotify", "/usr/share/spotify/spotify", 0, 0, 0u };
	auto rawRoot = mapper.Serialize(processing::SequencedEvent{ 1, processing::ProcessDiscoveredEvent{ rootProc } });
	auto decRoot = DecodeProcessEvent(decodeRawFrame(rawRoot));
	ASSERT_TRUE(decRoot.has_value());
	EXPECT_EQ(decRoot->seq, 1u);
	EXPECT_EQ(decRoot->changeType, ProcessChangeType::CREATED);
	EXPECT_EQ(decRoot->pid, 5000u);
	EXPECT_EQ(decRoot->startTime, 100u);
	EXPECT_EQ(decRoot->endTime, 0u);
	EXPECT_EQ(decRoot->parentPid, 0u);
	EXPECT_EQ(decRoot->parentStartTime, 0u);
	EXPECT_TRUE(decRoot->uidKnown);
	EXPECT_EQ(decRoot->uid, 0u);
	EXPECT_EQ(decRoot->name, "spotify");
	EXPECT_EQ(decRoot->exePath, "/usr/share/spotify/spotify");

	// Child process CREATED & CLOSED -> uniform payload preserves parent identity + UID 1000
	process::ProcessInfo childProc{ 5120, 300, std::nullopt, "spotify", "/usr/share/spotify/spotify", 5000, 100, 1000u };
	auto rawChildCreated = mapper.Serialize(processing::SequencedEvent{ 2, processing::ProcessDiscoveredEvent{ childProc } });
	auto decChildCreated = DecodeProcessEvent(decodeRawFrame(rawChildCreated));
	ASSERT_TRUE(decChildCreated.has_value());
	EXPECT_EQ(decChildCreated->changeType, ProcessChangeType::CREATED);
	EXPECT_EQ(decChildCreated->pid, 5120u);
	EXPECT_EQ(decChildCreated->parentPid, 5000u);
	EXPECT_EQ(decChildCreated->parentStartTime, 100u);
	EXPECT_TRUE(decChildCreated->uidKnown);
	EXPECT_EQ(decChildCreated->uid, 1000u);

	// Parent redaction option strips parent identity cleanly
	auto rawRedacted = mapper.SerializeProcessEvent(99, ProcessChangeType::CREATED, childProc, /*redactParent=*/true);
	auto decRedacted = DecodeProcessEvent(decodeRawFrame(rawRedacted));
	ASSERT_TRUE(decRedacted.has_value());
	EXPECT_EQ(decRedacted->parentPid, 0u);
	EXPECT_EQ(decRedacted->parentStartTime, 0u);
	EXPECT_TRUE(decRedacted->uidKnown);
	EXPECT_EQ(decRedacted->uid, 1000u);

	childProc.end_time = 9999;
	auto rawChildClosed = mapper.Serialize(processing::SequencedEvent{ 3, processing::ProcessClosedEvent{ childProc } });
	auto decChildClosed = DecodeProcessEvent(decodeRawFrame(rawChildClosed));
	ASSERT_TRUE(decChildClosed.has_value());
	EXPECT_EQ(decChildClosed->changeType, ProcessChangeType::CLOSED);
	EXPECT_EQ(decChildClosed->endTime, 9999u);
	EXPECT_EQ(decChildClosed->parentPid, 5000u);
	EXPECT_EQ(decChildClosed->parentStartTime, 100u);

	// FLOW_DELTA carries full processStartTime + uidKnown/uid for CREATED and UPDATED
	auto rawFlow = mapper.Serialize(processing::SequencedEvent{ 4, MakeFlowCreated(10, 5120, 50001, 512, 1000u, 300ULL) });
	auto decFlow = DecodeFlowDelta(decodeRawFrame(rawFlow));
	ASSERT_TRUE(decFlow.has_value());
	EXPECT_EQ(decFlow->seq, 4u);
	EXPECT_EQ(decFlow->pid, 5120u);
	EXPECT_EQ(decFlow->processStartTime, 300u);
	EXPECT_TRUE(decFlow->uidKnown);
	EXPECT_EQ(decFlow->uid, 1000u);
}

TEST_F(IpcStreamServerTest, ReplayAndLiveStreamPreserveProcessDiscoveredBeforeFlowOrdering)
{
	StartServer();

	process::ProcessInfo procA{ 5000, 100, std::nullopt, "spotify", "/usr/share/spotify/spotify", 0, 0 };
	process::ProcessInfo procB{ 5050, 200, std::nullopt, "spotify", "/usr/share/spotify/spotify", 5000, 100 };
	process::ProcessInfo procC{ 5120, 300, std::nullopt, "spotify", "/usr/share/spotify/spotify", 5050, 200 };

	m_server->OnOrderedEvent(processing::SequencedEvent{ 1, processing::ProcessDiscoveredEvent{ procA } });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 2, processing::ProcessDiscoveredEvent{ procB } });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 3, processing::ProcessDiscoveredEvent{ procC } });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 4, MakeFlowCreated(99, 5120, 50010, 1024) });
	std::this_thread::sleep_for(Milliseconds(50));

	// Full replay from seq=0 verifies A -> B -> C -> FlowCreated(C) order
	int fd1 = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd1, 0);
	auto helloFrame1 = ReadFrame(fd1);
	ASSERT_TRUE(helloFrame1.has_value());
	auto hello1 = DecodeDaemonHello(*helloFrame1);
	ASSERT_TRUE(hello1.has_value());
	EXPECT_EQ(hello1->schemaVersion, IPC_SCHEMA_VERSION);
	ASSERT_TRUE(SendAll(fd1, BuildClientHello(PROTOCOL_VERSION, 0)));

	auto ack1 = ReadFrame(fd1);
	ASSERT_TRUE(ack1.has_value());
	auto decAck1 = DecodeAck(*ack1);
	ASSERT_TRUE(decAck1.has_value());
	EXPECT_EQ(decAck1->replayStartSeq, 1u);
	EXPECT_EQ(decAck1->replayCount, 4u);
	EXPECT_EQ(decAck1->replayEndSeq, 4u);

	auto nextNonHeartbeat = [&](int sockFd) -> std::optional<DecodedFrame>
	{
		while (true)
		{
			auto frame = ReadFrame(sockFd);
			if (!frame || frame->frameType != FrameType::HEARTBEAT)
			{
				return frame;
			}
		}
	};
	auto nextProcess = [&](int sockFd) -> std::optional<DecodedProcessEvent>
	{
		auto frame = nextNonHeartbeat(sockFd);
		return frame ? DecodeProcessEvent(*frame) : std::nullopt;
	};
	auto nextFlow = [&](int sockFd) -> std::optional<DecodedFlowDelta>
	{
		auto frame = nextNonHeartbeat(sockFd);
		return frame ? DecodeFlowDelta(*frame) : std::nullopt;
	};

	auto f1 = nextProcess(fd1);
	auto f2 = nextProcess(fd1);
	auto f3 = nextProcess(fd1);
	auto f4 = nextFlow(fd1);
	ASSERT_TRUE(f1 && f2 && f3 && f4);
	EXPECT_EQ(f1->seq, 1u);
	EXPECT_EQ(f1->pid, 5000u);
	EXPECT_EQ(f1->parentPid, 0u);
	EXPECT_EQ(f2->seq, 2u);
	EXPECT_EQ(f2->pid, 5050u);
	EXPECT_EQ(f2->parentPid, 5000u);
	EXPECT_EQ(f3->seq, 3u);
	EXPECT_EQ(f3->pid, 5120u);
	EXPECT_EQ(f3->parentPid, 5050u);
	EXPECT_EQ(f4->seq, 4u);
	EXPECT_EQ(f4->pid, 5120u);
	close(fd1);

	// Reconnect from seq=2 replays C + Flow(C), then receives live ProcessClosed(C) with parent preserved
	int fd2 = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd2, 0);
	auto helloFrame2 = ReadFrame(fd2);
	ASSERT_TRUE(helloFrame2.has_value());
	ASSERT_TRUE(DecodeDaemonHello(*helloFrame2).has_value());
	ASSERT_TRUE(SendAll(fd2, BuildClientHello(PROTOCOL_VERSION, 2)));

	auto ack2 = ReadFrame(fd2);
	ASSERT_TRUE(ack2.has_value());
	ASSERT_EQ(ack2->frameType, FrameType::ACK);

	auto r3 = nextProcess(fd2);
	auto r4 = nextFlow(fd2);
	ASSERT_TRUE(r3 && r4);
	EXPECT_EQ(r3->seq, 3u);
	EXPECT_EQ(r4->seq, 4u);

	procC.end_time = 8888;
	m_server->OnOrderedEvent(processing::SequencedEvent{ 5, processing::ProcessClosedEvent{ procC } });
	auto r5 = nextProcess(fd2);
	ASSERT_TRUE(r5.has_value());
	EXPECT_EQ(r5->seq, 5u);
	EXPECT_EQ(r5->changeType, ProcessChangeType::CLOSED);
	EXPECT_EQ(r5->pid, 5120u);
	EXPECT_EQ(r5->endTime, 8888u);
	EXPECT_EQ(r5->parentPid, 5050u);
	EXPECT_EQ(r5->parentStartTime, 200u);
	close(fd2);
}

namespace
{
	class MockTelemetryQueryProvider final : public query::ITelemetryQueryProvider
	{
	public:
		bool shouldFailSnapshot = false;
		size_t snapshotProcCount = 2;

		Expected<query::SnapshotData, query::TelemetryQueryError> QuerySnapshot(
			std::optional<uint32_t> uidFilter) override
		{
			if (shouldFailSnapshot)
			{
				return query::TelemetryQueryError{ query::TelemetryQueryErrorCode::QUERY_FAILED, "db read failed" };
			}

			query::SnapshotData snap{};
			snap.instanceId = 0xCAFEBABE12345678ULL;
			snap.committedWatermark = 42;
			snap.daemonPid = 9999;
			snap.startedAtMs = 1700000000000ULL;

			if (!uidFilter.has_value())
			{
				snap.processes.push_back(process::ProcessInfo{ 100, 10, std::nullopt, "systemd", "/sbin/init", 0, 0, 0u });
				snap.processes.push_back(process::ProcessInfo{ 400, 40, std::nullopt, "mystery", "", 0, 0, std::nullopt });
			}

			// Child of UID 0: parent redacted for non-admin UID 1000
			if (!uidFilter.has_value() || *uidFilter == 1000u)
			{
				snap.processes.push_back(process::ProcessInfo{
					200,
					20,
					std::nullopt,
					"firefox",
					"/usr/bin/firefox",
					uidFilter.has_value() ? 0u : 100u,
					uidFilter.has_value() ? 0ULL : 10ULL,
					1000u
				});
				for (size_t i = 0; i < snapshotProcCount; ++i)
				{
					snap.processes.push_back(process::ProcessInfo{
						static_cast<uint32_t>(1000 + i),
						100 + i,
						std::nullopt,
						"worker",
						"/usr/lib/worker/" + std::string(64, 'x') + "/" + std::to_string(i),
						200,
						20,
						1000u
					});
				}
			}

			if (!uidFilter.has_value() || *uidFilter == 2000u)
			{
				snap.processes.push_back(process::ProcessInfo{
					300, 30, std::nullopt, "wget", "/usr/bin/wget", 0, 0, 2000u });
			}

			if (!uidFilter.has_value() || *uidFilter == 1000u)
			{
				query::PersistedFlowRecord f1{};
				f1.dbFlowId = 101;
				f1.pid = 200;
				f1.processStartTime = 20;
				f1.uid = 1000u;
				f1.protocol = flow::Protocol::TCP;
				f1.interfaceName = "eth0";
				f1.local = flow::Endpoint{ MakeIPv4("10.0.0.2"), 50100 };
				f1.remote = flow::Endpoint{ MakeIPv4("1.1.1.1"), 443 };
				f1.remoteHostname = "one.one.one.one";
				f1.uploadBytes = 100;
				f1.downloadBytes = 200;
				f1.state = flow::FlowState::ACTIVE;
				snap.activeFlows.push_back(f1);
			}
			if (!uidFilter.has_value() || *uidFilter == 2000u)
			{
				query::PersistedFlowRecord f2{};
				f2.dbFlowId = 202;
				f2.pid = 300;
				f2.processStartTime = 30;
				f2.uid = 2000u;
				f2.protocol = flow::Protocol::UDP;
				f2.interfaceName = "eth0";
				f2.local = flow::Endpoint{ MakeIPv4("10.0.0.2"), 50200 };
				f2.remote = flow::Endpoint{ MakeIPv4("8.8.8.8"), 53 };
				f2.state = flow::FlowState::ACTIVE;
				snap.activeFlows.push_back(f2);
			}

			return snap;
		}

		Expected<query::HistoryData, query::TelemetryQueryError> QueryHistory(
			std::optional<uint32_t> uidFilter,
			const query::HistoryQuery&) override
		{
			query::HistoryData hist{};
			hist.interfaceRollupsRestricted = uidFilter.has_value();

			if (!uidFilter.has_value() || *uidFilter == 1000u)
			{
				query::PersistedFlowRecord f1{};
				f1.dbFlowId = 501;
				f1.pid = 200;
				f1.processStartTime = 20;
				f1.uid = 1000u;
				f1.protocol = flow::Protocol::TCP;
				f1.interfaceName = "eth0";
				f1.local = flow::Endpoint{ MakeIPv4("10.0.0.2"), 41000 };
				f1.remote = flow::Endpoint{ MakeIPv4("93.184.216.34"), 443 };
				f1.remoteHostname = "example.com";
				f1.uploadBytes = 512;
				f1.downloadBytes = 1024;
				f1.state = flow::FlowState::CLOSED;
				f1.closeReason = CloseReason::TCP_FIN;
				hist.closedFlows.push_back(f1);

				query::ProcessBandwidthRecord p1{};
				p1.dbProcessId = 11;
				p1.pid = 200;
				p1.processStartTime = 20;
				p1.uid = 1000u;
				p1.processName = "firefox";
				p1.bucketTimestampMs = 3600000;
				p1.uploadBytes = 512;
				p1.downloadBytes = 1024;
				p1.flowCount = 1;
				hist.processHourly.push_back(p1);
			}
			if (!uidFilter.has_value() || *uidFilter == 2000u)
			{
				query::PersistedFlowRecord f2{};
				f2.dbFlowId = 502;
				f2.pid = 300;
				f2.processStartTime = 30;
				f2.uid = 2000u;
				f2.protocol = flow::Protocol::TCP;
				f2.interfaceName = "eth0";
				f2.local = flow::Endpoint{ MakeIPv4("10.0.0.2"), 42000 };
				f2.remote = flow::Endpoint{ MakeIPv4("8.8.4.4"), 443 };
				f2.state = flow::FlowState::CLOSED;
				f2.closeReason = CloseReason::TCP_TIMEOUT;
				hist.closedFlows.push_back(f2);
			}
			if (!uidFilter.has_value())
			{
				hist.interfaceHourly.push_back(query::InterfaceBandwidthRecord{ "eth0", 3600000, 1000, 2000, 10, 20 });
				hist.interfaceDaily.push_back(query::InterfaceBandwidthRecord{ "eth0", 0, 1000, 2000, 10, 20 });
			}
			return hist;
		}
	};
}

TEST_F(IpcStreamServerTest, SoPeerCredRealSocketMatchesCurrentEuidAndFailsClosed)
{
	StartServerRealPeerCred();

	int fd = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd, 0);

	auto helloFrame = ReadFrame(fd);
	ASSERT_TRUE(helloFrame.has_value());
	auto hello = DecodeDaemonHello(*helloFrame);
	ASSERT_TRUE(hello.has_value());
	const uint32_t expectedUid = static_cast<uint32_t>(::geteuid());
	EXPECT_EQ(hello->clientUid, expectedUid);
	EXPECT_EQ(hello->isAdmin, (expectedUid == 0));
	close(fd);

	// Reconfigure server with PeerCredResolverFn failing -> server must fail closed immediately
	m_server->Stop();
	if (m_serverThread.joinable()) m_serverThread.join();
	std::filesystem::remove(m_sockPath);

	StartServer(32768, 0x1111, nullptr, {}, [](int) -> std::optional<PeerCredentials>
	{
		return std::nullopt;
	});

	int deniedFd = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(deniedFd, 0);
	EXPECT_FALSE(ReadFrame(deniedFd).has_value());
	close(deniedFd);
}

TEST_F(IpcStreamServerTest, MultiUidLiveAndReplayIsolationAndParentRedaction)
{
	std::atomic<int> connIdx{ 0 };
	auto credResolver = [&](int) -> std::optional<PeerCredentials>
	{
		int n = connIdx.fetch_add(1);
		if (n == 0) return PeerCredentials{ 0, 100, true };          // Admin
		if (n == 1 || n == 3 || n == 4) return PeerCredentials{ 1000, 200, false }; // UID 1000
		return PeerCredentials{ 2000, 300, false };                 // UID 2000
	};

	StartServer(32768, 0xCAFEBABE12345678ULL, nullptr, {}, credResolver);

	auto nextNonHeartbeat = [](int sockFd) -> std::optional<DecodedFrame>
	{
		while (true)
		{
			auto frame = ReadFrame(sockFd);
			if (!frame || frame->frameType != FrameType::HEARTBEAT)
			{
				return frame;
			}
		}
	};

	int fdAdmin = ConnectToSocketWithRetry(m_sockPath);
	int fd1000 = ConnectToSocketWithRetry(m_sockPath);
	int fd2000 = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fdAdmin, 0);
	ASSERT_GE(fd1000, 0);
	ASSERT_GE(fd2000, 0);

	auto hAdmin = DecodeDaemonHello(*ReadFrame(fdAdmin));
	auto h1000 = DecodeDaemonHello(*ReadFrame(fd1000));
	auto h2000 = DecodeDaemonHello(*ReadFrame(fd2000));
	ASSERT_TRUE(hAdmin && h1000 && h2000);
	EXPECT_TRUE(hAdmin->isAdmin);
	EXPECT_FALSE(h1000->isAdmin);
	EXPECT_EQ(h1000->clientUid, 1000u);
	EXPECT_EQ(h1000->activeFlowCount, 0u);
	EXPECT_FALSE(h2000->isAdmin);
	EXPECT_EQ(h2000->clientUid, 2000u);
	EXPECT_EQ(h2000->activeFlowCount, 0u);

	ASSERT_TRUE(SendAll(fdAdmin, BuildClientHello(PROTOCOL_VERSION, 0)));
	ASSERT_TRUE(SendAll(fd1000, BuildClientHello(PROTOCOL_VERSION, 0)));
	ASSERT_TRUE(SendAll(fd2000, BuildClientHello(PROTOCOL_VERSION, 0)));
	ASSERT_TRUE(DecodeAck(*ReadFrame(fdAdmin)).has_value());
	ASSERT_TRUE(DecodeAck(*ReadFrame(fd1000)).has_value());
	ASSERT_TRUE(DecodeAck(*ReadFrame(fd2000)).has_value());

	process::ProcessInfo pRoot{ 100, 10, std::nullopt, "systemd", "/sbin/init", 0, 0, 0u };
	process::ProcessInfo p1000Child{ 200, 20, std::nullopt, "bash", "/bin/bash", 100, 10, 1000u };
	process::ProcessInfo p1000Grand{ 201, 21, std::nullopt, "curl", "/usr/bin/curl", 200, 20, 1000u };
	process::ProcessInfo p2000{ 300, 30, std::nullopt, "wget", "/usr/bin/wget", 0, 0, 2000u };
	process::ProcessInfo pUnknown{ 400, 40, std::nullopt, "gone", "", 0, 0, std::nullopt };

	m_server->OnOrderedEvent(processing::SequencedEvent{ 1, processing::ProcessDiscoveredEvent{ pRoot } });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 2, processing::ProcessDiscoveredEvent{ p1000Child } });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 3, processing::ProcessDiscoveredEvent{ p1000Grand } });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 4, processing::ProcessDiscoveredEvent{ p2000 } });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 5, processing::ProcessDiscoveredEvent{ pUnknown } });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 6, MakeFlowCreated(10, 201, 50001, 256, 1000u, 21ULL) });
	// FlowUpdated with start_time=0 & uid=nullopt must still carry resolved (21, 1000) to UID 1000 only
	m_server->OnOrderedEvent(processing::SequencedEvent{ 7, MakeFlowUpdated(10, 201, 50001, 512) });
	m_server->OnOrderedEvent(processing::SequencedEvent{ 8, MakeFlowCreated(20, 300, 50002, 128, 2000u, 30ULL) });
	// Unknown UID flow only visible to admin
	m_server->OnOrderedEvent(processing::SequencedEvent{ 9, MakeFlowCreated(30, 400, 50003, 64, std::nullopt, 40ULL) });

	// Admin receives all 9 events and preserves real cross-UID parent (100, 10) on seq 2
	std::vector<uint64_t> adminSeqs;
	for (int i = 0; i < 9; ++i)
	{
		auto f = nextNonHeartbeat(fdAdmin);
		ASSERT_TRUE(f.has_value());
		if (f->frameType == FrameType::PROCESS_EVENT)
		{
			auto p = DecodeProcessEvent(*f);
			ASSERT_TRUE(p.has_value());
			adminSeqs.push_back(p->seq);
			if (p->seq == 2)
			{
				EXPECT_EQ(p->parentPid, 100u);
				EXPECT_EQ(p->parentStartTime, 10u);
			}
		}
		else
		{
			auto d = DecodeFlowDelta(*f);
			ASSERT_TRUE(d.has_value());
			adminSeqs.push_back(d->seq);
		}
	}
	EXPECT_EQ(adminSeqs, (std::vector<uint64_t>{ 1, 2, 3, 4, 5, 6, 7, 8, 9 }));

	// UID 1000 receives ONLY seq 2 (parent redacted), 3 (parent preserved), 6, 7
	{
		auto s2 = DecodeProcessEvent(*nextNonHeartbeat(fd1000));
		auto s3 = DecodeProcessEvent(*nextNonHeartbeat(fd1000));
		auto s6 = DecodeFlowDelta(*nextNonHeartbeat(fd1000));
		auto s7 = DecodeFlowDelta(*nextNonHeartbeat(fd1000));
		ASSERT_TRUE(s2 && s3 && s6 && s7);
		EXPECT_EQ(s2->seq, 2u);
		EXPECT_EQ(s2->parentPid, 0u);
		EXPECT_EQ(s2->parentStartTime, 0u);
		EXPECT_EQ(s3->seq, 3u);
		EXPECT_EQ(s3->parentPid, 200u);
		EXPECT_EQ(s3->parentStartTime, 20u);
		EXPECT_EQ(s6->seq, 6u);
		EXPECT_EQ(s6->uid, 1000u);
		EXPECT_EQ(s7->seq, 7u);
		EXPECT_TRUE(s7->uidKnown);
		EXPECT_EQ(s7->uid, 1000u);
		EXPECT_EQ(s7->processStartTime, 21u);
	}

	// UID 2000 receives ONLY seq 4 and 8
	{
		auto s4 = DecodeProcessEvent(*nextNonHeartbeat(fd2000));
		auto s8 = DecodeFlowDelta(*nextNonHeartbeat(fd2000));
		ASSERT_TRUE(s4 && s8);
		EXPECT_EQ(s4->seq, 4u);
		EXPECT_EQ(s8->seq, 8u);
	}

	close(fdAdmin);
	close(fd1000);
	close(fd2000);
	std::this_thread::sleep_for(Milliseconds(80));

	// Verify replay watermark ACK when trailing events (8, 9) are invisible to UID 1000:
	// connIdx 3 -> UID 1000, from_seq = 0 -> sees seq 2, 3, 6, 7 (4 events), ACK.replayEndSeq == 9!
	int fd1000Filtered = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd1000Filtered, 0);
	auto h1000Re = DecodeDaemonHello(*ReadFrame(fd1000Filtered));
	ASSERT_TRUE(h1000Re.has_value());
	EXPECT_EQ(h1000Re->activeFlowCount, 1u); // Only UID 1000's 1 active flow, NOT global 3!
	ASSERT_TRUE(SendAll(fd1000Filtered, BuildClientHello(PROTOCOL_VERSION, 0)));
	auto ack1000Re = DecodeAck(*ReadFrame(fd1000Filtered));
	ASSERT_TRUE(ack1000Re.has_value());
	EXPECT_EQ(ack1000Re->replayStartSeq, 2u);
	EXPECT_EQ(ack1000Re->replayCount, 4u);
	EXPECT_EQ(ack1000Re->replayEndSeq, 9u);
	close(fd1000Filtered);

	// Add seq 10 for UID 2000; connIdx 4 -> UID 1000 from_seq=9
	// All replay events in window (seq 10) are filtered out -> ACK(0, 0, 10)
	m_server->OnOrderedEvent(processing::SequencedEvent{ 10, MakeFlowUpdated(20, 300, 50002, 256) });
	std::this_thread::sleep_for(Milliseconds(80));

	int fdAllFiltered = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fdAllFiltered, 0);
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fdAllFiltered)).has_value());
	ASSERT_TRUE(SendAll(fdAllFiltered, BuildClientHello(PROTOCOL_VERSION, 9)));
	auto ackEmpty = DecodeAck(*ReadFrame(fdAllFiltered));
	ASSERT_TRUE(ackEmpty.has_value());
	EXPECT_EQ(ackEmpty->replayStartSeq, 0u);
	EXPECT_EQ(ackEmpty->replayCount, 0u);
	EXPECT_EQ(ackEmpty->replayEndSeq, 10u);
	close(fdAllFiltered);
}

TEST_F(IpcStreamServerTest, OverflowRebuildsFlowOwnershipFromSnapshotAndFailsClosedOnUnknown)
{
	std::vector<flow::FlowSnapshot> liveSnapshot;
	{
		flow::FlowSnapshot s500(MakePacketEvent(200, "1.1.1.1", 50001, 443, 100));
		s500.flow_id = 500;
		s500.process_start_time = 2000;
		s500.uid = 1000u;
		s500.state = flow::FlowState::ACTIVE;
		liveSnapshot.push_back(s500);

		flow::FlowSnapshot s600(MakePacketEvent(300, "8.8.8.8", 50002, 53, 200));
		s600.flow_id = 600;
		s600.process_start_time = 3000;
		s600.uid = 2000u;
		s600.state = flow::FlowState::ACTIVE;
		liveSnapshot.push_back(s600);
	}

	std::atomic<int> connIdx{ 0 };
	auto credResolver = [&](int) -> std::optional<PeerCredentials>
	{
		int n = connIdx.fetch_add(1);
		if (n == 0 || n == 3) return PeerCredentials{ 0, 10, true };
		if (n == 1) return PeerCredentials{ 1000, 20, false };
		return PeerCredentials{ 2000, 30, false };
	};

	StartServer(
		/*queueCapacity=*/4,
		0xBEEF,
		nullptr,
		[&]() { return liveSnapshot; },
		credResolver);

	// Connect an initial client (connIdx 0) and trigger queue overflow
	int fdOverflow = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fdOverflow, 0);
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fdOverflow)).has_value());
	ASSERT_TRUE(SendAll(fdOverflow, BuildClientHello(PROTOCOL_VERSION, 0)));
	ASSERT_TRUE(DecodeAck(*ReadFrame(fdOverflow)).has_value());

	std::this_thread::sleep_for(Milliseconds(20));
	for (uint64_t s = 1; s <= 128; ++s)
	{
		m_server->OnOrderedEvent(processing::SequencedEvent{ s, MakeFlowUpdated(999, 101, 50001, s) });
	}
	while (ReadFrame(fdOverflow).has_value()) {}
	close(fdOverflow);
	std::this_thread::sleep_for(Milliseconds(80));

	// Reconnect UID 1000 (connIdx 1), UID 2000 (connIdx 2), and Admin (connIdx 3)
	int fd1000 = ConnectToSocketWithRetry(m_sockPath);
	int fd2000 = ConnectToSocketWithRetry(m_sockPath);
	int fdAdmin = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fd1000, 0);
	ASSERT_GE(fd2000, 0);
	ASSERT_GE(fdAdmin, 0);

	auto h1000 = DecodeDaemonHello(*ReadFrame(fd1000));
	auto h2000 = DecodeDaemonHello(*ReadFrame(fd2000));
	auto hAdmin = DecodeDaemonHello(*ReadFrame(fdAdmin));
	ASSERT_TRUE(h1000 && h2000 && hAdmin);
	EXPECT_EQ(h1000->activeFlowCount, 1u);
	EXPECT_EQ(h2000->activeFlowCount, 1u);

	ASSERT_TRUE(SendAll(fd1000, BuildClientHello(PROTOCOL_VERSION, h1000->currentSeq)));
	ASSERT_TRUE(SendAll(fd2000, BuildClientHello(PROTOCOL_VERSION, h2000->currentSeq)));
	ASSERT_TRUE(SendAll(fdAdmin, BuildClientHello(PROTOCOL_VERSION, hAdmin->currentSeq)));
	ASSERT_TRUE(DecodeAck(*ReadFrame(fd1000)).has_value());
	ASSERT_TRUE(DecodeAck(*ReadFrame(fd2000)).has_value());
	ASSERT_TRUE(DecodeAck(*ReadFrame(fdAdmin)).has_value());

	const uint64_t baseSeq = hAdmin->currentSeq;
	// FlowUpdated for rebuilt flows 500 (UID 1000), 600 (UID 2000), and unknown flow 700 (fail-closed -> admin only)
	m_server->OnOrderedEvent(processing::SequencedEvent{ baseSeq + 1, MakeFlowUpdated(600, 300, 50002, 777) });
	m_server->OnOrderedEvent(processing::SequencedEvent{ baseSeq + 2, MakeFlowUpdated(700, 400, 50003, 888) });
	m_server->OnOrderedEvent(processing::SequencedEvent{ baseSeq + 3, MakeFlowUpdated(500, 200, 50001, 999) });

	auto readNextFlow = [](int sockFd) -> std::optional<DecodedFlowDelta>
	{
		while (auto f = ReadFrame(sockFd))
		{
			if (f->frameType == FrameType::HEARTBEAT) continue;
			return DecodeFlowDelta(*f);
		}
		return std::nullopt;
	};

	auto d1000 = readNextFlow(fd1000);
	ASSERT_TRUE(d1000.has_value());
	EXPECT_EQ(d1000->flowId, 500u);
	EXPECT_EQ(d1000->processStartTime, 2000u);
	EXPECT_TRUE(d1000->uidKnown);
	EXPECT_EQ(d1000->uid, 1000u);

	auto d2000 = readNextFlow(fd2000);
	ASSERT_TRUE(d2000.has_value());
	EXPECT_EQ(d2000->flowId, 600u);
	EXPECT_EQ(d2000->processStartTime, 3000u);
	EXPECT_TRUE(d2000->uidKnown);
	EXPECT_EQ(d2000->uid, 2000u);

	// Admin gets 600, 700 (uidKnown=false), 500
	auto a1 = readNextFlow(fdAdmin);
	auto a2 = readNextFlow(fdAdmin);
	auto a3 = readNextFlow(fdAdmin);
	ASSERT_TRUE(a1 && a2 && a3);
	EXPECT_EQ(a1->flowId, 600u);
	EXPECT_EQ(a2->flowId, 700u);
	EXPECT_FALSE(a2->uidKnown);
	EXPECT_EQ(a3->flowId, 500u);

	close(fd1000);
	close(fd2000);
	close(fdAdmin);
}

TEST_F(IpcStreamServerTest, SnapshotAndHistoryRpcChunkingIsolationAndErrorGuards)
{
	MockTelemetryQueryProvider provider;
	provider.snapshotProcCount = 1200; // ~1200 * ~100 bytes > 32 KiB -> guarantees multi-chunk SNAPSHOT_RESP

	std::atomic<int> connIdx{ 0 };
	auto credResolver = [&](int) -> std::optional<PeerCredentials>
	{
		int n = connIdx.fetch_add(1);
		if (n == 0) return PeerCredentials{ 1000, 200, false }; // Non-admin UID 1000
		if (n == 1) return PeerCredentials{ 0, 100, true };     // Admin UID 0
		return PeerCredentials{ 1000, 201, false };
	};

	StartServer(32768, 0xCAFEBABE12345678ULL, &provider, {}, credResolver);

	// 1. UID 1000 client: test INVALID_REQUEST flags, multi-chunk SNAPSHOT_RESP, transition to LIVE, HISTORY_REQ, INVALID_STATE
	{
		int fd = ConnectToSocketWithRetry(m_sockPath);
		ASSERT_GE(fd, 0);
		ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fd)).has_value());

		// Non-zero flags -> RPC_ERROR(INVALID_REQUEST)
		ASSERT_TRUE(SendAll(fd, BuildSnapshotReq(1, /*flags=*/1)));
		auto errFlags = DecodeRpcError(*ReadFrame(fd));
		ASSERT_TRUE(errFlags.has_value());
		EXPECT_EQ(errFlags->requestId, 1u);
		EXPECT_EQ(errFlags->errorCode, RpcErrorCode::INVALID_REQUEST);

		// Valid SNAPSHOT_REQ in AWAITING_HELLO -> multi-chunk SNAPSHOT_RESP scoped to UID 1000
		ASSERT_TRUE(SendAll(fd, BuildSnapshotReq(2, 0)));
		auto snap = ReadSnapshotResponse(fd);
		ASSERT_TRUE(snap.has_value());
		EXPECT_EQ(snap->requestId, 2u);
		EXPECT_FALSE(snap->isAdmin);
		EXPECT_EQ(snap->clientUid, 1000u);
		EXPECT_GE(snap->chunkCount, 2u);
		EXPECT_EQ(snap->data.committedWatermark, 42u);
		EXPECT_EQ(snap->data.processes.size(), 1201u);
		EXPECT_EQ(snap->data.activeFlows.size(), 1u);
		EXPECT_EQ(snap->data.activeFlows[0].dbFlowId, 101);
		// Cross-UID parent on PID 200 must be redacted
		EXPECT_EQ(snap->data.processes[0].pid, 200u);
		EXPECT_EQ(snap->data.processes[0].parent_pid, 0u);
		EXPECT_EQ(snap->data.processes[0].parent_start_time, 0u);

		// Transition to LIVE via CLIENT_HELLO
		ASSERT_TRUE(SendAll(fd, BuildClientHello(PROTOCOL_VERSION, 0)));
		ASSERT_TRUE(DecodeAck(*ReadFrame(fd)).has_value());

		// SNAPSHOT_REQ while LIVE -> RPC_ERROR(INVALID_STATE)
		ASSERT_TRUE(SendAll(fd, BuildSnapshotReq(3, 0)));
		auto errState = DecodeRpcError(*ReadFrame(fd));
		ASSERT_TRUE(errState.has_value());
		EXPECT_EQ(errState->requestId, 3u);
		EXPECT_EQ(errState->errorCode, RpcErrorCode::INVALID_STATE);

		// HISTORY_REQ while LIVE -> UID-1000 filtered, interfaceRollupsRestricted=true
		ASSERT_TRUE(SendAll(fd, BuildHistoryReq(4)));
		auto hist = ReadHistoryResponse(fd);
		ASSERT_TRUE(hist.has_value());
		EXPECT_EQ(hist->requestId, 4u);
		EXPECT_FALSE(hist->isAdmin);
		EXPECT_TRUE(hist->data.interfaceRollupsRestricted);
		EXPECT_EQ(hist->data.closedFlows.size(), 1u);
		EXPECT_EQ(hist->data.closedFlows[0].dbFlowId, 501);
		EXPECT_EQ(hist->data.processHourly.size(), 1u);
		EXPECT_TRUE(hist->data.interfaceHourly.empty());
		EXPECT_TRUE(hist->data.interfaceDaily.empty());

		close(fd);
	}

	// 2. Admin client sees all UIDs + unknown UID + interface rollups
	{
		int fdAdmin = ConnectToSocketWithRetry(m_sockPath);
		ASSERT_GE(fdAdmin, 0);
		ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fdAdmin)).has_value());

		ASSERT_TRUE(SendAll(fdAdmin, BuildHistoryReq(10)));
		auto hist = ReadHistoryResponse(fdAdmin);
		ASSERT_TRUE(hist.has_value());
		EXPECT_EQ(hist->requestId, 10u);
		EXPECT_TRUE(hist->isAdmin);
		EXPECT_FALSE(hist->data.interfaceRollupsRestricted);
		EXPECT_EQ(hist->data.closedFlows.size(), 2u);
		EXPECT_EQ(hist->data.interfaceHourly.size(), 1u);
		EXPECT_EQ(hist->data.interfaceDaily.size(), 1u);

		close(fdAdmin);
	}

	// 2b. Client disconnecting immediately after SNAPSHOT_REQ does not harm server
	{
		int fdDrop = ConnectToSocketWithRetry(m_sockPath);
		ASSERT_GE(fdDrop, 0);
		ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fdDrop)).has_value());
		ASSERT_TRUE(SendAll(fdDrop, BuildSnapshotReq(77, 0)));
		close(fdDrop);
		std::this_thread::sleep_for(Milliseconds(50));
	}

	// 3. Server without query provider returns RPC_ERROR(UNAVAILABLE)
	m_server->Stop();
	if (m_serverThread.joinable()) m_serverThread.join();
	std::filesystem::remove(m_sockPath);

	StartServer(32768, 0x2222, /*queryProvider=*/nullptr);
	int fdNoProv = ConnectToSocketWithRetry(m_sockPath);
	ASSERT_GE(fdNoProv, 0);
	ASSERT_TRUE(DecodeDaemonHello(*ReadFrame(fdNoProv)).has_value());
	ASSERT_TRUE(SendAll(fdNoProv, BuildSnapshotReq(99, 0)));
	auto errUnavail = DecodeRpcError(*ReadFrame(fdNoProv));
	ASSERT_TRUE(errUnavail.has_value());
	EXPECT_EQ(errUnavail->requestId, 99u);
	EXPECT_EQ(errUnavail->errorCode, RpcErrorCode::UNAVAILABLE);
	close(fdNoProv);
}