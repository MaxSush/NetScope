#include "BpfLoader.h"

#include "shared/BpfNetworkEvent.h"
#include <event/NetworkEvent.h>

#include <logger/Logger.h>

#include <cerrno>
#include <cstring> 
#include <bpf/libbpf.h>

#include <config/Config.h>

namespace netscope
{
	namespace
	{
		const char* ErrnoText(int rc = 0)
		{
			const int err = (rc < 0) ? -rc : (rc > 0 ? rc : errno);
			return std::strerror(err);
		}

		bpf_link* AttachRequiredProgram(bpf_object* obj, const char* progName)
		{
			bpf_program* prog = bpf_object__find_program_by_name(obj, progName);
			if (!prog)
			{
				LOG_ERROR("[packet_capture] Required BPF program not found program={}", progName);
				return nullptr;
			}
			bpf_link* link = bpf_program__attach(prog);
			if (!link)
			{
				LOG_ERROR("[packet_capture] Failed to attach required BPF program program={} error='{}'", progName, ErrnoText());
				return nullptr;
			}
			return link;
		}
	}

	int BPFLoader::HandleEvent(void* ctx, void* data, size_t size)
	{
		(void)size;
		auto* context = static_cast<BPFLoader::RingbufContext*>(ctx);
		auto* packet = static_cast<BpfNetworkEvent*>(data);

		NetworkEvent event{};

		event.pid = packet->pid;
		event.tid = packet->tid;

		event.protocol = flow::ToProtocol(packet->protocol);
		if (packet->family == 10)
		{
			event.family = flow::AddressFamily::IPv6;
		}
		else
		{
			event.family = flow::AddressFamily::IPv4;
		}

		event.sourcePort = packet->source_port;
		event.destinationPort = packet->destination_port;
		
		if (packet->type == 0)  // Packet
		{
			event.type = NetworkEventType::PACKET;
			event.bytes = packet->data.packet.bytes;
			event.direction = (packet->data.packet.direction == 0) ? Direction::INCOMMING : Direction::OUTGOING;
		}
		else if (packet->type == 1)  // Connection closed
		{
			event.type = NetworkEventType::CONNECTION_CLOSED;

			int err = packet->data.close.err;
			int shutdown_mask = packet->data.close.shutdownMask;
			event.close.kernelError = err;
			event.close.shutdownMask = shutdown_mask;

			if (err == 111)
			{
				event.close.closeReason = CloseReason::CONNECTION_REFUSED;
			}
			else if (err == 104)
			{
				event.close.closeReason = CloseReason::TCP_RESET;
			} 
			else if (err == 110)
			{
				event.close.closeReason = CloseReason::TCP_TIMEOUT;
			}
			else if (err != 0)
			{
				event.close.closeReason = CloseReason::KERNEL_ERROR;
			}
			else if (shutdown_mask & 3)
			{
				event.close.closeReason = CloseReason::TCP_FIN;
			}
			else
			{
				event.close.closeReason = CloseReason::UNKNOWN;
			}
		}
		else if (packet->type == 2) //Process Exit
		{
			event.type = NetworkEventType::PROCESS_EXITED;
			event.close.closeReason = CloseReason::PROCESS_EXITED;
		}

		if (event.family == flow::AddressFamily::IPv4)
		{
			event.sourceAddress = flow::IPAddress::IPv4(packet->source.ipv4);
			event.destinationAddress = flow::IPAddress::IPv4(packet->destination.ipv4);
		}
		else
		{
			std::array<uint8_t, 16> srcAddr, dstAddr;
			std::memcpy(srcAddr.data(), packet->source.ipv6, 16);
			std::memcpy(dstAddr.data(), packet->destination.ipv6, 16);

			event.sourceAddress = flow::IPAddress::IPv6(srcAddr);
			event.destinationAddress = flow::IPAddress::IPv6(dstAddr);
		}

		event.ifindex = packet->ifindex;
		auto pushRes = context->queue->TryPush(std::move(event));
		if (pushRes == QueuePushResult::FULL)
		{
			uint64_t drops = context->userspaceDrops.fetch_add(1, std::memory_order_relaxed) + 1;
			if (drops == 1 || (drops % 1000) == 0)
			{
				LOG_CRITICAL("[packet_capture] Raw capture queue overflow; userspace drops detected drops={}", drops);
			}
		}

		return 0;
	}

	bool BPFLoader::Load(BoundedEventQueue<NetworkEvent>& queue)
	{
		m_context.queue = &queue;
		m_context.userspaceDrops.store(0, std::memory_order_relaxed);

		const std::string& bpfPath = Config::Get().bpfObjectPath;
		object = bpf_object__open_file(bpfPath.c_str(), nullptr);
		if (!object)
		{
			LOG_ERROR("[packet_capture] Failed to open BPF object path='{}' error='{}'", bpfPath, ErrnoText());
			return false;
		}
		if (int err = bpf_object__load(object); err != 0)
		{
			LOG_ERROR("[packet_capture] Failed to load BPF object path='{}' error='{}'", bpfPath, ErrnoText(err));
			Unload();
			return false;
		}

		sendLink = AttachRequiredProgram(object, "trace_send");
		if (!sendLink) { Unload(); return false; }

		recvLink = AttachRequiredProgram(object, "trace_recv");
		if (!recvLink) { Unload(); return false; }

		stateLink = AttachRequiredProgram(object, "trace_set_state");
		if (!stateLink) { Unload(); return false; }

		processExitLink = AttachRequiredProgram(object, "trace_process_exit");
		if (!processExitLink) { Unload(); return false; }

		udpSendLink = AttachRequiredProgram(object, "trace_udp_send");
		if (!udpSendLink) { Unload(); return false; }

		udpRecvLink = AttachRequiredProgram(object, "trace_udp_recv");
		if (!udpRecvLink) { Unload(); return false; }

		if (bpf_program* udpv6_send_program = bpf_object__find_program_by_name(object, "trace_udpv6_send"))
		{
			udpv6SendLink = bpf_program__attach(udpv6_send_program);
			if (!udpv6SendLink)
			{
				LOG_WARN("[packet_capture] Failed to attach optional BPF program; native IPv6 UDP egress capture unavailable program=trace_udpv6_send error='{}'",
					ErrnoText());
			}
		}
		else
		{
			LOG_DEBUG("[packet_capture] Optional BPF program not present program=trace_udpv6_send");
		}

		if (bpf_program* udpv6_recv_program = bpf_object__find_program_by_name(object, "trace_udpv6_recv"))
		{
			udpv6RecvLink = bpf_program__attach(udpv6_recv_program);
			if (!udpv6RecvLink)
			{
				LOG_WARN("[packet_capture] Failed to attach optional BPF program; native IPv6 UDP ingress capture unavailable program=trace_udpv6_recv error='{}'",
					ErrnoText());
			}
		}
		else
		{
			LOG_DEBUG("[packet_capture] Optional BPF program not present program=trace_udpv6_recv");
		}

		tracked_map = bpf_object__find_map_by_name(object, "tracked_pids");
		if (!tracked_map)
		{
			LOG_WARN("[packet_capture] BPF map not found; process exit tracking disabled map=tracked_pids");
		}
		ringbuf_drops_map = bpf_object__find_map_by_name(object, "ringbuf_drops");
		if (!ringbuf_drops_map)
		{
			LOG_WARN("[packet_capture] BPF map not found; kernel ringbuf drop counter unavailable map=ringbuf_drops");
		}

		bpf_map* map = bpf_object__find_map_by_name(object, "events");
		if (!map)
		{
			LOG_ERROR("[packet_capture] Required BPF map not found map=events");
			Unload();
			return false;
		}

		ringBuffer = ring_buffer__new(bpf_map__fd(map), &BPFLoader::HandleEvent, &m_context, nullptr);
		if (!ringBuffer)
		{
			LOG_ERROR("[packet_capture] Failed to create BPF ring buffer map=events error='{}'", ErrnoText());
			Unload();
			return false;
		}

		LOG_INFO("[packet_capture] Packet capture BPF loaded path='{}' ipv6_udp_egress={} ipv6_udp_ingress={}",
			bpfPath, udpv6SendLink != nullptr, udpv6RecvLink != nullptr);
		return true;
	}

	void BPFLoader::Unload()
	{
		const bool wasLoaded = (object != nullptr || ringBuffer != nullptr);
		if (ringBuffer)
		{
			ring_buffer__free(ringBuffer);
			ringBuffer = nullptr;
		}

		if (recvLink)
		{
			bpf_link__destroy(recvLink);
			recvLink = nullptr;
		}

		if (sendLink)
		{
			bpf_link__destroy(sendLink);
			sendLink = nullptr;
		}

		if (stateLink)
		{
			bpf_link__destroy(stateLink);
			stateLink = nullptr;
		}

		if (processExitLink)
		{
			bpf_link__destroy(processExitLink);
			processExitLink = nullptr;
		}

		if (udpSendLink)
		{
			bpf_link__destroy(udpSendLink);
			udpSendLink = nullptr;
		}

		if (udpRecvLink)
		{
			bpf_link__destroy(udpRecvLink);
			udpRecvLink = nullptr;
		}

		if (udpv6SendLink)
		{
			bpf_link__destroy(udpv6SendLink);
			udpv6SendLink = nullptr;
		}

		if (udpv6RecvLink)
		{
			bpf_link__destroy(udpv6RecvLink);
			udpv6RecvLink = nullptr;
		}

		if (object)
		{
			bpf_object__close(object);
			object = nullptr;
		}

		tracked_map = nullptr;
		ringbuf_drops_map = nullptr;

		if (wasLoaded)
		{
			LOG_INFO("[packet_capture] Packet capture BPF unloaded userspace_drops={}", UserspaceDrops());
		}
	}

	void BPFLoader::Poll()
	{
		ring_buffer__poll(ringBuffer, 100);
		if (ringBuffer)
		{
			ring_buffer__poll(ringBuffer, 100);
		}
	}

	bool netscope::BPFLoader::TrackPid(uint32_t pid) const
	{
		if (!tracked_map)
		{
			return false;
		}
		uint8_t val = 1;
		const int err = bpf_map__update_elem(tracked_map, &pid, sizeof(pid), &val, sizeof(val), BPF_ANY);
		if (err != 0)
		{
			LOG_WARN("[packet_capture] Failed to track pid in BPF map pid={} error='{}'", pid, ErrnoText(err));
			return false;
		}
		return true;
	}

	void netscope::BPFLoader::UntrackPid(uint32_t pid) const
	{
		if (!tracked_map) 
		{
			return;
		}
		const int err = bpf_map__delete_elem(tracked_map, &pid, sizeof(pid), BPF_ANY);
		if (err != 0 && err != -ENOENT && errno != ENOENT)
		{
			LOG_DEBUG("[packet_capture] Failed to untrack pid from BPF map pid={} error='{}'", pid, ErrnoText(err));
		}
	}

	uint64_t BPFLoader::UserspaceDrops() const
	{
		return m_context.userspaceDrops.load(std::memory_order_relaxed);
	}

	uint64_t BPFLoader::KernelRingbufDrops() const
	{
		if (!ringbuf_drops_map)
		{
			return 0;
		}
		uint32_t key = 0;
		uint64_t count = 0;
		if (bpf_map__lookup_elem(ringbuf_drops_map, &key, sizeof(key), &count, sizeof(count), 0) != 0)
		{
			return 0;
		}
		return count;
	}

	bool BPFLoader::IsCaptureDegraded() const
	{
		return UserspaceDrops() > 0 || KernelRingbufDrops() > 0;
	}
}
