#include "CliOptions.h"

#include <sstream>

namespace netscope
{
	Expected<DaemonCliOptions, std::string> ParseDaemonCliArgs(int argc, const char* const argv[])
	{
		DaemonCliOptions opts;
		constexpr std::string_view kConfigPrefix = "--config=";

		for (int i = 1; i < argc; ++i)
		{
			const std::string_view arg = argv[i] ? std::string_view(argv[i]) : std::string_view{};
			if (arg == "--help" || arg == "-h")
			{
				opts.showHelp = true;
			}
			else if (arg == "--version" || arg == "-v")
			{
				opts.showVersion = true;
			}
			else if (arg == "--config")
			{
				if (opts.configPath.has_value())
				{
					return std::string("Duplicate '--config' option");
				}
				if (i + 1 >= argc || !argv[i + 1] || argv[i + 1][0] == '\0')
				{
					return std::string("Option '--config' requires a non-empty file path");
				}
				opts.configPath = std::string(argv[++i]);
			}
			else if (arg.rfind(kConfigPrefix, 0) == 0)
			{
				if (opts.configPath.has_value())
				{
					return std::string("Duplicate '--config' option");
				}
				const std::string_view value = arg.substr(kConfigPrefix.size());
				if (value.empty())
				{
					return std::string("Option '--config=' requires a non-empty file path");
				}
				opts.configPath = std::string(value);
			}
			else if (!arg.empty() && arg.front() == '-')
			{
				return std::string("Unknown option: ") + std::string(arg);
			}
			else
			{
				return std::string("Unexpected positional argument: ") + std::string(arg);
			}
		}

		return opts;
	}

	std::string FormatDaemonUsage(std::string_view programName)
	{
		const std::string_view exe = programName.empty() ? std::string_view("netscoped") : programName;
		std::ostringstream oss;
		oss << "Usage: " << exe << " [OPTIONS]\n\n"
			<< "Options:\n"
			<< "  --config <path>   Load explicit TOML configuration file (fails fast if missing or invalid)\n"
			<< "  -h, --help        Show this help message and exit\n"
			<< "  -v, --version     Print version information and exit\n";
		return oss.str();
	}
}
