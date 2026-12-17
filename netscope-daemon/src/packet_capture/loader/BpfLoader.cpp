#include "BpfLoader.h"

#include "shared/BpfNetworkEvent.h"
#include <event/NetworkEvent.h>

#include <logger/Logger.h>

#include <cstring> 
#include <bpf/libbpf.h>

#include <config/Config.h>

namespace netscope
{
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
				LOG_CRITICAL("Raw capture queue overflow — dropped {} events in userspace; accounting incomplete", drops);
			}
		}

		return 0;
	}

	bool BPFLoader::Load(BoundedEventQueue<NetworkEvent>& queue)
	{
		m_context.queue = &queue;
		m_context.userspaceDrops.store(0, std::memory_order_relaxed);

		object = bpf_object__open_file(Config::Get().bpfObjectPath.c_str(), nullptr);
		if (!object)
		{
			return false;
		}
		if (bpf_object__load(object))
		{
			Unload();
			return false;
		}
		bpf_program* send_program = bpf_object__find_program_by_name(object, "trace_send");
		if (!send_program)
		{
			Unload();
			return false;
		}
		sendLink = bpf_program__attach(send_program);
		if (!sendLink)
		{
			Unload();
			return false;
		}

		bpf_program* recv_program = bpf_object__find_program_by_name(object, "trace_recv");
		if (!recv_program)
		{
			Unload();
			return false;
		}
		recvLink = bpf_program__attach(recv_program);
		if (!recvLink)
		{
			Unload();
			return false;
		}

		bpf_program* tcp_state_program = bpf_object__find_program_by_name(object, "trace_set_state");
		if (!tcp_state_program)
		{
			Unload();
			return false;
		}
		stateLink = bpf_program__attach(tcp_state_program);
		if (!stateLink)
		{
			Unload();
			return false;
		}

		bpf_program* process_exit_program = bpf_object__find_program_by_name(object, "trace_process_exit");
		if (!process_exit_program)
		{
			Unload();
			return false;
		}
		processExitLink = bpf_program__attach(process_exit_program);
		if (!processExitLink)
		{
			Unload();
			return false;
		}

		bpf_program* udp_send_program = bpf_object__find_program_by_name(object, "trace_udp_send");
		if (!udp_send_program)
		{
			Unload();
			return false;
		}
		udpSendLink = bpf_program__attach(udp_send_program);
		if (!udpSendLink)
		{
			Unload();
			return false;
		}

		bpf_program* udp_recv_program = bpf_object__find_program_by_name(object, "trace_udp_recv");
		if (!udp_recv_program)
		{
			Unload();
			return false;
		}
		udpRecvLink = bpf_program__attach(udp_recv_program);
		if (!udpRecvLink)
		{
			Unload();
			return false;
		}

		if (bpf_program* udpv6_send_program = bpf_object__find_program_by_name(object, "trace_udpv6_send"))
		{
			udpv6SendLink = bpf_program__attach(udpv6_send_program);
			if (!udpv6SendLink)
			{
				LOG_WARN("Failed to attach trace_udpv6_send; native IPv6 UDP egress capture unavailable");
			}
		}

		if (bpf_program* udpv6_recv_program = bpf_object__find_program_by_name(object, "trace_udpv6_recv"))
		{
			udpv6RecvLink = bpf_program__attach(udpv6_recv_program);
			if (!udpv6RecvLink)
			{
				LOG_WARN("Failed to attach trace_udpv6_recv; native IPv6 UDP ingress capture unavailable");
			}
		}

		tracked_map = bpf_object__find_map_by_name(object, "tracked_pids");
		ringbuf_drops_map = bpf_object__find_map_by_name(object, "ringbuf_drops");

		bpf_map* map = bpf_object__find_map_by_name(object, "events");
		if (!map)
		{
			Unload();
			return false;
		}

		ringBuffer = ring_buffer__new(bpf_map__fd(map), &BPFLoader::HandleEvent, &m_context, nullptr);
		if (!ringBuffer)
		{
			Unload();
			return false;
		}

		return true;
	}

	void BPFLoader::Unload()
	{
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
		return (bpf_map__update_elem(tracked_map, &pid, sizeof(pid), &val, sizeof(val), BPF_ANY) == 0);
	}

	void netscope::BPFLoader::UntrackPid(uint32_t pid) const
	{
		if (!tracked_map) 
		{
			return;
		}
		bpf_map__delete_elem(tracked_map, &pid, sizeof(pid), BPF_ANY);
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
