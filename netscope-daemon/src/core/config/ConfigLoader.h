#pragma once

#include "Config.h"

#include <optional>

namespace netscope
{
	class ConfigLoader
	{
	public:
		static Config Load(
			const std::optional<std::string>& overridePath = std::nullopt,
			const std::string& systemConfigPath = "/etc/netscope/netscope-config.toml",
			const std::optional<std::string>& userConfigPath = std::nullopt);

	private:
		static void ApplyFile(Config& config, const std::string& path);
	};
}