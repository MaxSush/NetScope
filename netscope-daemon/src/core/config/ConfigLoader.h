#pragma once

#include "Config.h"

#include <optional>
#include <string>

#include <utilities/Expected.h>

namespace netscope
{
	class ConfigLoader
	{
	public:
		static Config Load(
			const std::optional<std::string>& overridePath = std::nullopt,
			const std::string& systemConfigPath = "/etc/netscope/netscope-config.toml",
			const std::optional<std::string>& userConfigPath = std::nullopt);

		/// Loads configuration strictly: fails fast on missing/unreadable/malformed explicit `--config`
		/// or malformed/invalid TOML values in any loaded file.
		static Expected<Config, std::string> LoadStrict(
			const std::optional<std::string>& overridePath = std::nullopt,
			const std::string& systemConfigPath = "/etc/netscope/netscope-config.toml",
			const std::optional<std::string>& userConfigPath = std::nullopt);

	private:
		static void ApplyFile(Config& config, const std::string& path);
		static std::optional<std::string> TryApplyFile(Config& config, const std::string& path, bool strict);
	};
}