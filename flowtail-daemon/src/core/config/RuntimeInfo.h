#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace flowtail
{
	inline constexpr const char* DEFAULT_SYSTEM_RUNTIME_PATH = "/run/flowtail/runtime.toml";

	struct RuntimeInfoData
	{
		uint32_t daemonPid = 0;
		uint64_t instanceId = 0;
		std::string socketPath;
		std::string databasePath;
		std::string configPath;
	};

	std::string NormalizeAbsolutePath(const std::string& rawPath);

	// Ordered user-private fallback paths ($XDG_RUNTIME_DIR/flowtail/runtime.toml,
	// then $XDG_STATE_HOME or $HOME/.local/state/flowtail/runtime.toml). Never uses /tmp.
	std::vector<std::string> DefaultUserFallbackRuntimePaths();

	// Atomically writes runtime metadata TOML to primaryPath (default "/run/flowtail/runtime.toml"),
	// falling back to fallbackPaths if primaryPath is not writable.
	// Returns the written path on success, or std::nullopt on failure.
	std::optional<std::string> WriteRuntimeInfo(
		const RuntimeInfoData& data,
		const std::string& primaryPath = DEFAULT_SYSTEM_RUNTIME_PATH,
		const std::vector<std::string>& fallbackPaths = DefaultUserFallbackRuntimePaths());
}
