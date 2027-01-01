#pragma once

#include <cstdint>

namespace flowtail::process
{
	struct SocketInfo
	{
		uint32_t pid;
		uint64_t inode;
	};
}