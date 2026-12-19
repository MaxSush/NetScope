#include "RuntimeInfo.h"

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <logger/Logger.h>
#include <sstream>
#include <string_view>
#include <sys/stat.h>
#include <toml++/toml.h>
#include <unistd.h>

namespace fs = std::filesystem;

namespace netscope
{
	namespace
	{
		bool WriteAll(int fd, std::string_view bytes)
		{
			size_t written = 0;
			while (written < bytes.size())
			{
				const ssize_t n = ::write(fd, bytes.data() + written, bytes.size() - written);
				if (n > 0)
				{
					written += static_cast<size_t>(n);
				}
				else if (n == -1 && errno == EINTR)
				{
					continue;
				}
				else
				{
					return false;
				}
			}
			return true;
		}

		bool TryWriteTomlAtomically(
			const fs::path& targetPath,
			const toml::table& tbl,
			uint32_t pid,
			mode_t dirMode,
			mode_t fileMode)
		{
			std::error_code ec;
			const fs::path parent = targetPath.parent_path();
			if (!parent.empty())
			{
				const bool existedBefore = fs::exists(parent, ec);
				fs::create_directories(parent, ec);
				if (ec)
				{
					LOG_DEBUG("[core] Failed to create runtime info directory path='{}' error='{}'", parent.string(), ec.message());
					return false;
				}
				if (!existedBefore)
				{
					::chmod(parent.c_str(), dirMode);
				}
			}

			std::ostringstream oss;
			oss << tbl << '\n';
			const std::string payload = oss.str();

			const fs::path tmpPath(targetPath.string() + ".tmp." + std::to_string(pid));
			::unlink(tmpPath.c_str());
			const int fd = ::open(
				tmpPath.c_str(),
				O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
				fileMode);
			if (fd < 0)
			{
				LOG_DEBUG("[core] Failed to open runtime info temp file path='{}' error='{}'", tmpPath.string(), std::strerror(errno));
				return false;
			}

			const bool writeOk = WriteAll(fd, payload);
			const int writeErr = errno;
			const bool closeOk = (::close(fd) == 0);
			if (!writeOk || !closeOk)
			{
				LOG_DEBUG("[core] Failed to write runtime info temp file path='{}' error='{}'", tmpPath.string(), std::strerror(writeErr));
				fs::remove(tmpPath, ec);
				return false;
			}

			::chmod(tmpPath.c_str(), fileMode);
			fs::rename(tmpPath, targetPath, ec);
			if (ec)
			{
				LOG_DEBUG("[core] Failed to rename runtime info file target='{}' error='{}'", targetPath.string(), ec.message());
				fs::remove(tmpPath, ec);
				return false;
			}

			return true;
		}

		void RemoveFiles(const std::vector<std::string>& paths, size_t startIndex = 0)
		{
			std::error_code ec;
			for (size_t i = startIndex; i < paths.size(); ++i)
			{
				if (!paths[i].empty())
				{
					fs::remove(paths[i], ec);
				}
			}
		}
	}

	std::string NormalizeAbsolutePath(const std::string& rawPath)
	{
		if (rawPath.empty())
		{
			return {};
		}
		std::error_code ec;
		fs::path abs = fs::absolute(fs::path(rawPath), ec);
		if (ec)
		{
			return rawPath;
		}
		return abs.lexically_normal().string();
	}

	std::vector<std::string> DefaultUserFallbackRuntimePaths()
	{
		std::vector<std::string> paths;

		if (const char* xdgRuntime = std::getenv("XDG_RUNTIME_DIR"); xdgRuntime && xdgRuntime[0] != '\0')
		{
			paths.push_back((fs::path(xdgRuntime) / "netscope" / "runtime.toml").string());
		}

		if (const char* xdgState = std::getenv("XDG_STATE_HOME"); xdgState && xdgState[0] != '\0')
		{
			paths.push_back((fs::path(xdgState) / "netscope" / "runtime.toml").string());
		}
		else if (const char* home = std::getenv("HOME"); home && home[0] != '\0')
		{
			paths.push_back((fs::path(home) / ".local" / "state" / "netscope" / "runtime.toml").string());
		}

		return paths;
	}

	std::optional<std::string> WriteRuntimeInfo(
		const RuntimeInfoData& data,
		const std::string& primaryPath,
		const std::vector<std::string>& fallbackPaths)
	{
		toml::table tbl;
		tbl.insert("schema_version", static_cast<int64_t>(1));
		tbl.insert("daemon_pid", static_cast<int64_t>(data.daemonPid));
		// Store uint64_t instance_id as string because TOML integers are signed 64-bit.
		tbl.insert("instance_id", std::to_string(data.instanceId));
		tbl.insert("socket_path", data.socketPath);
		tbl.insert("database_path", data.databasePath);
		if (!data.configPath.empty())
		{
			tbl.insert("config_path", data.configPath);
		}

		if (!primaryPath.empty() &&
			TryWriteTomlAtomically(primaryPath, tbl, data.daemonPid, 0755, 0644))
		{
			RemoveFiles(fallbackPaths);
			return primaryPath;
		}

		for (size_t i = 0; i < fallbackPaths.size(); ++i)
		{
			const auto& candidate = fallbackPaths[i];
			if (candidate.empty() || candidate == primaryPath)
			{
				continue;
			}
			if (TryWriteTomlAtomically(candidate, tbl, data.daemonPid, 0700, 0600))
			{
				RemoveFiles(fallbackPaths, i + 1);
				return candidate;
			}
		}

		return std::nullopt;
	}
}
