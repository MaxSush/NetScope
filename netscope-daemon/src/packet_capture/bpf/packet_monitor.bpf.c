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

#ifndef SOL_IP
#define SOL_IP				0
#endif
#ifndef IP_PKTINFO
#define IP_PKTINFO			8
#endif
#ifndef SOL_IPV6
#define SOL_IPV6			41
#endif
#ifndef IPV6_PKTINFO
#define IPV6_PKTINFO		50
#endif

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

static __always_inline bool is_ipv4_multicast(__u32 ipv4_be)
{
	return (bpf_ntohl(ipv4_be) & 0xF0000000U) == 0xE0000000U;
}

static __always_inline bool is_ipv6_multicast(const struct in6_addr* addr)
{
	const __u8* bytes = (const __u8*)addr;
	return bytes[0] == 0xFF;
}

struct netscope_cmsghdr
{
	__u64 cmsg_len;
	__s32 cmsg_level;
	__s32 cmsg_type;
};

struct netscope_in_pktinfo
{
	__s32 ipi_ifindex;
	__u32 ipi_spec_dst;
	__u32 ipi_addr;
};

struct netscope_in6_pktinfo
{
	struct in6_addr ipi6_addr;
	__s32 ipi6_ifindex;
};

static __always_inline long read_msg_ctl(void* dst, __u32 size, const void* src, bool is_user)
{
	if (is_user)
	{
		return bpf_probe_read_user(dst, size, src);
	}
	return bpf_probe_read_kernel(dst, size, src);
}

#define NETSCOPE_MAX_CMSG_ITEMS 4
#define NETSCOPE_MAX_CMSG_OFFSET 256
#define NETSCOPE_MAX_CMSG_STEP 128

static __always_inline __u32 read_cmsg_ifindex(const struct msghdr* msg, __u8 family)
{
	__u64 controllen = BPF_CORE_READ(msg, msg_controllen);
	if (controllen < sizeof(struct netscope_cmsghdr))
	{
		return 0;
	}

	void* msg_control = BPF_CORE_READ(msg, msg_control);
	if (!msg_control)
	{
		return 0;
	}

	bool is_user = false;
	if (bpf_core_field_exists(msg->msg_control_is_user))
	{
		is_user = BPF_CORE_READ_BITFIELD_PROBED(msg, msg_control_is_user) != 0;
	}

	__u32 off = 0;
	const __u64 align = 8ULL;

#pragma unroll
	for (int i = 0; i < NETSCOPE_MAX_CMSG_ITEMS; ++i)
	{
		if (off > NETSCOPE_MAX_CMSG_OFFSET || (__u64)off + sizeof(struct netscope_cmsghdr) > controllen)
		{
			break;
		}

		struct netscope_cmsghdr cmsg = {};
		if (read_msg_ctl(&cmsg, sizeof(cmsg), (const char*)msg_control + off, is_user) != 0)
		{
			break;
		}

		if (cmsg.cmsg_len < sizeof(struct netscope_cmsghdr) || cmsg.cmsg_len > NETSCOPE_MAX_CMSG_STEP)
		{
			break;
		}

		if (family == AF_INET6 &&
			cmsg.cmsg_level == SOL_IPV6 &&
			cmsg.cmsg_type == IPV6_PKTINFO &&
			cmsg.cmsg_len >= sizeof(struct netscope_cmsghdr) + sizeof(struct netscope_in6_pktinfo) &&
			(__u64)off + sizeof(struct netscope_cmsghdr) + sizeof(struct netscope_in6_pktinfo) <= controllen)
		{
			struct netscope_in6_pktinfo pkt6 = {};
			if (read_msg_ctl(&pkt6, sizeof(pkt6), (const char*)msg_control + off + sizeof(struct netscope_cmsghdr), is_user) == 0 &&
				pkt6.ipi6_ifindex > 0)
			{
				return (__u32)pkt6.ipi6_ifindex;
			}
		}
		else if (family == AF_INET &&
			cmsg.cmsg_level == SOL_IP &&
			cmsg.cmsg_type == IP_PKTINFO &&
			cmsg.cmsg_len >= sizeof(struct netscope_cmsghdr) + sizeof(struct netscope_in_pktinfo) &&
			(__u64)off + sizeof(struct netscope_cmsghdr) + sizeof(struct netscope_in_pktinfo) <= controllen)
		{
			struct netscope_in_pktinfo pkt4 = {};
			if (read_msg_ctl(&pkt4, sizeof(pkt4), (const char*)msg_control + off + sizeof(struct netscope_cmsghdr), is_user) == 0 &&
				pkt4.ipi_ifindex > 0)
			{
				return (__u32)pkt4.ipi_ifindex;
			}
		}

		__u64 step = (cmsg.cmsg_len + (align - 1)) & ~(align - 1);
		if (step < sizeof(struct netscope_cmsghdr) || step > NETSCOPE_MAX_CMSG_STEP)
		{
			break;
		}
		off += (__u32)step;
	}

	return 0;
}

static __always_inline __u32 read_msg_scope_ifindex(const struct msghdr* msg, __u8 family)
{
	if (family != AF_INET6 || !msg)
	{
		return 0;
	}

	void* msg_name = BPF_CORE_READ(msg, msg_name);
	int namelen = BPF_CORE_READ(msg, msg_namelen);
	if (!msg_name || namelen < (int)sizeof(struct sockaddr_in6))
	{
		return 0;
	}

	sa_family_t sa_fam = 0;
	BPF_CORE_READ_INTO(&sa_fam, (struct sockaddr*)msg_name, sa_family);
	if (sa_fam != AF_INET6)
	{
		return 0;
	}

	return BPF_CORE_READ((struct sockaddr_in6*)msg_name, sin6_scope_id);
}

static __always_inline __u32 read_udp_ifindex(
	struct sock* sk,
	const struct msghdr* msg,
	__u8 family,
	bool is_multicast,
	bool is_unconnected,
	__u8 direction,
	__u32 pre_read_scope_ifindex,
	bool skip_scope_read)
{
	__u32 idx = read_sk_ifindex(sk);
	if (idx != 0)
	{
		return idx;
	}

	if (direction == DIRECTION_OUT && is_unconnected && msg)
	{
		idx = read_cmsg_ifindex(msg, family);
		if (idx != 0)
		{
			return idx;
		}
	}

	if (pre_read_scope_ifindex != 0)
	{
		return pre_read_scope_ifindex;
	}

	if (!skip_scope_read && msg)
	{
		idx = read_msg_scope_ifindex(msg, family);
		if (idx != 0)
		{
			return idx;
		}
	}

	if (direction == DIRECTION_OUT)
	{
		struct inet_sock* inet = (struct inet_sock*)sk;
		if (family == AF_INET)
		{
			if (is_multicast && bpf_core_field_exists(inet->mc_index))
			{
				int mc_if = BPF_CORE_READ(inet, mc_index);
				if (mc_if > 0)
				{
					return (__u32)mc_if;
				}
			}
			else if (!is_multicast && bpf_core_field_exists(inet->uc_index))
			{
				int uc_if = BPF_CORE_READ(inet, uc_index);
				if (uc_if > 0)
				{
					return (__u32)uc_if;
				}
			}
		}
		else if (family == AF_INET6 && bpf_core_field_exists(inet->pinet6))
		{
			struct ipv6_pinfo* np = BPF_CORE_READ(inet, pinet6);
			if (np)
			{
				if (is_multicast && bpf_core_field_exists(np->mcast_oif))
				{
					int mc_if = BPF_CORE_READ(np, mcast_oif);
					if (mc_if > 0)
					{
						return (__u32)mc_if;
					}
				}
				else if (!is_multicast && bpf_core_field_exists(np->ucast_oif))
				{
					int uc_if = BPF_CORE_READ(np, ucast_oif);
					if (uc_if > 0)
					{
						return (__u32)uc_if;
					}
				}
			}
		}
	}

	return 0;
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
	__u8 family = BPF_CORE_READ(sk, __sk_common.skc_family);
	event->type = PACKET;
	event->protocol = IPPROTO_UDP;
	event->family = family;
	event->data.packet.bytes = bytes;
	event->data.packet.direction = direction;

	event->source_port = BPF_CORE_READ(sk, __sk_common.skc_num);
	event->destination_port = bpf_ntohs(BPF_CORE_READ(sk, __sk_common.skc_dport));

	bool is_multicast = false;
	bool is_unconnected = false;
	bool skip_scope_read = (family != AF_INET6);
	__u32 pre_read_scope_ifindex = 0;

	if (family == AF_INET)
	{
		__u32 saddr4 = BPF_CORE_READ(sk, __sk_common.skc_rcv_saddr);
		__u32 daddr4 = BPF_CORE_READ(sk, __sk_common.skc_daddr);
		is_unconnected = (daddr4 == 0);

		if (is_unconnected && msg)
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
					daddr4 = BPF_CORE_READ(sin, sin_addr.s_addr);
					if (event->destination_port == 0)
					{
						event->destination_port = bpf_ntohs(BPF_CORE_READ(sin, sin_port));
					}
				}
			}
		}

		if ((saddr4 & 0xFF) == 0x7F || (daddr4 & 0xFF) == 0x7F)
		{
			bpf_ringbuf_discard(event, 0);
			return 0;
		}
		if (saddr4 == 0 && daddr4 == 0)
		{
			bpf_ringbuf_discard(event, 0);
			return 0;
		}

		event->source.ipv4 = saddr4;
		event->destination.ipv4 = daddr4;
		is_multicast = is_ipv4_multicast(daddr4);
	}
	else if (family == AF_INET6)
	{
		struct in6_addr saddr = BPF_CORE_READ(sk, __sk_common.skc_v6_rcv_saddr);
		struct in6_addr daddr = BPF_CORE_READ(sk, __sk_common.skc_v6_daddr);
		is_unconnected = is_ipv6_zero(&daddr);

		if (is_unconnected && msg)
		{
			skip_scope_read = true;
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
					pre_read_scope_ifindex = BPF_CORE_READ(sin6, sin6_scope_id);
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
		is_multicast = is_ipv6_multicast(&daddr);
	}
	else
	{
		bpf_ringbuf_discard(event, 0);
		return 0;
	}

	event->ifindex = read_udp_ifindex(
		sk,
		msg,
		family,
		is_multicast,
		is_unconnected,
		direction,
		pre_read_scope_ifindex,
		skip_scope_read);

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
