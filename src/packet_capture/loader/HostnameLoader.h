#pragma once

#include <cstdint>
#include <vector>
#include <set>

#include <cache/DnsCache.h>

struct bpf_object;
struct ring_buffer;

namespace netscope
{
	class HostnameLoader
	{
	public:
		explicit HostnameLoader(hostname::DnsCache& cache);

		bool Load();
		void Unload();

		void Poll();

	private:
		hostname::DnsCache& m_cache;

		bpf_object* m_bpfObject = nullptr;
		ring_buffer* m_ringBuffer = nullptr;

		struct TcAttachment
		{
			int ifindex;
			bool hookCreated;
			bool ingress;
			uint32_t ingressHandle;
			uint32_t ingressPriority;
			bool egress;
			uint32_t egressHandle;
			uint32_t egressPriority;
		};

		std::vector<TcAttachment> m_attachments;

		bool AttachTc();
		void DetachTc();

		static int HandleEvent(void* ctx, void* data, size_t size);
	};
}