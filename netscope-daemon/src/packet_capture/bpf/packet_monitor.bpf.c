#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wmissing-declarations"
#include "vmlinux.h"
#pragma clang diagnostic pop

#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_endian.h>

#include "bpf_network_event.h"

#define PACKET				0
#define CONNECTION_CLOSE	1
#define PROCESS_EXIT		2

#define DIRECTION_IN		0
#define DIRECTION_OUT		1

#define AF_INET				2
#define AF_INET6			10

struct
{
	__uint(type, BPF_MAP_TYPE_RINGBUF);
	__uint(max_entries, 8 << 20);
} events SEC(".maps");

struct
{
	__uint(type, BPF_MAP_TYPE_HASH);
	__uint(max_entries, 1024);
	__type(key, __u32);
	__type(value, __u8);
} tracked_pids SEC(".maps");

struct
{
	__uint(type, BPF_MAP_TYPE_ARRAY);
	__uint(max_entries, 1);
	__type(key, __u32);
	__type(value, __u64);
} ringbuf_drops SEC(".maps");

static __always_inline void record_ringbuf_drop(void)
{
	__u32 key = 0;
	__u64* count = bpf_map_lookup_elem(&ringbuf_drops, &key);
	if (count)
	{
		__sync_fetch_and_add(count, 1);
	}
}

static __always_inline bool is_ipv6_zero(const struct in6_addr* addr)
{
	__u32 w[4] = {};
	__builtin_memcpy(w, addr, 16);
	return (w[0] | w[1] | w[2] | w[3]) == 0;
}

static __always_inline bool is_ipv6_v4mapped(const struct in6_addr* addr)
{
	__u32 w[4] = {};
	__builtin_memcpy(w, addr, 16);
	return w[0] == 0 && w[1] == 0 && w[2] == bpf_htonl(0x0000ffff);
}

static __always_inline bool is_ipv6_loopback(const struct in6_addr* addr)
{
	__u32 w[4] = {};
	__builtin_memcpy(w, addr, 16);
	if (w[0] == 0 && w[1] == 0 && w[2] == 0 && w[3] == bpf_htonl(1))
	{
		return true;
	}
	if (w[0] == 0 && w[1] == 0 && w[2] == bpf_htonl(0x0000ffff))
	{
		__u8 first_octet = ((const __u8*)&w[3])[0];
		if (first_octet == 0x7F)
		{
			return true;
		}
	}
	return false;
}

static __always_inline void make_v4mapped_ipv6(__u32 ipv4_be, struct in6_addr* out)
{
	__u32 words[4];
	words[0] = 0;
	words[1] = 0;
	words[2] = bpf_htonl(0x0000ffff);
	words[3] = ipv4_be;
	__builtin_memcpy(out, words, 16);
}

/*
 * Read the interface index from the socket's cached route.
 * sk->sk_dst_cache points to a dst_entry whose dev field is
 * the net_device the kernel resolved for this socket.
 * Returns 0 if any pointer in the chain is NULL.
 */
static __always_inline __u32 read_sk_ifindex(struct sock* sk)
{
	struct dst_entry* dst = BPF_CORE_READ(sk, sk_dst_cache);
	if (dst)
	{
		struct net_device* dev = BPF_CORE_READ(dst, dev);
		if (dev)
		{
			__u32 idx = BPF_CORE_READ(dev, ifindex);
			if (idx != 0)
			{
				return idx;
			}
		}
	}

	int bound_if = BPF_CORE_READ(sk, __sk_common.skc_bound_dev_if);
	return bound_if > 0 ? (__u32)bound_if : 0;
}

static __always_inline int emit_tcp_event(struct sock* sk, __u8 protocol, __u64 bytes, __u8 direction)
{
	u64 pid_tgid = bpf_get_current_pid_tgid();
	__u32 pid = pid_tgid >> 32;
	__u32 tid = (__u32)pid_tgid;

	struct bpf_network_event* event = bpf_ringbuf_reserve(&events, sizeof(*event), 0);
	if (!event)
	{
		record_ringbuf_drop();
		return 0;
	}

	event->pid = pid;
	event->tid = tid;

	event->type = PACKET;
	event->protocol = protocol;
	event->family = BPF_CORE_READ(sk, __sk_common.skc_family);

	event->data.packet.bytes = bytes;
	event->data.packet.direction = direction;

	if (event->family == AF_INET)
	{
		event->source.ipv4 = BPF_CORE_READ(sk, __sk_common.skc_rcv_saddr);
		event->destination.ipv4 = BPF_CORE_READ(sk, __sk_common.skc_daddr);
		if ((event->source.ipv4 & 0xFF) == 0x7F || (event->destination.ipv4 & 0xFF) == 0x7F)
		{
			bpf_ringbuf_discard(event, 0);
			return 0;
		}
		if (event->source.ipv4 == 0 && event->destination.ipv4 == 0)
		{
			bpf_ringbuf_discard(event, 0);
			return 0;
		}
	}
	else if (event->family == AF_INET6)
	{
		struct in6_addr saddr = BPF_CORE_READ(sk, __sk_common.skc_v6_rcv_saddr);
		struct in6_addr daddr = BPF_CORE_READ(sk, __sk_common.skc_v6_daddr);
		if (is_ipv6_loopback(&saddr) || is_ipv6_loopback(&daddr))
		{
			bpf_ringbuf_discard(event, 0);
			return 0;
		}
		if (is_ipv6_zero(&saddr) && is_ipv6_zero(&daddr))
		{
			bpf_ringbuf_discard(event, 0);
			return 0;
		}
		__builtin_memcpy(event->source.ipv6, &saddr, 16);
		__builtin_memcpy(event->destination.ipv6, &daddr, 16);
	}
	else
	{
		bpf_ringbuf_discard(event, 0);
		return 0;
	}

	event->source_port = BPF_CORE_READ(sk, __sk_common.skc_num);
	event->destination_port = bpf_ntohs(BPF_CORE_READ(sk, __sk_common.skc_dport));

	event->ifindex = read_sk_ifindex(sk);

	bpf_ringbuf_submit(event, 0);

	return 0;
}

SEC("fentry/tcp_sendmsg")
int BPF_PROG(trace_send, struct sock* sk, struct msghdr* msg, size_t size)
{
	return emit_tcp_event(sk, IPPROTO_TCP, size, DIRECTION_OUT);
}

SEC("fexit/tcp_recvmsg")
int BPF_PROG(trace_recv, struct sock* sk, struct msghdr* msg, size_t len, int flags)
{
	__u64 raw_ret = 0;
	if (bpf_get_func_ret(ctx, &raw_ret) != 0)
	{
		return 0;
	}
	int ret = (int)raw_ret;
	if (ret <= 0)
	{
		return 0;
	}
	return emit_tcp_event(sk, IPPROTO_TCP, (__u64)ret, DIRECTION_IN);
}

static __always_inline int emit_udp_event(struct sock* sk, struct msghdr* msg, __u64 bytes, __u8 direction)
{
	u64 pid_tgid = bpf_get_current_pid_tgid();
	__u32 pid = pid_tgid >> 32;

	struct bpf_network_event* event = bpf_ringbuf_reserve(&events, sizeof(*event), 0);
	if (!event)
	{
		record_ringbuf_drop();
		return 0;
	}

	event->pid = pid;
	event->tid = (__u32)pid_tgid;
	event->type = PACKET;
	event->protocol = IPPROTO_UDP;
	event->family = BPF_CORE_READ(sk, __sk_common.skc_family);
	event->data.packet.bytes = bytes;
	event->data.packet.direction = direction;

	event->source_port = BPF_CORE_READ(sk, __sk_common.skc_num);
	event->destination_port = bpf_ntohs(BPF_CORE_READ(sk, __sk_common.skc_dport));

	if (event->family == AF_INET)
	{
		event->source.ipv4 = BPF_CORE_READ(sk, __sk_common.skc_rcv_saddr);
		event->destination.ipv4 = BPF_CORE_READ(sk, __sk_common.skc_daddr);

		if (event->destination.ipv4 == 0 && msg)
		{
			void* msg_name = BPF_CORE_READ(msg, msg_name);
			int namelen = BPF_CORE_READ(msg, msg_namelen);
			if (msg_name && namelen >= (int)sizeof(struct sockaddr_in))
			{
				sa_family_t sa_fam = 0;
				BPF_CORE_READ_INTO(&sa_fam, (struct sockaddr*)msg_name, sa_family);
				if (sa_fam == AF_INET)
				{
					struct sockaddr_in* sin = (struct sockaddr_in*)msg_name;
					event->destination.ipv4 = BPF_CORE_READ(sin, sin_addr.s_addr);
					if (event->destination_port == 0)
					{
						event->destination_port = bpf_ntohs(BPF_CORE_READ(sin, sin_port));
					}
				}
			}
		}

		if ((event->source.ipv4 & 0xFF) == 0x7F || (event->destination.ipv4 & 0xFF) == 0x7F)
		{
			bpf_ringbuf_discard(event, 0);
			return 0;
		}
		if (event->source.ipv4 == 0 && event->destination.ipv4 == 0)
		{
			bpf_ringbuf_discard(event, 0);
			return 0;
		}
	}
	else if (event->family == AF_INET6)
	{
		struct in6_addr saddr = BPF_CORE_READ(sk, __sk_common.skc_v6_rcv_saddr);
		struct in6_addr daddr = BPF_CORE_READ(sk, __sk_common.skc_v6_daddr);

		if (is_ipv6_zero(&daddr) && msg)
		{
			void* msg_name = BPF_CORE_READ(msg, msg_name);
			int namelen = BPF_CORE_READ(msg, msg_namelen);
			if (msg_name && namelen >= (int)sizeof(sa_family_t))
			{
				sa_family_t sa_fam = 0;
				BPF_CORE_READ_INTO(&sa_fam, (struct sockaddr*)msg_name, sa_family);
				if (sa_fam == AF_INET6 && namelen >= (int)sizeof(struct sockaddr_in6))
				{
					struct sockaddr_in6* sin6 = (struct sockaddr_in6*)msg_name;
					BPF_CORE_READ_INTO(&daddr, sin6, sin6_addr);
					if (event->destination_port == 0)
					{
						event->destination_port = bpf_ntohs(BPF_CORE_READ(sin6, sin6_port));
					}
				}
				else if (sa_fam == AF_INET && namelen >= (int)sizeof(struct sockaddr_in))
				{
					struct sockaddr_in* sin = (struct sockaddr_in*)msg_name;
					__u32 v4 = BPF_CORE_READ(sin, sin_addr.s_addr);
					if (v4 != 0)
					{
						make_v4mapped_ipv6(v4, &daddr);
					}
					if (event->destination_port == 0)
					{
						event->destination_port = bpf_ntohs(BPF_CORE_READ(sin, sin_port));
					}
				}
			}
		}

		if (is_ipv6_loopback(&saddr) || is_ipv6_loopback(&daddr))
		{
			bpf_ringbuf_discard(event, 0);
			return 0;
		}
		if (is_ipv6_zero(&saddr) && is_ipv6_zero(&daddr))
		{
			bpf_ringbuf_discard(event, 0);
			return 0;
		}

		__builtin_memcpy(event->source.ipv6, &saddr, 16);
		__builtin_memcpy(event->destination.ipv6, &daddr, 16);
	}
	else
	{
		bpf_ringbuf_discard(event, 0);
		return 0;
	}

	event->ifindex = read_sk_ifindex(sk);

	bpf_ringbuf_submit(event, 0);
	return 0;
}

SEC("fentry/udp_sendmsg")
int BPF_PROG(trace_udp_send, struct sock* sk, struct msghdr* msg, size_t size)
{
	return emit_udp_event(sk, msg, size, DIRECTION_OUT);
}

SEC("fexit/udp_recvmsg")
int BPF_PROG(trace_udp_recv, struct sock* sk, struct msghdr* msg, size_t len, int flags)
{
	__u64 raw_ret = 0;
	if (bpf_get_func_ret(ctx, &raw_ret) != 0)
	{
		return 0;
	}
	int ret = (int)raw_ret;
	if (ret <= 0)
	{
		return 0;
	}
	return emit_udp_event(sk, msg, (__u64)ret, DIRECTION_IN);
}

SEC("fentry/udpv6_sendmsg")
int BPF_PROG(trace_udpv6_send, struct sock* sk, struct msghdr* msg, size_t size)
{
	if (BPF_CORE_READ(sk, __sk_common.skc_family) != AF_INET6)
	{
		return 0;
	}

	// udpv6_sendmsg delegates IPv4-mapped destinations directly to udp_sendmsg();
	// skip here so trace_udp_send captures it once without double-counting.
	struct in6_addr daddr = BPF_CORE_READ(sk, __sk_common.skc_v6_daddr);
	if (is_ipv6_v4mapped(&daddr))
	{
		return 0;
	}
	if (is_ipv6_zero(&daddr) && msg)
	{
		void* msg_name = BPF_CORE_READ(msg, msg_name);
		int namelen = BPF_CORE_READ(msg, msg_namelen);
		if (msg_name && namelen >= (int)sizeof(sa_family_t))
		{
			sa_family_t sa_fam = 0;
			BPF_CORE_READ_INTO(&sa_fam, (struct sockaddr*)msg_name, sa_family);
			if (sa_fam == AF_INET)
			{
				return 0;
			}
			if (sa_fam == AF_INET6 && namelen >= (int)sizeof(struct sockaddr_in6))
			{
				struct sockaddr_in6* sin6 = (struct sockaddr_in6*)msg_name;
				struct in6_addr msg_addr = {};
				BPF_CORE_READ_INTO(&msg_addr, sin6, sin6_addr);
				if (is_ipv6_v4mapped(&msg_addr))
				{
					return 0;
				}
			}
		}
	}

	return emit_udp_event(sk, msg, size, DIRECTION_OUT);
}

SEC("fexit/udpv6_recvmsg")
int BPF_PROG(trace_udpv6_recv, struct sock* sk, struct msghdr* msg, size_t len, int flags)
{
	__u64 raw_ret = 0;
	if (bpf_get_func_ret(ctx, &raw_ret) != 0)
	{
		return 0;
	}
	int ret = (int)raw_ret;
	if (ret <= 0)
	{
		return 0;
	}
	return emit_udp_event(sk, msg, (__u64)ret, DIRECTION_IN);
}

SEC("fentry/tcp_set_state")
int BPF_PROG(trace_set_state, struct sock* sk, int state)
{
	if (state != TCP_CLOSE)
	{
		return 0;
	}

	struct bpf_network_event* event;

	event = bpf_ringbuf_reserve(&events, sizeof(*event), 0);
	if (!event)
	{
		record_ringbuf_drop();
		return 0;
	}

	event->type = CONNECTION_CLOSE;
	event->protocol = BPF_CORE_READ(sk, sk_protocol);
	event->family = BPF_CORE_READ(sk, __sk_common.skc_family);

	if (event->family == AF_INET)
	{
		event->source.ipv4 = BPF_CORE_READ(sk, __sk_common.skc_rcv_saddr);
		event->destination.ipv4 = BPF_CORE_READ(sk, __sk_common.skc_daddr);

		if ((event->source.ipv4 & 0xFF) == 0x7F ||
			(event->destination.ipv4 & 0xFF) == 0x7F)
		{
			bpf_ringbuf_discard(event, 0);
			return 0;
		}
	}
	else if (event->family == AF_INET6)
	{
		struct in6_addr saddr = BPF_CORE_READ(sk, __sk_common.skc_v6_rcv_saddr);
		struct in6_addr daddr = BPF_CORE_READ(sk, __sk_common.skc_v6_daddr);
		if (is_ipv6_loopback(&saddr) || is_ipv6_loopback(&daddr))
		{
			bpf_ringbuf_discard(event, 0);
			return 0;
		}
		__builtin_memcpy(event->source.ipv6, &saddr, 16);
		__builtin_memcpy(event->destination.ipv6, &daddr, 16);
	}
	else
	{
		bpf_ringbuf_discard(event, 0);
		return 0;
	}

	event->source_port = BPF_CORE_READ(sk, __sk_common.skc_num);
	event->destination_port = bpf_ntohs(BPF_CORE_READ(sk, __sk_common.skc_dport));

	int err = BPF_CORE_READ(sk, sk_err);
	__u8 shutdown = BPF_CORE_READ(sk, sk_shutdown);

	event->data.close.err = err;
	event->data.close.shutdown_mask = shutdown;
	event->ifindex = read_sk_ifindex(sk);

	bpf_ringbuf_submit(event, 0);
	return 0;
}

SEC("tp_btf/sched_process_exit")
int BPF_PROG(trace_process_exit, struct task_struct* task)
{
	__u32 pid = BPF_CORE_READ(task, tgid);
	__u32 tid = BPF_CORE_READ(task, pid);

	if (pid != tid)
	{
		return 0;
	}

	__u8* tracked = bpf_map_lookup_elem(&tracked_pids, &pid);
	if (!tracked)
	{
		return 0;
	}

	struct bpf_network_event* event = bpf_ringbuf_reserve(&events, sizeof(*event), 0);
	if (!event)
	{
		record_ringbuf_drop();
		return 0;
	}

	event->type = PROCESS_EXIT;
	event->pid = pid;
	event->tid = tid;

	event->protocol = 0;
	event->family = 0;
	event->source_port = 0;
	event->destination_port = 0;
	event->ifindex = 0;

	bpf_ringbuf_submit(event, 0);

	bpf_map_delete_elem(&tracked_pids, &pid);

	return 0;
}

char LICENSE[] SEC("license") = "GPL";
