#pragma once

#include <event/NetworkEvent.h>
#include <event/BoundedEventQueue.h>
#include <atomic>

struct bpf_object;
struct ring_buffer;
struct bpf_link;
struct bpf_map;

namespace netscope
{
	class BPFLoader
	{
	public:
		bool Load(BoundedEventQueue<NetworkEvent>& queue);
		void Unload();

		void Poll();

		bool TrackPid(uint32_t pid) const;
		void UntrackPid(uint32_t pid) const;

		uint64_t UserspaceDrops() const;
		uint64_t KernelRingbufDrops() const;
		bool IsCaptureDegraded() const;

	private:
		struct RingbufContext
		{
			BoundedEventQueue<NetworkEvent>* queue = nullptr;
			std::atomic<uint64_t> userspaceDrops{ 0 };
		};

		static int HandleEvent(void* ctx, void* data, size_t size);

	private:
		bpf_object* object = nullptr;
		ring_buffer* ringBuffer = nullptr;

		bpf_link* sendLink = nullptr;
		bpf_link* recvLink = nullptr;
		bpf_link* stateLink = nullptr;

		bpf_link* udpSendLink = nullptr;
		bpf_link* udpRecvLink = nullptr;
		bpf_link* udpv6SendLink = nullptr;
		bpf_link* udpv6RecvLink = nullptr;

		bpf_map* tracked_map = nullptr;
		bpf_map* ringbuf_drops_map = nullptr;
		bpf_link* processExitLink = nullptr;
		RingbufContext m_context;
	};
}