#include "HostnameLoader.h"

#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <cstring>

#include <bpf/libbpf.h>
#include <bpf/bpf.h>
#include <ifaddrs.h>
#include <net/if.h>

#include <logger/Logger.h>
#include <config/Config.h>
#include <bpf/bpf_hostname_event.h>
#include <parser/DnsResponseParser.h>
#include <parser/SniParser.h>

namespace netscope
{
	namespace
	{
		libbpf_print_fn_t g_prevLibbpfPrintFn = nullptr;

		// Suppress libbpf's benign extack stderr message when bpf_tc_hook_create()
		// encounters an already-existing clsact qdisc (-EEXIST).
		int FilterTcExclusivityPrint(enum libbpf_print_level level, const char* fmt, va_list args)
		{
			va_list copy;
			va_copy(copy, args);
			char buf[256];
			std::vsnprintf(buf, sizeof(buf), fmt ? fmt : "", copy);
			va_end(copy);

			if (std::strstr(buf, "Exclusivity flag on") != nullptr)
			{
				return 0;
			}
			if (g_prevLibbpfPrintFn)
			{
				return g_prevLibbpfPrintFn(level, fmt, args);
			}
			return std::vfprintf(stderr, fmt, args);
		}
	}
	HostnameLoader::HostnameLoader(hostname::DnsCache& cache)
		:m_cache(cache)
	{
	}

	bool HostnameLoader::Load()
	{
		m_bpfObject = bpf_object__open_file(Config::Get().hostnameBpfObjectPath.c_str(), nullptr);
		if (!m_bpfObject)
		{
			LOG_ERROR("Failed to open hostname_capture.bpf.o");
			return false;
		}

		if (bpf_object__load(m_bpfObject))
		{
			LOG_ERROR("Failed to load hostname_capture BPF");
			return false;
		}

		if (!AttachTc())
		{
			LOG_ERROR("Failed to attach TC programs");
			return false;
		}

		bpf_map* map = bpf_object__find_map_by_name(m_bpfObject, "hostname_events");
		if (!map)
		{
			LOG_ERROR("Failed to find hostname_events map");
			return false;
		}

		m_ringBuffer = ring_buffer__new(bpf_map__fd(map), HandleEvent, this, nullptr);

		return m_ringBuffer != nullptr;
	}

	void HostnameLoader::Unload()
	{
		DetachTc();

		if (m_ringBuffer)
		{
			ring_buffer__free(m_ringBuffer);
			m_ringBuffer = nullptr;
		}

		if (m_bpfObject)
		{
			bpf_object__close(m_bpfObject);
			m_bpfObject = nullptr;
		}
	}

	void HostnameLoader::Poll()
	{
		if (m_ringBuffer)
		{
			ring_buffer__poll(m_ringBuffer, 200);
		}
	}

	bool HostnameLoader::AttachTc()
	{
		bpf_program* dns_prog = bpf_object__find_program_by_name(m_bpfObject, "tc_dns_ingress");
		bpf_program* sni_prog = bpf_object__find_program_by_name(m_bpfObject, "tc_sni_egress");

		if (!dns_prog || !sni_prog)
		{
			LOG_ERROR("TC programs not found in BPF object");
			return false;
		}

		int dns_fd = bpf_program__fd(dns_prog);
		int sni_fd = bpf_program__fd(sni_prog);

		struct ifaddrs* ifaddr;
		if (getifaddrs(&ifaddr) == -1)
		{
			return false;
		}

		std::set<int> attached;

		for (auto* ifa = ifaddr; ifa != nullptr; ifa = ifa->ifa_next)
		{
			if (!ifa->ifa_name)
			{
				continue;
			}

			std::string name = ifa->ifa_name;
			int ifindex = if_nametoindex(name.c_str());
			if (ifindex == 0 || attached.count(ifindex))
			{
				continue;
			}

			if (name == "lo" || // not attached to loopback interface
				name.substr(0, 6) == "docker" ||
				name.substr(0, 4) == "veth" ||
				name.substr(0, 3) == "br-" ||
				name.substr(0, 5) == "virbr")
			{
				continue;
			}

			LIBBPF_OPTS(bpf_tc_hook, hook, .ifindex = ifindex, .attach_point = BPF_TC_INGRESS);
			g_prevLibbpfPrintFn = libbpf_set_print(FilterTcExclusivityPrint);
			int hookErr = bpf_tc_hook_create(&hook);
			libbpf_set_print(g_prevLibbpfPrintFn);
			g_prevLibbpfPrintFn = nullptr;

			if (hookErr != 0 && hookErr != -EEXIST)
			{
				LOG_WARN("Failed to create TC hook on {}: {}", name, std::strerror(-hookErr));
				attached.insert(ifindex);
				continue;
			}
			bool hookCreated = (hookErr == 0);

			LIBBPF_OPTS(bpf_tc_opts, dns_opts, .prog_fd = dns_fd);
			hook.attach_point = BPF_TC_INGRESS;
			bool ingress_ok = (bpf_tc_attach(&hook, &dns_opts) == 0);

			bool egress_ok = false;
			//if (name != "lo")
			//{
				LIBBPF_OPTS(bpf_tc_opts, sni_opts, .prog_fd = sni_fd);
				hook.attach_point = BPF_TC_EGRESS;
				egress_ok = (bpf_tc_attach(&hook, &sni_opts) == 0);
			//}

			if (ingress_ok || egress_ok)
			{
				m_attachments.push_back({
					ifindex,
					hookCreated,
					ingress_ok,
					(ingress_ok) ? dns_opts.handle : 0,
					(ingress_ok) ? dns_opts.priority : 0,
					egress_ok,
					(egress_ok) ? sni_opts.handle : 0,
					(egress_ok) ? sni_opts.priority : 0
				});
				LOG_INFO("TC attached to {} (dns={}, sni={})", name, ingress_ok, egress_ok);
			}
			else if (hookCreated)
			{
				hook.attach_point = static_cast<bpf_tc_attach_point>(BPF_TC_INGRESS | BPF_TC_EGRESS);
				bpf_tc_hook_destroy(&hook);
			}

			attached.insert(ifindex);
		}

		freeifaddrs(ifaddr);
		return !m_attachments.empty();
	}

	void HostnameLoader::DetachTc()
	{
		for (auto& att : m_attachments)
		{
			LIBBPF_OPTS(bpf_tc_hook, hook, .ifindex = att.ifindex);
			if (att.ingress)
			{
				LIBBPF_OPTS(bpf_tc_opts, opts,
					.handle = att.ingressHandle,
					.priority = att.ingressPriority);
				hook.attach_point = BPF_TC_INGRESS;
				bpf_tc_detach(&hook, &opts);
			}
			if (att.egress)
			{
				LIBBPF_OPTS(bpf_tc_opts, opts,
					.handle = att.egressHandle,
					.priority = att.egressPriority);
				hook.attach_point = BPF_TC_EGRESS;
				bpf_tc_detach(&hook, &opts);
			}
			if (att.hookCreated)
			{
				hook.attach_point = static_cast<bpf_tc_attach_point>(BPF_TC_INGRESS | BPF_TC_EGRESS);
				bpf_tc_hook_destroy(&hook);
			}
		}
		m_attachments.clear();
	}

	int HostnameLoader::HandleEvent(void* ctx, void* data, size_t size)
	{
		auto* self = static_cast<HostnameLoader*>(ctx);
		auto* event = static_cast<bpf_hostname_event*>(data);

		if (event->event_type == HOSTNAME_EVENT_DNS)
		{
			auto mapping = hostname::DnsResponseParser::Parse(event->payload, event->payload_len);
			if (mapping)
			{
				auto ttl = std::chrono::seconds(mapping->ttl);
				for (const auto& ip : mapping->addresses)
				{
					self->m_cache.Insert(ip, mapping->queryDomain, hostname::ResolutionSource::PASSIVE_DNS, ttl);
				}
			}
		}
		else if (event->event_type == HOSTNAME_EVENT_TLS)
		{
			auto hostname = hostname::SniParser::Parse(event->payload, event->payload_len);
			if (hostname)
			{
				flow::IPAddress ip;
				if (event->family == FAMILY_IPV4)
				{
					ip = flow::IPAddress::IPv4(event->dst_ip.ipv4);
				}
				else
				{
					std::array<uint8_t, 16> addr;
					std::memcpy(addr.data(), event->dst_ip.ipv6, 16);
					ip = flow::IPAddress::IPv6(addr);
				}

				self->m_cache.Insert(ip, *hostname, hostname::ResolutionSource::SNI, std::chrono::seconds(86400));
			}
		}
		return 0;
	}
}