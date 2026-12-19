#include <gtest/gtest.h>
#include <config/CliOptions.h>
#include <config/ConfigLoader.h>
#include <config/RuntimeInfo.h>
#include <logger/Logger.h>
#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <regex>
#include <string>
#include <vector>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace netscope;

class ConfigLoaderTest : public ::testing::Test
{
protected:
    void SetUp() override
    {
        // Create a temporary directory for test config files
        m_tempDir = fs::temp_directory_path() / "netscope_test_configs";
        fs::create_directories(m_tempDir);
    }

    void TearDown() override
    {
        // Clean up temporary directory
        fs::remove_all(m_tempDir);
    }

    std::string CreateTempConfigFile(const std::string& filename, const std::string& content)
    {
        std::string path = (m_tempDir / filename).string();
        std::ofstream out(path);
        out << content;
        out.close();
        return path;
    }

    Config LoadIsolated(const std::optional<std::string>& overridePath = std::nullopt) const
    {
        return ConfigLoader::Load(
            overridePath,
            (m_tempDir / "missing_system_config.toml").string(),
            std::string{});
    }

    fs::path m_tempDir;
};

// 1. Test Defaults
TEST_F(ConfigLoaderTest, Load_Empty_ReturnsDefaults)
{
    // Pass a path that doesn't exist
    Config config = LoadIsolated("non_existent_file.toml");
    Config defaults; // Default constructed for comparison

    EXPECT_EQ(config.databasePath, defaults.databasePath);
    EXPECT_EQ(config.flowIdleTimeout, defaults.flowIdleTimeout);
    EXPECT_TRUE(config.ignoredProcesses.empty());
}

// 2. Test Override File Applies Values
TEST_F(ConfigLoaderTest, Load_OverrideFile_AppliesValues)
{
    std::string tomlContent = R"(
[general]
database_path = "/custom/path/db.sqlite"
log_level = "debug"

[flow]
idle_timeout_secs = 10
tcp_idle_hard_timeout_secs = 300

[persistence]
batch_size = 500

[retention]
retention_hours = 24
    )";

    std::string configPath = CreateTempConfigFile("override.toml", tomlContent);
    Config config = LoadIsolated(configPath);

    EXPECT_EQ(config.databasePath, "/custom/path/db.sqlite");
    EXPECT_EQ(config.logLevel, "debug");
    EXPECT_EQ(config.flowIdleTimeout, Seconds(10));
    EXPECT_EQ(config.flowTcpIdleHardTimeout, Seconds(300));
    EXPECT_EQ(config.persistenceBatchSize, 500);
    EXPECT_EQ(config.retentionHours, 24);
}

// 3. Test Malformed File Graceful Fallback
TEST_F(ConfigLoaderTest, Load_MalformedFile_GracefulFallback)
{
    std::string tomlContent = R"(
[general]
database_path = "/custom/path/db.sqlite"
broken_key = [ [ [ not valid toml
    )";

    std::string configPath = CreateTempConfigFile("malformed.toml", tomlContent);
    
    // Should not throw, should just log error and return what it managed to parse (or defaults if it failed early)
    EXPECT_NO_THROW({
        Config config = LoadIsolated(configPath);
        Config defaults;
        // Since it's malformed, it might fail to parse entirely and just return defaults.
        EXPECT_EQ(config.flowIdleTimeout, defaults.flowIdleTimeout);
    });
}

// 4. Test Partial File Applies Only Present Values
TEST_F(ConfigLoaderTest, Load_PartialFile_AppliesOnlyPresentValues)
{
    std::string tomlContent = R"(
[lifecycle]
interval_secs = 42
    )";

    std::string configPath = CreateTempConfigFile("partial.toml", tomlContent);
    Config config = LoadIsolated(configPath);
    Config defaults;

    // The provided value should be updated
    EXPECT_EQ(config.lifecycleInterval, Seconds(42));
    
    // Other values should remain default
    EXPECT_EQ(config.databasePath, defaults.databasePath);
    EXPECT_EQ(config.flowIdleTimeout, defaults.flowIdleTimeout);
}

// 5. Test Ignored Processes Parsing
TEST_F(ConfigLoaderTest, Load_IgnoredProcesses_ParsedCorrectly)
{
    std::string tomlContent = R"(
[process]
ignored_processes = ["curl", "wget", "systemd-resolved"]
    )";

    std::string configPath = CreateTempConfigFile("ignored.toml", tomlContent);
    Config config = LoadIsolated(configPath);

    EXPECT_EQ(config.ignoredProcesses.size(), 3);
    EXPECT_TRUE(config.ignoredProcesses.count("curl"));
    EXPECT_TRUE(config.ignoredProcesses.count("wget"));
    EXPECT_TRUE(config.ignoredProcesses.count("systemd-resolved"));
    EXPECT_FALSE(config.ignoredProcesses.count("chrome"));
}

// 6. Phase 2 Options & Missing Explicit Override Graceful Fallback
TEST_F(ConfigLoaderTest, ConfigLoaderPhase2OptionsAndMissingOverride)
{
    std::string tomlContent = R"(
[general]
hostname_bpf_object_path = "/usr/lib/netscope/hostname_capture.bpf.o"
raw_queue_capacity = 32768
shutdown_drain_timeout_ms = 2500

[persistence]
queue_capacity = 50000
degraded_timeout_secs = 120

[retention]
check_interval_secs = 1800
    )";

    std::string configPath = CreateTempConfigFile("phase2_options.toml", tomlContent);
    Config config = LoadIsolated(configPath);

    EXPECT_EQ(config.hostnameBpfObjectPath, "/usr/lib/netscope/hostname_capture.bpf.o");
    EXPECT_EQ(config.rawQueueCapacity, 32768u);
    EXPECT_EQ(config.shutdownDrainTimeout, Milliseconds(2500));
    EXPECT_EQ(config.persistenceQueueCapacity, 50000u);
    EXPECT_EQ(config.persistenceDegradedTimeout, Seconds(120));
    EXPECT_EQ(config.retentionCheckInterval, Seconds(1800));

    // Missing explicit override file must warn without throwing and return defaults
    EXPECT_NO_THROW({
        Config missingCfg = LoadIsolated("/tmp/netscope_test_configs/nonexistent_override_phase2.toml");
        Config defaults;
        EXPECT_EQ(missingCfg.rawQueueCapacity, defaults.rawQueueCapacity);
        EXPECT_EQ(missingCfg.persistenceQueueCapacity, defaults.persistenceQueueCapacity);
        EXPECT_EQ(missingCfg.persistenceDegradedTimeout, defaults.persistenceDegradedTimeout);
        EXPECT_EQ(missingCfg.shutdownDrainTimeout, defaults.shutdownDrainTimeout);
        EXPECT_EQ(missingCfg.hostnameBpfObjectPath, defaults.hostnameBpfObjectPath);
        EXPECT_EQ(missingCfg.retentionCheckInterval, defaults.retentionCheckInterval);
    });
}

// 7. Log File Config & Rotating Multi-Sink File Writing
TEST_F(ConfigLoaderTest, Load_LoggingOptions_AndFileSink)
{
    Config defaults;
    EXPECT_EQ(defaults.logFilePath, "logs/netscope.log");
    EXPECT_EQ(defaults.logMaxSizeMb, 10u);
    EXPECT_EQ(defaults.logMaxFiles, 3u);

    const std::string logPath = (m_tempDir / "logs" / "test_netscope.log").string();
    std::error_code ec;
    fs::remove_all(m_tempDir / "logs", ec);

    std::string tomlContent = R"(
[general]
log_level = "debug"
log_file = ")" + logPath + R"("
log_max_size_mb = 5
log_max_files = 2
    )";

    std::string configPath = CreateTempConfigFile("logging_options.toml", tomlContent);
    Config config = LoadIsolated(configPath);

    EXPECT_EQ(config.logLevel, "debug");
    EXPECT_EQ(config.logFilePath, logPath);
    EXPECT_EQ(config.logMaxSizeMb, 5u);
    EXPECT_EQ(config.logMaxFiles, 2u);

    Logger::Configure(config.logFilePath, config.logMaxSizeMb, config.logMaxFiles, config.logLevel, /*quietConsole=*/true);
    LOG_DEBUG("file sink debug message");
    LOG_INFO("file sink info message");
    Logger::Shutdown();

    ASSERT_TRUE(fs::exists(logPath));
    std::ifstream ifs(logPath);
    std::string contents((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    EXPECT_NE(contents.find("file sink debug message"), std::string::npos);
    EXPECT_NE(contents.find("file sink info message"), std::string::npos);

    Logger::Initialize();
}

// 8. RuntimeInfo atomic write, large uint64 instance_id string, and fallback path
TEST_F(ConfigLoaderTest, RuntimeInfo_WritesAndFallsBackAtomically)
{
    RuntimeInfoData data{};
    data.daemonPid = 4242;
    data.instanceId = 13332973055911769412ULL; // > INT64_MAX
    data.socketPath = "/tmp/netscope.sock";
    data.databasePath = (m_tempDir / "netscope.db").string();
    data.configPath = (m_tempDir / "netscope-config.dev.toml").string();

    const std::string primary = (m_tempDir / "run" / "runtime.toml").string();
    const std::string fallback = (m_tempDir / "fallback_runtime.toml").string();

    // Pre-create stale fallback; successful primary write removes stale fallback.
    CreateTempConfigFile("fallback_runtime.toml", "socket_path = \"/stale.sock\"\n");
    ASSERT_TRUE(fs::exists(fallback));

    auto written = WriteRuntimeInfo(data, primary, { fallback });
    ASSERT_TRUE(written.has_value());
    EXPECT_EQ(*written, primary);
    EXPECT_TRUE(fs::exists(primary));
    EXPECT_FALSE(fs::exists(fallback));

    std::ifstream ifs(primary);
    std::string contents((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    EXPECT_NE(contents.find("13332973055911769412"), std::string::npos);
    EXPECT_NE(contents.find("/tmp/netscope.sock"), std::string::npos);

    // Uncreatable primary parent (file blocking directory creation) triggers fallback cleanly.
    CreateTempConfigFile("blocked", "not a dir");
    const std::string blockedPrimary = (m_tempDir / "blocked" / "runtime.toml").string();
    auto fallbackWritten = WriteRuntimeInfo(data, blockedPrimary, { fallback });
    ASSERT_TRUE(fallbackWritten.has_value());
    EXPECT_EQ(*fallbackWritten, fallback);
    EXPECT_TRUE(fs::exists(fallback));

    // Default user fallbacks must never live in /tmp.
    for (const auto& candidate : DefaultUserFallbackRuntimePaths())
    {
        EXPECT_EQ(candidate.rfind("/tmp/", 0), std::string::npos);
    }

    const std::string normalized = NormalizeAbsolutePath("a/b/../c.db");
    EXPECT_EQ(fs::path(normalized).is_absolute(), true);
    EXPECT_EQ(normalized.find(".."), std::string::npos);
}

// 9. Unreadable user config directory (e.g., systemd ProtectHome=yes) does not crash ConfigLoader::Load
TEST_F(ConfigLoaderTest, Load_SkipsUnreadableUserConfigWithoutThrowing)
{
    if (::geteuid() == 0)
    {
        GTEST_SKIP() << "chmod 0000 is bypassed when running as root";
    }

    const fs::path blockedHome = m_tempDir / "protected_home";
    fs::create_directories(blockedHome / "netscope");
    std::error_code ec;
    fs::permissions(blockedHome, fs::perms::none, fs::perm_options::replace, ec);
    ASSERT_FALSE(ec);

    struct EnvGuard
    {
        std::string key;
        std::optional<std::string> prev;
        fs::path restoreDir;

        ~EnvGuard()
        {
            std::error_code cleanupEc;
            fs::permissions(restoreDir, fs::perms::owner_all, fs::perm_options::replace, cleanupEc);
            if (prev.has_value())
            {
                ::setenv(key.c_str(), prev->c_str(), 1);
            }
            else
            {
                ::unsetenv(key.c_str());
            }
        }
    };

    const char* existing = std::getenv("XDG_CONFIG_HOME");
    EnvGuard guard{
        "XDG_CONFIG_HOME",
        existing ? std::optional<std::string>(existing) : std::nullopt,
        blockedHome
    };
    ::setenv("XDG_CONFIG_HOME", blockedHome.c_str(), 1);

    const std::string overridePath = CreateTempConfigFile("override_after_blocked_home.toml", R"(
[general]
log_level = "warn"
)");

    Config config;
    EXPECT_NO_THROW({
        config = ConfigLoader::Load(
            overridePath,
            (m_tempDir / "missing_system_config.toml").string());
    });
    EXPECT_EQ(config.logLevel, "warn");
    EXPECT_EQ(config.loadedConfigPath, fs::absolute(overridePath).lexically_normal().string());
}

// 10. Strict config loader fails fast on missing, directory, malformed, or invalid explicit --config
TEST_F(ConfigLoaderTest, LoadStrict_FailsFastOnMissingMalformedOrInvalidOverride)
{
    const std::string missingSys = (m_tempDir / "missing_sys.toml").string();

    // Missing explicit override -> error
    auto missingRes = ConfigLoader::LoadStrict(
        (m_tempDir / "does_not_exist.toml").string(),
        missingSys,
        std::string{});
    EXPECT_FALSE(missingRes.HasValue());

    // Directory path as explicit override -> error
    auto dirRes = ConfigLoader::LoadStrict(
        m_tempDir.string(),
        missingSys,
        std::string{});
    EXPECT_FALSE(dirRes.HasValue());

    // Malformed TOML -> error
    const std::string malformed = CreateTempConfigFile("strict_bad.toml", "[general]\nbroken = [ [ [\n");
    auto malformedRes = ConfigLoader::LoadStrict(malformed, missingSys, std::string{});
    EXPECT_FALSE(malformedRes.HasValue());

    // Out-of-range integer -> error
    const std::string negativeCap = CreateTempConfigFile("strict_negative.toml", "[persistence]\nbatch_size = 0\n");
    auto negRes = ConfigLoader::LoadStrict(negativeCap, missingSys, std::string{});
    EXPECT_FALSE(negRes.HasValue());

    // Wrong field type -> error
    const std::string wrongType = CreateTempConfigFile("strict_wrong_type.toml", "[ipc]\nqueue_capacity = \"big\"\n");
    auto typeRes = ConfigLoader::LoadStrict(wrongType, missingSys, std::string{});
    EXPECT_FALSE(typeRes.HasValue());

    // No explicit override and missing system/user files -> defaults succeed
    auto defaultRes = ConfigLoader::LoadStrict(std::nullopt, missingSys, std::string{});
    ASSERT_TRUE(defaultRes.HasValue());
    EXPECT_EQ(defaultRes.Value().persistenceBatchSize, 1000u);

    // Valid explicit override -> succeeds
    const std::string valid = CreateTempConfigFile("strict_ok.toml", "[general]\nlog_level = \"debug\"\n[ipc]\nqueue_capacity = 4096\n");
    auto validRes = ConfigLoader::LoadStrict(valid, missingSys, std::string{});
    ASSERT_TRUE(validRes.HasValue());
    EXPECT_EQ(validRes.Value().logLevel, "debug");
    EXPECT_EQ(validRes.Value().ipcQueueCapacity, 4096u);
}

// 11. Daemon CLI parser validates --help, --version, --config, and invalid args
TEST_F(ConfigLoaderTest, ParseDaemonCliArgs_HandlesFlagsAndRejectsBadInput)
{
    {
        const char* argv[] = { "netscoped", "--help" };
        auto res = ParseDaemonCliArgs(2, argv);
        ASSERT_TRUE(res.HasValue());
        EXPECT_TRUE(res.Value().showHelp);
        EXPECT_FALSE(res.Value().showVersion);
    }
    {
        const char* argv[] = { "netscoped", "-v" };
        auto res = ParseDaemonCliArgs(2, argv);
        ASSERT_TRUE(res.HasValue());
        EXPECT_TRUE(res.Value().showVersion);
    }
    {
        const char* argv[] = { "netscoped", "--config", "/etc/netscope/netscope-config.toml" };
        auto res = ParseDaemonCliArgs(3, argv);
        ASSERT_TRUE(res.HasValue());
        ASSERT_TRUE(res.Value().configPath.has_value());
        EXPECT_EQ(*res.Value().configPath, "/etc/netscope/netscope-config.toml");
    }
    {
        const char* argv[] = { "netscoped", "--config=/tmp/custom.toml" };
        auto res = ParseDaemonCliArgs(2, argv);
        ASSERT_TRUE(res.HasValue());
        ASSERT_TRUE(res.Value().configPath.has_value());
        EXPECT_EQ(*res.Value().configPath, "/tmp/custom.toml");
    }
    {
        const char* argv[] = { "netscoped", "--config" };
        EXPECT_FALSE(ParseDaemonCliArgs(2, argv).HasValue());
    }
    {
        const char* argv[] = { "netscoped", "--config=" };
        EXPECT_FALSE(ParseDaemonCliArgs(2, argv).HasValue());
    }
    {
        const char* argv[] = { "netscoped", "--unknown-flag" };
        EXPECT_FALSE(ParseDaemonCliArgs(2, argv).HasValue());
    }
    {
        const char* argv[] = { "netscoped", "positional" };
        EXPECT_FALSE(ParseDaemonCliArgs(2, argv).HasValue());
    }
    {
        const char* argv[] = { "netscoped", "--config", "a.toml", "--config=b.toml" };
        EXPECT_FALSE(ParseDaemonCliArgs(4, argv).HasValue());
    }
}

// 12. Strict loader parses general.health_log_interval_secs and rejects negative values
TEST_F(ConfigLoaderTest, LoadStrict_ValidatesHealthLogIntervalSecs)
{
    const std::string missingSys = (m_tempDir / "missing_system.toml").string();

    {
        const std::string path = CreateTempConfigFile("health_periodic.toml", R"(
[general]
health_log_interval_secs = 15
)");
        auto res = ConfigLoader::LoadStrict(path, missingSys, std::string{});
        ASSERT_TRUE(res.HasValue()) << res.Error();
        EXPECT_EQ(res.Value().healthLogInterval, Seconds(15));
    }
    {
        const std::string path = CreateTempConfigFile("health_disabled.toml", R"(
[general]
health_log_interval_secs = 0
)");
        auto res = ConfigLoader::LoadStrict(path, missingSys, std::string{});
        ASSERT_TRUE(res.HasValue()) << res.Error();
        EXPECT_EQ(res.Value().healthLogInterval, Seconds(0));
    }
    {
        const std::string path = CreateTempConfigFile("health_negative.toml", R"(
[general]
health_log_interval_secs = -1
)");
        auto res = ConfigLoader::LoadStrict(path, missingSys, std::string{});
        EXPECT_FALSE(res.HasValue());
    }
}

// 13. Logger writes structured [%Y-%m-%d %H:%M:%S][level][module] lines and propagates SetLevel
TEST_F(ConfigLoaderTest, Logger_FormatsTimestampLevelAndModule)
{
    const std::string logPath = (m_tempDir / "logs" / "structured_format.log").string();
    std::error_code ec;
    fs::remove_all(m_tempDir / "logs", ec);

    Logger::Configure(logPath, 5, 2, "info", /*quietConsole=*/true);
    LOG_INFO("[netscope] Netscope v0.1.0 starting. db='netscope.db'");
    LOG_INFO("[core] Loaded core module");
    LOG_WARN("[ipc] Client disconnected fd=7");

    Logger::SetLevel("warn");
    LOG_INFO("[storage] Suppressed storage info");
    LOG_WARN("[storage] Allowed storage warning");
    Logger::Shutdown();

    ASSERT_TRUE(fs::exists(logPath));
    std::ifstream ifs(logPath);
    std::vector<std::string> lines;
    std::string line;
    while (std::getline(ifs, line))
    {
        lines.push_back(line);
    }

    ASSERT_EQ(lines.size(), 4u);
    EXPECT_TRUE(std::regex_match(lines[0], std::regex(R"(^\[\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\]\[info\]\[netscope\] Netscope v0\.1\.0 starting\. db='netscope\.db'$)")));
    EXPECT_TRUE(std::regex_match(lines[1], std::regex(R"(^\[\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\]\[info\]\[core\] Loaded core module$)")));
    EXPECT_TRUE(std::regex_match(lines[2], std::regex(R"(^\[\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\]\[warning\]\[ipc\] Client disconnected fd=7$)")));
    EXPECT_TRUE(std::regex_match(lines[3], std::regex(R"(^\[\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\]\[warning\]\[storage\] Allowed storage warning$)")));

    Logger::Initialize();
}
