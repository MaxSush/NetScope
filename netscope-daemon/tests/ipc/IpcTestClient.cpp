#include <protocol/WireProtocol.h>
#include <mapper/IpcMapper.h>

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <csignal>
#include <cstring>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace netscope::ipc;

namespace
{
	struct Frame
	{
		uint32_t payloadLength = 0;
		uint8_t frameType = 0;
		std::vector<uint8_t> body;
	};

	struct DaemonHello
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
				return false;
			}
			else
			{
				if (errno == EINTR) continue;
				return false;
			}
		}
		return true;
	}

	bool SendAll(int fd, const std::vector<uint8_t>& data)
	{
		size_t offset = 0;
		while (offset < data.size())
		{
			ssize_t n = send(fd, data.data() + offset, data.size() - offset, MSG_NOSIGNAL);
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

	int ConnectUds(const std::string& socketPath, int recvTimeoutSec = 10)
	{
		int fd = socket(AF_UNIX, SOCK_STREAM, 0);
		if (fd < 0)
		{
			std::cerr << "[FAIL] socket() failed: " << std::strerror(errno) << "\n";
			return -1;
		}

		struct timeval tv {};
		tv.tv_sec = recvTimeoutSec;
		setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

		struct sockaddr_un addr {};
		addr.sun_family = AF_UNIX;
		if (socketPath.size() >= sizeof(addr.sun_path))
		{
			std::cerr << "[FAIL] socket path too long\n";
			close(fd);
			return -1;
		}
		std::strncpy(addr.sun_path, socketPath.c_str(), sizeof(addr.sun_path) - 1);

		if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) != 0)
		{
			std::cerr << "[FAIL] connect(" << socketPath << ") failed: " << std::strerror(errno) << "\n";
			close(fd);
			return -1;
		}
		return fd;
	}

	std::optional<Frame> ReadFrame(int fd)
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
			std::cerr << "[FAIL] Invalid payload_length=" << payloadLen << "\n";
			return std::nullopt;
		}

		Frame f;
		f.payloadLength = payloadLen;
		f.frameType = hdr[4];
		f.body.resize(payloadLen - 1);

		if (!f.body.empty() && !ReadExact(fd, f.body.data(), f.body.size()))
		{
			return std::nullopt;
		}
		return f;
	}

	std::vector<uint8_t> BuildClientHello(uint16_t protoVer, uint64_t fromSeq)
	{
		ByteWriter w;
		w.WriteU16(protoVer);
		w.WriteU64(fromSeq);
		w.PrependFrameHeader(FrameType::CLIENT_HELLO);
		return w.TakeData();
	}

	std::optional<DaemonHello> ParseAndValidateDaemonHello(const Frame& f)
	{
		if (f.frameType != FrameType::DAEMON_HELLO)
		{
			std::cerr << "[FAIL] Expected DAEMON_HELLO, got 0x" << std::hex << int(f.frameType) << std::dec << "\n";
			return std::nullopt;
		}

		ByteReader r(f.body.data(), f.body.size());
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
			std::cerr << "[FAIL] Malformed DAEMON_HELLO frame (remaining=" << r.Remaining() << ")\n";
			return std::nullopt;
		}
		if (*instanceId == 0 || *pid == 0 || *proto != PROTOCOL_VERSION || *schema != IPC_SCHEMA_VERSION)
		{
			std::cerr << "[FAIL] Invalid DAEMON_HELLO fields\n";
			return std::nullopt;
		}
		return DaemonHello{ *instanceId, *proto, *schema, *pid, *uptime, *curSeq, *active, *isAdmin != 0, *clientUid };
	}

	std::optional<uint64_t> ValidateEventFrameAndExtractSeq(const Frame& f)
	{
		ByteReader r(f.body.data(), f.body.size());

		if (f.frameType == FrameType::FLOW_DELTA)
		{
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
				std::cerr << "[FAIL] Malformed FLOW_DELTA (remaining=" << r.Remaining() << ")\n";
				return std::nullopt;
			}

			std::cout << "  FLOW_DELTA seq=" << *seq
				<< " type=" << int(*changeType)
				<< " flow=" << *flowId
				<< " pid=" << *pid
				<< " uid=" << (*uidKnown ? std::to_string(*uid) : std::string("unknown"))
				<< " " << srcAddr->ToString() << ":" << *srcPort
				<< " -> " << dstAddr->ToString() << ":" << *dstPort
				<< " host=\"" << *hostname << "\""
				<< " up=" << *upBytes << "B down=" << *downBytes << "B\n";
			return *seq;
		}
		else if (f.frameType == FrameType::PROCESS_EVENT)
		{
			auto seq = r.ReadU64();
			auto change = r.ReadU8();
			auto pid = r.ReadU32();
			auto startTime = r.ReadU64();
			auto endTime = r.ReadU64();
			auto parentPid = r.ReadU32();
			auto parentStartTime = r.ReadU64();
			auto uidKnown = r.ReadU8();
			auto uid = r.ReadU32();
			auto name = r.ReadString();
			auto exe = r.ReadString();

			if (!seq || !change || !pid || !startTime || !endTime ||
				!parentPid || !parentStartTime || !uidKnown || !uid || !name || !exe || r.Remaining() != 0)
			{
				std::cerr << "[FAIL] Malformed PROCESS_EVENT (remaining=" << r.Remaining() << ")\n";
				return std::nullopt;
			}
			std::cout << "  PROCESS_EVENT seq=" << *seq << " type=" << int(*change)
				<< " pid=" << *pid << " ppid=" << *parentPid
				<< " uid=" << (*uidKnown ? std::to_string(*uid) : std::string("unknown"))
				<< " name=" << *name << "\n";
			return *seq;
		}

		return std::nullopt;
	}
}

int main(int argc, char* argv[])
{
	std::signal(SIGPIPE, SIG_IGN);

	std::string socketPath = "/run/netscope/netscope.sock";
	int targetEvents = 10;

	for (int i = 1; i < argc; ++i)
	{
		std::string arg = argv[i];
		if (arg == "--socket" && i + 1 < argc)
		{
			socketPath = argv[++i];
		}
		else if (arg == "--events" && i + 1 < argc)
		{
			targetEvents = std::stoi(argv[++i]);
		}
	}

	std::cout << "=== NetScope IPC Test Client (socket=" << socketPath << ") ===\n";

	// ── Test 1-6: Connect, DAEMON_HELLO, CLIENT_HELLO(0), ACK, stream, monotonicity, unknown skip ──
	int fd = ConnectUds(socketPath);
	if (fd < 0) return 1;

	auto helloFrame = ReadFrame(fd);
	if (!helloFrame) { close(fd); return 1; }
	auto hello = ParseAndValidateDaemonHello(*helloFrame);
	if (!hello) { close(fd); return 1; }

	std::cout << "[PASS] DAEMON_HELLO: instance_id=" << hello->instanceId
		<< " proto=" << hello->protocolVersion
		<< " schema=" << hello->schemaVersion
		<< " pid=" << hello->daemonPid
		<< " current_seq=" << hello->currentSeq
		<< " active_flows=" << hello->activeFlowCount
		<< " admin=" << (hello->isAdmin ? "yes" : "no")
		<< " client_uid=" << hello->clientUid << "\n";

	// Smoke test SNAPSHOT_REQ in AWAITING_HELLO
	{
		ByteWriter req;
		req.WriteU64(1);
		req.WriteU32(0);
		req.PrependFrameHeader(FrameType::SNAPSHOT_REQ);
		if (!SendAll(fd, req.TakeData())) { close(fd); return 1; }

		uint32_t snapChunks = 0;
		while (true)
		{
			auto sf = ReadFrame(fd);
			if (!sf || sf->frameType != FrameType::SNAPSHOT_RESP)
			{
				std::cerr << "[FAIL] Expected SNAPSHOT_RESP\n";
				close(fd);
				return 1;
			}
			ByteReader sr(sf->body.data(), sf->body.size());
			sr.ReadU64();
			sr.ReadU32();
			auto isLast = sr.ReadU8();
			++snapChunks;
			if (!isLast) { close(fd); return 1; }
			if (*isLast != 0) break;
		}
		std::cout << "[PASS] SNAPSHOT_REQ/RESP succeeded (" << snapChunks << " chunks)\n";
	}

	if (!SendAll(fd, BuildClientHello(PROTOCOL_VERSION, 0))) { close(fd); return 1; }

	auto resp = ReadFrame(fd);
	if (!resp) { close(fd); return 1; }

	if (resp->frameType == FrameType::ERR_SEQ_TOO_OLD)
	{
		// Live daemon already evicted seq 1 from replay buffer; reconnect from hello->currentSeq
		std::cout << "[INFO] from_seq=0 already evicted on long-running daemon; reconnecting at current_seq="
			<< hello->currentSeq << "\n";
		close(fd);
		fd = ConnectUds(socketPath);
		if (fd < 0) return 1;
		hello = ParseAndValidateDaemonHello(*ReadFrame(fd));
		if (!hello) { close(fd); return 1; }
		if (!SendAll(fd, BuildClientHello(PROTOCOL_VERSION, hello->currentSeq))) { close(fd); return 1; }
		resp = ReadFrame(fd);
		if (!resp) { close(fd); return 1; }
	}

	if (resp->frameType != FrameType::ACK)
	{
		std::cerr << "[FAIL] Expected ACK, got 0x" << std::hex << int(resp->frameType) << std::dec << "\n";
		close(fd);
		return 1;
	}

	{
		ByteReader ackR(resp->body.data(), resp->body.size());
		auto replayStart = ackR.ReadU64();
		auto replayCount = ackR.ReadU32();
		auto replayEnd = ackR.ReadU64();
		if (!replayStart || !replayCount || !replayEnd || ackR.Remaining() != 0)
		{
			std::cerr << "[FAIL] Malformed ACK\n";
			close(fd);
			return 1;
		}
		std::cout << "[PASS] ACK: replay_start=" << *replayStart
			<< " replay_count=" << *replayCount
			<< " replay_end=" << *replayEnd << "\n";
	}

	// Test 10 (server-side): send unknown frame 0x7F while LIVE; server must not disconnect
	{
		ByteWriter unk;
		unk.WriteU32(42);
		unk.PrependFrameHeader(0x7F);
		if (!SendAll(fd, unk.TakeData())) { close(fd); return 1; }
		std::cout << "[PASS] Sent unknown frame 0x7F (verifying server stays connected)\n";
	}

	uint64_t lastSeq = 0;
	int eventCount = 0;
	bool sawHeartbeat = false;

	while (eventCount < targetEvents || !sawHeartbeat)
	{
		auto f = ReadFrame(fd);
		if (!f)
		{
			std::cerr << "[FAIL] Disconnected prematurely while reading stream\n";
			close(fd);
			return 1;
		}

		if (f->frameType == FrameType::HEARTBEAT)
		{
			ByteReader hbr(f->body.data(), f->body.size());
			auto seq = hbr.ReadU64();
			auto active = hbr.ReadU32();
			if (!seq || !active || hbr.Remaining() != 0)
			{
				std::cerr << "[FAIL] Malformed HEARTBEAT\n";
				close(fd);
				return 1;
			}
			std::cout << "  HEARTBEAT current_seq=" << *seq << " active_flows=" << *active << "\n";
			sawHeartbeat = true;
		}
		else if (f->frameType == FrameType::FLOW_DELTA || f->frameType == FrameType::PROCESS_EVENT)
		{
			auto seq = ValidateEventFrameAndExtractSeq(*f);
			if (!seq) { close(fd); return 1; }
			if (*seq <= lastSeq)
			{
				std::cerr << "[FAIL] Sequence not monotonic: got " << *seq << " after " << lastSeq << "\n";
				close(fd);
				return 1;
			}
			lastSeq = *seq;
			eventCount++;
		}
		else
		{
			// Test 10 (client-side): unknown frame types are skipped without disconnect
			std::cout << "  [INFO] Skipping unknown frame type=0x" << std::hex << int(f->frameType) << std::dec << "\n";
		}
	}

	std::cout << "[PASS] Streamed " << eventCount << " monotonic events + heartbeat\n";

	// Smoke test HISTORY_REQ while LIVE
	{
		ByteWriter hreq;
		hreq.WriteU64(2);
		hreq.WriteU32(50);
		hreq.WriteI64(0);
		hreq.WriteU32(50);
		hreq.WriteI64(0);
		hreq.WriteU32(50);
		hreq.WriteI64(0);
		hreq.WriteU32(50);
		hreq.WriteI64(0);
		hreq.WriteU32(50);
		hreq.PrependFrameHeader(FrameType::HISTORY_REQ);
		if (!SendAll(fd, hreq.TakeData())) { close(fd); return 1; }

		uint32_t histChunks = 0;
		while (true)
		{
			auto hf = ReadFrame(fd);
			if (!hf) { close(fd); return 1; }
			if (hf->frameType == FrameType::HISTORY_RESP)
			{
				ByteReader hr(hf->body.data(), hf->body.size());
				hr.ReadU64();
				hr.ReadU32();
				auto isLast = hr.ReadU8();
				++histChunks;
				if (!isLast) { close(fd); return 1; }
				if (*isLast != 0)
				{
					std::cout << "[PASS] HISTORY_REQ/RESP succeeded (" << histChunks << " chunks)\n";
					break;
				}
			}
			else if (hf->frameType == FrameType::RPC_ERROR)
			{
				std::cerr << "[FAIL] Unexpected RPC_ERROR on HISTORY_REQ\n";
				close(fd);
				return 1;
			}
		}
	}

	close(fd);

	// ── Test 7: Disconnect & Reconnect with replay (from_seq = lastSeq) ──
	std::this_thread::sleep_for(std::chrono::milliseconds(500));
	int fdReplay = ConnectUds(socketPath);
	if (fdReplay < 0) return 1;
	auto hello2 = ParseAndValidateDaemonHello(*ReadFrame(fdReplay));
	if (!hello2) { close(fdReplay); return 1; }

	uint64_t resumeFrom = (lastSeq > 0) ? lastSeq : hello2->currentSeq;
	if (!SendAll(fdReplay, BuildClientHello(PROTOCOL_VERSION, resumeFrom))) { close(fdReplay); return 1; }
	auto ack2 = ReadFrame(fdReplay);
	if (!ack2 || ack2->frameType != FrameType::ACK)
	{
		std::cerr << "[FAIL] Replay reconnect did not receive ACK\n";
		close(fdReplay);
		return 1;
	}
	ByteReader r2(ack2->body.data(), ack2->body.size());
	auto rs2 = r2.ReadU64();
	auto rc2 = r2.ReadU32();
	auto re2 = r2.ReadU64();
	if (!rs2 || !rc2 || !re2 || r2.Remaining() != 0)
	{
		std::cerr << "[FAIL] Malformed replay ACK\n";
		close(fdReplay);
		return 1;
	}
	std::cout << "[PASS] Replay reconnect ACK: start=" << *rs2 << " count=" << *rc2 << " end=" << *re2 << "\n";

	for (uint32_t i = 0; i < rc2.value_or(0); ++i)
	{
		auto f = ReadFrame(fdReplay);
		if (!f) { close(fdReplay); return 1; }
		auto seq = ValidateEventFrameAndExtractSeq(*f);
		if (!seq || *seq <= resumeFrom)
		{
			std::cerr << "[FAIL] Invalid replayed sequence\n";
			close(fdReplay);
			return 1;
		}
		resumeFrom = *seq;
	}
	close(fdReplay);

	// ── Test 8: ERR_SEQ_TOO_OLD (future / invalid seq) ──
	{
		int fdSeq = ConnectUds(socketPath);
		if (fdSeq < 0) return 1;
		auto h = ParseAndValidateDaemonHello(*ReadFrame(fdSeq));
		if (!h) { close(fdSeq); return 1; }

		if (!SendAll(fdSeq, BuildClientHello(PROTOCOL_VERSION, h->currentSeq + 100000))) { close(fdSeq); return 1; }
		auto err = ReadFrame(fdSeq);
		if (!err || err->frameType != FrameType::ERR_SEQ_TOO_OLD)
		{
			std::cerr << "[FAIL] Expected ERR_SEQ_TOO_OLD\n";
			close(fdSeq);
			return 1;
		}
		std::cout << "[PASS] ERR_SEQ_TOO_OLD received for future sequence\n";
		close(fdSeq);
	}

	// ── Test 9: ERR_VERSION ──
	{
		int fdVer = ConnectUds(socketPath);
		if (fdVer < 0) return 1;
		if (!ParseAndValidateDaemonHello(*ReadFrame(fdVer))) { close(fdVer); return 1; }

		if (!SendAll(fdVer, BuildClientHello(PROTOCOL_VERSION + 99, 0))) { close(fdVer); return 1; }
		auto err = ReadFrame(fdVer);
		if (!err || err->frameType != FrameType::ERR_VERSION)
		{
			std::cerr << "[FAIL] Expected ERR_VERSION\n";
			close(fdVer);
			return 1;
		}
		ByteReader vr(err->body.data(), err->body.size());
		auto sProto = vr.ReadU16();
		auto sSchema = vr.ReadU16();
		std::cout << "[PASS] ERR_VERSION received (server_proto=" << sProto.value_or(0)
			<< ", server_schema=" << sSchema.value_or(0) << ")\n";
		close(fdVer);
	}

	std::cout << "=== All IPC Test Client Checks PASSED ===\n";
	return 0;
}