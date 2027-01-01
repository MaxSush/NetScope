#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <utilities/Expected.h>

namespace flowtail
{
	struct DaemonCliOptions
	{
		bool showHelp = false;
		bool showVersion = false;
		std::optional<std::string> configPath;
	};

	/// Parses `flowtaild` command-line flags (`--help`, `--version`, `--config`).
	Expected<DaemonCliOptions, std::string> ParseDaemonCliArgs(int argc, const char* const argv[]);

	/// Returns formatted CLI usage text for `flowtaild`.
	std::string FormatDaemonUsage(std::string_view programName);
}
