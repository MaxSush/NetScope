#pragma once

#include <functional>
#include "model/IPAddress.h"
#include "model/Endpoint.h"
#include "model/FlowKey.h"

#include <hash/HashUtils.h>

namespace std
{
	template<>
	struct hash<flowtail::flow::IPAddress>
	{
		size_t operator()(const flowtail::flow::IPAddress& ip) const
		{
			std::size_t seed = 0;

			flowtail::HashCombine(seed, ip.m_family);

			if (ip.IsIPv4())
			{
				flowtail::HashCombine(seed, ip.m_address.ipv4);

			}
			else 
			{
				for (uint8_t byte : ip.m_address.ipv6)
				{
					flowtail::HashCombine(seed, byte);
				}
			}

			return seed;
		}
	};

	template<>
	struct hash<flowtail::flow::Endpoint>
	{
		size_t operator()(const flowtail::flow::Endpoint& endpoint) const
		{
			size_t seed = 0;

			flowtail::HashCombine(seed, endpoint.address);
			flowtail::HashCombine(seed, endpoint.port);

			return seed;
		}
	};

	template<>
	struct hash<flowtail::flow::FlowKey>
	{
		size_t operator()(const flowtail::flow::FlowKey& key) const
		{
			size_t seed = 0;

			flowtail::HashCombine(seed, key.source);
			flowtail::HashCombine(seed, key.destination);
			flowtail::HashCombine(seed, key.protocol);

			return seed;
		}
	};

}