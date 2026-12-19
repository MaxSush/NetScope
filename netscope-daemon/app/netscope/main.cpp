#include <time/Timer.h>
#include <logger/Logger.h>
#include <NetscopeApplication.h>
#include <config/CliOptions.h>
#include <config/ConfigLoader.h>
#include <config/RuntimeInfo.h>

#include <csignal>
#include <cstring>
#include <iostream>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <unistd.h>

#ifndef NETSCOPE_VERSION
#define NETSCOPE_VERSION "0.1.0"
#endif

using namespace netscope;

int main(int argc, char* argv[])
{
	const char* progName = (argc > 0 && argv[0]) ? argv[0] : "netscoped";
	auto cliRes = ParseDaemonCliArgs(argc, argv);
	if (!cliRes)
	{
		std::cerr << "Error: " << cliRes.Error() << "\n\n"
			<< FormatDaemonUsage(progName);
		return 1;
	}

	const DaemonCliOptions& cli = cliRes.Value();
	if (cli.showHelp)
	{
		std::cout << FormatDaemonUsage(progName);
		return 0;
	}
	if (cli.showVersion)
	{
		std::cout << "netscoped " << NETSCOPE_VERSION << '\n';
		return 0;
	}

	Logger::Initialize();

	auto configRes = ConfigLoader::LoadStrict(cli.configPath);
	if (!configRes)
	{
		LOG_ERROR("[netscope] Failed to load configuration error='{}'", configRes.Error());
		Logger::Shutdown();
		return 1;
	}

	Config loadedConfig = std::move(configRes.Value());
	loadedConfig.databasePath = NormalizeAbsolutePath(loadedConfig.databasePath);
	loadedConfig.socketPath = NormalizeAbsolutePath(loadedConfig.socketPath);
	loadedConfig.logFilePath = NormalizeAbsolutePath(loadedConfig.logFilePath);
	Config::Initialize(std::move(loadedConfig));
	const auto& config = Config::Get();

	Logger::Configure(
		config.logFilePath,
		config.logMaxSizeMb,
		config.logMaxFiles,
		config.logLevel);

	LOG_INFO("[netscope] Netscope v{} starting. db='{}' bpf='{}' hostname_bpf='{}' log='{}' log_level={}",
		NETSCOPE_VERSION,
		config.databasePath,
		config.bpfObjectPath,
		config.hostnameBpfObjectPath,
		config.logFilePath.empty() ? "(stderr only)" : config.logFilePath,
		config.logLevel);

	std::signal(SIGPIPE, SIG_IGN);

	// Block SIGINT/SIGTERM before spawning any threads so workers inherit the mask
	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGINT);
	sigaddset(&mask, SIGTERM);
	const int sigErr = pthread_sigmask(SIG_BLOCK, &mask, nullptr);
	if (sigErr != 0)
	{
		LOG_ERROR("[netscope] Failed to block signals via pthread_sigmask error='{}'", std::strerror(sigErr));
		Logger::Shutdown();
		return 1;
	}

	int sfd = signalfd(-1, &mask, SFD_CLOEXEC);
	int unhealthyFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (sfd < 0 || unhealthyFd < 0)
	{
		LOG_ERROR("[netscope] Failed to create signal/unhealthy fds error='{}'", std::strerror(errno));
		if (sfd >= 0) close(sfd);
		if (unhealthyFd >= 0) close(unhealthyFd);
		Logger::Shutdown();
		return 1;
	}

	// Non-blocking notification callback safe to invoke even under coordinator mutex
	auto notifyUnhealthy = [unhealthyFd]()
		{
			uint64_t one = 1;
			ssize_t r = write(unhealthyFd, &one, sizeof(one));
			(void)r;
		};

	NetscopeApplication app(notifyUnhealthy);
	if (!app.Start())
	{
		LOG_ERROR("[netscope] Daemon startup failed; shutting down");
		app.Stop();
		close(sfd);
		close(unhealthyFd);
		Logger::Shutdown();
		return 1;
	}

	struct pollfd fds[2]{};
	fds[0].fd = sfd;
	fds[0].events = POLLIN;
	fds[1].fd = unhealthyFd;
	fds[1].events = POLLIN;

	int exitCode = 0;
	while (true)
	{
		int rc = poll(fds, 2, -1);
		if (rc < 0)
		{
			if (errno == EINTR) continue;
			LOG_ERROR("[netscope] Signal event loop poll failed error='{}'", std::strerror(errno));
			exitCode = 1;
			break;
		}

		if (fds[1].revents & POLLIN)
		{
			uint64_t val = 0;
			ssize_t r = read(unhealthyFd, &val, sizeof(val));
			(void)r;
			LOG_CRITICAL("[netscope] Unhealthy daemon shutdown requested; stopping NetScope");
			exitCode = 1;
			break;
		}

		if (fds[0].revents & POLLIN)
		{
			struct signalfd_siginfo fdsi {};
			ssize_t n = read(sfd, &fdsi, sizeof(fdsi));
			if (n == sizeof(fdsi))
			{
				LOG_INFO("[netscope] Received signal; stopping NetScope signal={}", fdsi.ssi_signo);
				break;
			}
		}
	}

	app.Stop();
	close(sfd);
	close(unhealthyFd);
	LOG_INFO("[netscope] Netscope stopped exit_code={}", exitCode);
	Logger::Shutdown();
	return exitCode;
}
