#pragma once

#include <cstdint>
#include "ProcessInfo.h"

namespace flowtail::process
{
	struct ConnectionInfo
	{
		uint64_t inode;
		ProcessInfo process;
	};
}