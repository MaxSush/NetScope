#pragma once

#include <cstdint>
#include <string>
#include <optional>

namespace netscope::process
{
	struct ProcessInfo
	{
		uint32_t pid;
		uint64_t start_time;
		std::optional<int64_t> end_time;
		std::string name;
		std::string exe_path;
		// Accepted NetScope hierarchy parent ((0, 0) when root or boundary stopped).
		uint32_t parent_pid = 0;
		uint64_t parent_start_time = 0;
		// First-observed effective owner UID (/proc/<pid> st_uid); nullopt = unknown (admin-only).
		std::optional<uint32_t> uid;
	};
}