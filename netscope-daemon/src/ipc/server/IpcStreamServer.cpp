#include "IpcStreamServer.h"

#include <config/Config.h>
#include <hash/HashUtils.h>
#include <logger/Logger.h>
#include <protocol/WireProtocol.h>

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <grp.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

namespace netscope::ipc
{
	namespace
	{
		constexpr size_t kMaxTrackedProcesses = 65536;
		constexpr size_t kMaxClosedFlowsRetained = 16384;

		std::optional<uint64_t> TryExtractRequestId(const uint8_t* payload, size_t len)
		{
			ByteReader r(payload, len);
			return r.ReadU64();
		}

		uint8_t MapQueryErrorCode(query::TelemetryQueryErrorCode code)
		{
			switch (code)
			{
			case query::TelemetryQueryErrorCode::UNAVAILABLE:
				return RpcErrorCode::UNAVAILABLE;
			case query::TelemetryQueryErrorCode::INVALID_REQUEST:
				return RpcErrorCode::INVALID_REQUEST;
			case query::TelemetryQueryErrorCode::QUERY_FAILED:
			default:
				return RpcErrorCode::QUERY_FAILED;
			}
		}
	}

	size_t IpcStreamServer::ProcessIdKeyHash::operator()(const ProcessIdKey& k) const
	{
		size_t seed = 0;
		netscope::HashCombine(seed, k.pid);
		netscope::HashCombine(seed, k.startTime);
		return seed;
	}

	IpcStreamServer::IpcStreamServer(
		const hostname::DnsCache& dnsCache,
		std::string socketPath,
		uint64_t instanceId,
		uint32_t daemonPid,
		size_t queueCapacity,
		query::ITelemetryQueryProvider* queryProvider,
		LiveFlowsSnapshotFn liveFlowsFn,
		PeerCredResolverFn peerCredFn)
		: m_socketPath(std::move(socketPath)),
		  m_instanceId(instanceId),
		  m_daemonPid(daemonPid),
		  m_startTimeMs(NowMs()),
		  m_eventQueue(queueCapacity),
		  m_mapper(dnsCache),
		  m_queryProvider(queryProvider),
		  m_liveFlowsFn(std::move(liveFlowsFn)),
		  m_peerCredFn(std::move(peerCredFn))
	{
		if (!m_peerCredFn)
		{
			m_peerCredFn = &IpcStreamServer::ResolveSocketPeerCredentials;
		}
	}

	IpcStreamServer::~IpcStreamServer()
	{
		StopRpcWorker();
		CleanUp();
	}

	void IpcStreamServer::SeedProcessIdentities(const std::vector<process::ProcessInfo>& processes)
	{
		for (const auto& proc : processes)
		{
			RecordProcessIdentity(proc);
		}
	}

	void IpcStreamServer::OnOrderedEvent(const processing::SequencedEvent& event)
	{
		m_currentSeq.store(event.seq, std::memory_order_release);

		auto pushRes = m_eventQueue.TryPush(event);
		if (pushRes == QueuePushResult::SHUTDOWN)
		{
			return;
		}

		m_currentSeq.store(event.seq, std::memory_order_release);

		if (pushRes == QueuePushResult::FULL)
		{
			if (!m_overflowFlag.exchange(true, std::memory_order_acq_rel))
			{
				m_queueOverflows.fetch_add(1, std::memory_order_relaxed);
				LOG_WARN("[ipc] Event queue overflow started seq={} capacity={}", event.seq, m_eventQueue.Capacity());
			}
		}

		WakeEpollLoop();
	}

	void IpcStreamServer::Run()
	{
		if (!SetupListenSocket())
		{
			LOG_ERROR("[ipc] Failed to setup listen socket socket_path='{}'", m_socketPath);
			return;
		}

		StartRpcWorker();
		LOG_INFO("[ipc] IPC server listening socket_path='{}'", m_socketPath);

		constexpr int MAX_EVENTS = 64;
		struct epoll_event events[MAX_EVENTS];
		m_lastHeartbeatMs = NowMs();

		while (!m_shutdown.load(std::memory_order_acquire))
		{
			ProcessQueuedEvents();
			ProcessCompletedRpcs();

			int nfds = epoll_wait(m_epollFd, events, MAX_EVENTS, 100);
			if (nfds < 0)
			{
				if (errno == EINTR) continue;
				LOG_ERROR("[ipc] epoll_wait failed error='{}'", std::strerror(errno));
				break;
			}

			for (int i = 0; i < nfds; ++i)
			{
				int fd = events[i].data.fd;

				if (fd == m_shutdownPipe[0])	// Shutdown signal
				{
					char buf[64];
					while (read(m_shutdownPipe[0], buf, sizeof(buf)) > 0)
					{
					}
					continue;
				}

				if (fd == m_wakeupFd)
				{
					uint64_t val = 0;
					while (read(m_wakeupFd, &val, sizeof(val)) > 0) {}
					ProcessQueuedEvents();
					ProcessCompletedRpcs();
					continue;
				}

				if (fd == m_listenFd)		// New connection
				{
					AcceptNewClient();
					continue;
				}

				if (events[i].events & EPOLLERR)		// Socket error on client
				{
					DisconnectClient(fd, "epoll error");
					continue;
				}

				if (events[i].events & EPOLLOUT)		// Client writable (flush pending)
				{
					HandleClientWrite(fd);
				}

				if (events[i].events & EPOLLIN)		// Client readable
				{
					HandleClientRead(fd);
				}

				if ((events[i].events & EPOLLHUP) && m_clients.find(fd) != m_clients.end())
				{
					DisconnectClient(fd, "epoll hangup");
				}
			}
			SendHeartbeats();
		}

		ProcessQueuedEvents();
		StopRpcWorker();
		ProcessCompletedRpcs();

		auto shutdownFrame = IpcMapper::BuildShutdown(ShutdownReason::NORMAL);

		std::vector<int> fds;
		fds.reserve(m_clients.size());
		for (auto& [fd, client] : m_clients)
		{
			fds.push_back(fd);
		}

		for (int fd : fds)
		{
			WriteToClient(fd, shutdownFrame);
		}

		CleanUp();
		LOG_INFO("[ipc] IPC server stopped processed_seq={} total_events={}",
			m_processedSeq, m_totalEventsProcessed.load(std::memory_order_relaxed));
	}

	void IpcStreamServer::Stop()
	{
		m_shutdown.store(true, std::memory_order_release);

		m_eventQueue.ShutDown();

		// Wake epoll via self-pipe
		if (m_shutdownPipe[1] != -1)
		{
			char c = 1;
			ssize_t r;
			do {
				r = write(m_shutdownPipe[1], &c, 1);
			} while (r == -1 && errno == EINTR);
		}
	}

	uint64_t IpcStreamServer::CurrentSeq() const
	{
		return m_currentSeq.load(std::memory_order_acquire);
	}

	void IpcStreamServer::SetActiveFlowCount(uint32_t count)
	{
		m_activeFlowCount.store(count, std::memory_order_release);
	}

	uint32_t IpcStreamServer::GetClientCount() const
	{
		return m_clientCount.load(std::memory_order_acquire);
	}

	IpcServerMetrics IpcStreamServer::GetMetrics() const
	{
		return IpcServerMetrics{
			m_eventQueue.GetMetrics(),
			GetClientCount(),
			m_totalEventsProcessed.load(std::memory_order_relaxed),
			m_queueOverflows.load(std::memory_order_relaxed),
			m_slowClientDisconnects.load(std::memory_order_relaxed)
		};
	}

	bool IpcStreamServer::SetupListenSocket()
	{
		if (m_socketPath.empty() || m_socketPath.size() >= sizeof(sockaddr_un::sun_path))
		{
			LOG_ERROR("[ipc] Invalid socket path length socket_path='{}' length={}", m_socketPath, m_socketPath.size());
			return false;
		}

		std::error_code ec;
		auto parentDir = std::filesystem::path(m_socketPath).parent_path();
		if (!parentDir.empty() && !std::filesystem::exists(parentDir, ec))
		{
			if (!std::filesystem::create_directories(parentDir, ec))
			{
				LOG_ERROR("[ipc] Failed to create socket directory path='{}' error='{}'", parentDir.string(), ec.message());
				return false;
			}
			::chmod(parentDir.c_str(), 0755);
		}

		if (pipe(m_shutdownPipe) == -1)			// Create self-pipe for shutdown signaling
		{
			LOG_ERROR("[ipc] Failed to create shutdown pipe error='{}'", std::strerror(errno));
			return false;
		}
		fcntl(m_shutdownPipe[0], F_SETFL, O_NONBLOCK);
		fcntl(m_shutdownPipe[1], F_SETFL, O_NONBLOCK);

		// Create Unix domain socket
		m_listenFd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
		if (m_listenFd == -1)
		{
			LOG_ERROR("[ipc] Failed to create listening socket error='{}'", std::strerror(errno));
			CleanUp();
			return false;
		}

		// Remove stale socket file
		unlink(m_socketPath.c_str());

		struct sockaddr_un addr {};
		addr.sun_family = AF_UNIX;
		std::strncpy(addr.sun_path, m_socketPath.c_str(), sizeof(addr.sun_path) - 1);
		if (bind(m_listenFd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == -1)
		{
			LOG_ERROR("[ipc] Failed to bind socket socket_path='{}' error='{}'", m_socketPath, std::strerror(errno));
			CleanUp();
			return false;
		}
		// Allow any local user to connect; SO_PEERCRED enforces UID scoping.
		::chmod(m_socketPath.c_str(), 0666);

		if (geteuid() == 0)
		{
			struct group grp {};
			struct group* result = nullptr;
			std::vector<char> buf(4096);
			if (getgrnam_r("netscope", &grp, buf.data(), buf.size(), &result) == 0 && result != nullptr)
			{
				if (::chown(m_socketPath.c_str(), -1, result->gr_gid) == -1)
				{
					LOG_WARN("[ipc] Failed to chown socket to group netscope socket_path='{}' error='{}'",
						m_socketPath, std::strerror(errno));
				}
			}
#ifndef NDEBUG
			else if (const char* sudoGidEnv = std::getenv("SUDO_GID"))
			{
				errno = 0;
				char* end = nullptr;
				unsigned long gidVal = std::strtoul(sudoGidEnv, &end, 10);
				if (errno == 0 && end != sudoGidEnv && *end == '\0')
				{
					if (::chown(m_socketPath.c_str(), -1, static_cast<gid_t>(gidVal)) == -1)
					{
						LOG_WARN("[ipc] Failed to chown socket to SUDO_GID socket_path='{}' gid={} error='{}'",
							m_socketPath, gidVal, std::strerror(errno));
					}
				}
			}
#endif // NDEBUG
		}

		if (listen(m_listenFd, 16) == -1)
		{
			LOG_ERROR("[ipc] Failed to listen on socket socket_path='{}' error='{}'", m_socketPath, std::strerror(errno));
			CleanUp();
			return false;
		}

		// Create epoll instance
		m_epollFd = epoll_create1(EPOLL_CLOEXEC);
		if (m_epollFd == -1)
		{
			LOG_ERROR("[ipc] Failed to create epoll instance error='{}'", std::strerror(errno));
			CleanUp();
			return false;
		}

		// Register listen socket
		struct epoll_event ev {};
		ev.events = EPOLLIN;
		ev.data.fd = m_listenFd;
		if (epoll_ctl(m_epollFd, EPOLL_CTL_ADD, m_listenFd, &ev) == -1)
		{
			LOG_ERROR("[ipc] Failed to add listen fd to epoll fd={} error='{}'", m_listenFd, std::strerror(errno));
			CleanUp();
			return false;
		}

		// Register shutdown pipe read end
		ev.events = EPOLLIN;
		ev.data.fd = m_shutdownPipe[0];
		if (epoll_ctl(m_epollFd, EPOLL_CTL_ADD, m_shutdownPipe[0], &ev) == -1)
		{
			LOG_ERROR("[ipc] Failed to add shutdown pipe to epoll fd={} error='{}'", m_shutdownPipe[0], std::strerror(errno));
			CleanUp();
			return false;
		}

		m_wakeupFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
		if (m_wakeupFd == -1)
		{
			LOG_ERROR("[ipc] Failed to create wakeup eventfd error='{}'", std::strerror(errno));
			CleanUp();
			return false;
		}

		ev.events = EPOLLIN;
		ev.data.fd = m_wakeupFd;
		if (epoll_ctl(m_epollFd, EPOLL_CTL_ADD, m_wakeupFd, &ev) == -1)
		{
			LOG_ERROR("[ipc] Failed to add wakeup fd to epoll fd={} error='{}'", m_wakeupFd, std::strerror(errno));
			CleanUp();
			return false;
		}

		return true;
	}

	void IpcStreamServer::CleanUp()
	{
		for (auto& [fd, client] : m_clients)
		{
			close(fd);
		}
		m_clients.clear();
		m_clientCount.store(0, std::memory_order_release);

		if (m_epollFd != -1)
		{
			close(m_epollFd);
			m_epollFd = -1;
		}

		if (m_wakeupFd != -1)
		{
			::close(m_wakeupFd);
			m_wakeupFd = -1;
		}

		if (m_listenFd != -1)
		{
			close(m_listenFd);
			m_listenFd = -1;
		}

		if (m_shutdownPipe[0] != -1)
		{
			close(m_shutdownPipe[0]);
			m_shutdownPipe[0] = -1;
		}
		if (m_shutdownPipe[1] != -1)
		{
			close(m_shutdownPipe[1]);
			m_shutdownPipe[1] = -1;
		}

		if (!m_socketPath.empty())
		{
			unlink(m_socketPath.c_str());
		}
	}

	std::optional<PeerCredentials> IpcStreamServer::ResolveSocketPeerCredentials(int clientFd)
	{
		struct ucred cred {};
		socklen_t len = sizeof(cred);
		if (::getsockopt(clientFd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0 || len != sizeof(cred))
		{
			return std::nullopt;
		}
		return PeerCredentials{
			static_cast<uint32_t>(cred.uid),
			static_cast<uint32_t>(cred.pid),
			cred.uid == 0
		};
	}

	void IpcStreamServer::AcceptNewClient()
	{
		while (true)
		{
			int clientFd = accept4(m_listenFd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
			if (clientFd == -1)
			{
				if (errno == EAGAIN || errno == EWOULDBLOCK)
					break;  // No more pending connections
				LOG_WARN("[ipc] accept4 failed error='{}'", std::strerror(errno));
				break;
			}

			if (m_clients.size() >= MAX_CLIENTS)
			{
				LOG_WARN("[ipc] Rejecting client connection; max clients reached fd={} max_clients={}", clientFd, MAX_CLIENTS);
				close(clientFd);
				continue;
			}

			auto peer = m_peerCredFn(clientFd);
			if (!peer.has_value())
			{
				LOG_WARN("[ipc] Rejecting client connection; SO_PEERCRED failed fd={} error='{}'", clientFd, std::strerror(errno));
				close(clientFd);
				continue;
			}

			if (!peer->isAdmin)
			{
				size_t uidConnections = 0;
				for (const auto& [existingFd, existingClient] : m_clients)
				{
					(void)existingFd;
					if (!existingClient.isAdmin && existingClient.uid == peer->uid)
					{
						++uidConnections;
					}
				}
				if (uidConnections >= MAX_CLIENTS_PER_UID)
				{
					LOG_WARN("[ipc] Rejecting client connection; per-UID cap reached fd={} uid={} max_per_uid={}",
						clientFd, peer->uid, MAX_CLIENTS_PER_UID);
					close(clientFd);
					continue;
				}
			}

			// Register with epoll (read-only initially)
			struct epoll_event ev {};
			ev.events = EPOLLIN;
			ev.data.fd = clientFd;
			if (epoll_ctl(m_epollFd, EPOLL_CTL_ADD, clientFd, &ev) == -1)
			{
				LOG_WARN("[ipc] Failed to add client fd to epoll fd={} error='{}'", clientFd, std::strerror(errno));
				close(clientFd);
				continue;
			}

			ClientConnection client;
			client.fd = clientFd;
			client.connectionId = ++m_nextConnectionId;
			client.uid = peer->uid;
			client.isAdmin = peer->isAdmin;
			client.state = ClientConnection::State::AWAITING_HELLO;
			const uint64_t connId = client.connectionId;
			m_clients.emplace(clientFd, std::move(client));
			m_clientCount.store(static_cast<uint32_t>(m_clients.size()), std::memory_order_release);

			LOG_INFO("[ipc] Client connected fd={} conn_id={} peer_pid={} uid={} admin={}",
				clientFd, connId, peer->pid, peer->uid, peer->isAdmin);

			const uint32_t activeFlows = peer->isAdmin
				? m_activeFlowCount.load(std::memory_order_acquire)
				: GetActiveFlowCountForUid(peer->uid);

			const uint64_t uptimeMs = static_cast<uint64_t>(NowMs() - m_startTimeMs);
			auto hello = IpcMapper::BuildDaemonHello(
				m_instanceId,
				PROTOCOL_VERSION,
				IPC_SCHEMA_VERSION,
				m_daemonPid,
				uptimeMs,
				CurrentSeq(),
				activeFlows,
				peer->isAdmin,
				peer->uid);

			WriteToClient(clientFd, hello);
		}
	}

	void IpcStreamServer::DisconnectClient(int fd, const char* reason, bool countSlowDisconnect)
	{
		auto it = m_clients.find(fd);
		if (it == m_clients.end())
		{
			return;
		}
		if (countSlowDisconnect)
		{
			m_slowClientDisconnects.fetch_add(1, std::memory_order_relaxed);
			LOG_WARN("[ipc] Disconnecting slow client fd={} conn_id={} uid={} reason='{}'",
				fd, it->second.connectionId, it->second.uid, reason);
		}
		else
		{
			LOG_INFO("[ipc] Client disconnected fd={} conn_id={} uid={} reason='{}'",
				fd, it->second.connectionId, it->second.uid, reason);
		}

		epoll_ctl(m_epollFd, EPOLL_CTL_DEL, fd, nullptr);
		close(fd);
		m_clients.erase(it);
		m_clientCount.store(static_cast<uint32_t>(m_clients.size()), std::memory_order_release);
	}

	void IpcStreamServer::DisconnectAllClients(uint8_t resyncReason)
	{
		auto resyncFrame = IpcMapper::BuildResyncRequired(resyncReason);

		std::vector<int> fds;
		fds.reserve(m_clients.size());
		for (auto& [fd, client] : m_clients)
		{
			fds.push_back(fd);
		}

		for (int fd : fds)
		{
			WriteToClient(fd, resyncFrame);
			DisconnectClient(fd, "resync required");
		}
	}

	void IpcStreamServer::HandleClientRead(int fd)
	{
		auto it = m_clients.find(fd);
		if (it == m_clients.end())
		{
			return;
		}

		char buf[4096];
		while (true)
		{
			ssize_t n = read(fd, buf, sizeof(buf));
			if (n > 0)
			{
				it->second.readBuffer.insert(it->second.readBuffer.end(), buf, buf + n);
				if (it->second.readBuffer.size() > MAX_PAYLOAD_SIZE * 4)
				{
					DisconnectClient(fd, "read buffer limit exceeded");
					return;
				}
			}
			else if (n == 0)
			{
				DisconnectClient(fd, "client closed connection");
				return;
			}
			else
			{
				if (errno == EINTR)
				{
					continue;
				}
				if (errno == EAGAIN || errno == EWOULDBLOCK)
				{
					break;
				}
				DisconnectClient(fd, "read error");
				return;
			}
		}

		while (true)
		{
			it = m_clients.find(fd);
			if (it == m_clients.end())
			{
				return;
			}
			auto& client = it->second;

			if (client.readBuffer.size() < FRAME_HEADER_SIZE)
			{
				break;
			}

			const uint8_t* hdr = client.readBuffer.data();
			uint32_t payloadLen = 0;
			for (int i = 0; i < 4; ++i)
			{
				payloadLen |= static_cast<uint32_t>(hdr[i]) << (i * 8);
			}

			if (payloadLen < 1 || payloadLen > MAX_PAYLOAD_SIZE)
			{
				DisconnectClient(fd, "invalid frame size");
				return;
			}

			const size_t totalFrameSize = 4 + payloadLen;
			if (client.readBuffer.size() < totalFrameSize)
			{
				break;
			}

			const uint8_t frameType = hdr[4];
			const size_t payloadBodyLen = payloadLen - 1;
			std::vector<uint8_t> bodyCopy(
				client.readBuffer.begin() + FRAME_HEADER_SIZE,
				client.readBuffer.begin() + totalFrameSize);

			// Consume BEFORE dispatching so handlers that mutate/disconnect m_clients stay safe.
			client.readBuffer.erase(client.readBuffer.begin(), client.readBuffer.begin() + totalFrameSize);

			if (client.state == ClientConnection::State::AWAITING_HELLO)
			{
				if (frameType == FrameType::CLIENT_HELLO)
				{
					HandleClientHello(fd, bodyCopy.data(), bodyCopy.size());
				}
				else if (frameType == FrameType::SNAPSHOT_REQ)
				{
					HandleSnapshotRequest(fd, bodyCopy.data(), bodyCopy.size());
				}
				else if (frameType == FrameType::HISTORY_REQ)
				{
					HandleHistoryRequest(fd, bodyCopy.data(), bodyCopy.size());
				}
				else
				{
					DisconnectClient(fd, "expected CLIENT_HELLO or RPC request");
					return;
				}
			}
			else if (client.state == ClientConnection::State::LIVE)
			{
				if (frameType == FrameType::HISTORY_REQ)
				{
					HandleHistoryRequest(fd, bodyCopy.data(), bodyCopy.size());
				}
				else if (frameType == FrameType::SNAPSHOT_REQ)
				{
					const uint64_t reqId = TryExtractRequestId(bodyCopy.data(), payloadBodyLen).value_or(0);
					LOG_WARN("[ipc] Rejected SNAPSHOT_REQ in LIVE state fd={} uid={} req_id={}", fd, client.uid, reqId);
					auto err = IpcMapper::BuildRpcError(
						reqId,
						RpcErrorCode::INVALID_STATE,
						"SNAPSHOT_REQ is only valid before CLIENT_HELLO; reconnect to resnapshot");
					WriteToClient(fd, err);
				}
				else
				{
					// Ignore unknown frames gracefully for forward compatibility.
					LOG_WARN("[ipc] Unexpected frame received in LIVE state fd={} frame_type=0x{:02x}", fd, frameType);
				}
			}
		}
	}

	void IpcStreamServer::HandleClientWrite(int fd)
	{
		FlushPendingWrites(fd);
		auto it = m_clients.find(fd);
		if (it != m_clients.end() && !it->second.HasPendingWrites() && !it->second.pendingRpcFrames.empty())
		{
			FlushRpcChunks(fd);
		}
	}

	void IpcStreamServer::HandleClientHello(int fd, const uint8_t* payload, size_t len)
	{
		auto it = m_clients.find(fd);
		if (it == m_clients.end())
		{
			return;
		}
		auto& client = it->second;

		if (client.snapshotRpcInFlight || !client.pendingRpcFrames.empty())
		{
			DisconnectClient(fd, "CLIENT_HELLO sent before SNAPSHOT_REQ completed");
			return;
		}

		auto hello = IpcMapper::ParseClientHello(payload, len);
		if (!hello.has_value())
		{
			DisconnectClient(fd, "malformed CLIENT_HELLO");
			return;
		}

		if (hello->protocolVersion != PROTOCOL_VERSION)
		{
			LOG_WARN("[ipc] Client protocol version mismatch fd={} uid={} client_proto={} server_proto={}",
				fd, client.uid, hello->protocolVersion, PROTOCOL_VERSION);
			auto errFrame = IpcMapper::BuildErrVersion(PROTOCOL_VERSION, IPC_SCHEMA_VERSION);
			WriteToClient(fd, errFrame);
			DisconnectClient(fd, "protocol version mismatch");
			return;
		}

		// Drain pending events into m_replayBuffer before validating sequence bounds
		ProcessQueuedEvents();
		it = m_clients.find(fd);
		if (it == m_clients.end())
		{
			return;
		}

		const uint64_t fromSeq = hello->fromSeq;
		uint64_t latestSeq = CurrentSeq();
		if (fromSeq > m_processedSeq && fromSeq <= latestSeq)
		{
			ProcessQueuedEvents();
			it = m_clients.find(fd);
			if (it == m_clients.end())
			{
				return;
			}
			latestSeq = CurrentSeq();
		}

		const uint64_t validationSeq = (fromSeq > latestSeq) ? latestSeq : m_processedSeq;
		LOG_INFO("[ipc] CLIENT_HELLO received fd={} uid={} from_seq={} processed_seq={} current_seq={}",
			fd, it->second.uid, fromSeq, m_processedSeq, latestSeq);

		auto result = m_replayBuffer.ValidateAndReplay(fromSeq, validationSeq);

		switch (result.status)
		{
		case ReplayStatus::OK:
			{
				const uint64_t replayEndSeq = result.frames.empty()
					? validationSeq
					: result.frames.back()->seq;

				std::vector<const SerializedFrame*> visibleFrames;
				visibleFrames.reserve(result.frames.size());
				for (const auto* frame : result.frames)
				{
					if (IsEventVisibleToClient(it->second, frame->uid))
					{
						visibleFrames.push_back(frame);
					}
				}

				const uint64_t replayStartSeq = visibleFrames.empty() ? 0 : visibleFrames.front()->seq;
				const uint32_t replayCount = static_cast<uint32_t>(visibleFrames.size());
				auto ack = IpcMapper::BuildAck(replayStartSeq, replayCount, replayEndSeq);
				if (!WriteToClient(fd, ack))
				{
					return;
				}

				for (const auto* frame : visibleFrames)
				{
					const auto& bytes = (!it->second.isAdmin && !frame->redactedData.empty())
						? frame->redactedData
						: frame->data;
					if (!WriteToClient(fd, bytes))
					{
						return;
					}
				}

				it = m_clients.find(fd);
				if (it == m_clients.end())
				{
					return;
				}
				it->second.lastSentSeq = replayEndSeq;
				it->second.replayEndSeq = replayEndSeq;
				it->second.state = ClientConnection::State::LIVE;
				LOG_INFO("[ipc] Client transitioned to LIVE fd={} uid={} replayed={} window={} replay_end_seq={}",
					fd, it->second.uid, replayCount, result.frames.size(), replayEndSeq);
				break;
			}
		case ReplayStatus::EMPTY:
			{
				auto ack = IpcMapper::BuildAck(0, 0, fromSeq);
				if (!WriteToClient(fd, ack))
				{
					return;
				}
				it = m_clients.find(fd);
				if (it == m_clients.end())
				{
					return;
				}
				it->second.lastSentSeq = fromSeq;
				it->second.replayEndSeq = fromSeq;
				it->second.state = ClientConnection::State::LIVE;
				LOG_INFO("[ipc] Client transitioned to LIVE fd={} uid={} replayed=0 from_seq={}",
					fd, it->second.uid, fromSeq);
				break;
			}
		case ReplayStatus::TOO_OLD:
			{
				LOG_WARN("[ipc] Client sequence too old for replay fd={} uid={} from_seq={} oldest_available_seq={}",
					fd, it->second.uid, fromSeq, result.oldestAvailableSeq);
				auto errFrame = IpcMapper::BuildErrSeqTooOld(result.oldestAvailableSeq);
				WriteToClient(fd, errFrame);
				DisconnectClient(fd, "sequence too old for replay");
				break;
			}
		case ReplayStatus::INVALID_SEQ:
			{
				LOG_WARN("[ipc] Client sequence ahead of server fd={} uid={} from_seq={} validation_seq={}",
					fd, it->second.uid, fromSeq, validationSeq);
				auto errFrame = IpcMapper::BuildErrSeqTooOld(0);
				WriteToClient(fd, errFrame);
				DisconnectClient(fd, "invalid sequence (ahead of server)");
				break;
			}
		}
	}

	bool IpcStreamServer::CheckRpcEligibility(ClientConnection& client, uint64_t requestId)
	{
		if (m_queryProvider == nullptr)
		{
			LOG_WARN("[ipc] RPC rejected; query provider unavailable fd={} uid={} req_id={}",
				client.fd, client.uid, requestId);
			WriteToClient(client.fd, IpcMapper::BuildRpcError(
				requestId, RpcErrorCode::UNAVAILABLE, "Query provider unavailable"));
			return false;
		}
		if (client.rpcInFlight || !client.pendingRpcFrames.empty())
		{
			LOG_WARN("[ipc] RPC rejected; request already in flight fd={} uid={} req_id={}",
				client.fd, client.uid, requestId);
			WriteToClient(client.fd, IpcMapper::BuildRpcError(
				requestId, RpcErrorCode::BUSY, "Another RPC response is already in flight"));
			return false;
		}

		const auto now = std::chrono::steady_clock::now();
		if (client.rpcWindowStart.time_since_epoch().count() == 0 ||
			(now - client.rpcWindowStart) >= std::chrono::seconds(1))
		{
			client.rpcWindowStart = now;
			client.rpcWindowCount = 0;
		}
		if (client.rpcWindowCount >= MAX_RPC_PER_SECOND)
		{
			LOG_WARN("[ipc] RPC rejected; rate limit exceeded fd={} uid={} req_id={} limit_per_sec={}",
				client.fd, client.uid, requestId, MAX_RPC_PER_SECOND);
			WriteToClient(client.fd, IpcMapper::BuildRpcError(
				requestId, RpcErrorCode::RATE_LIMITED, "RPC rate limit exceeded"));
			return false;
		}
		++client.rpcWindowCount;
		return true;
	}

	void IpcStreamServer::HandleSnapshotRequest(int fd, const uint8_t* payload, size_t len)
	{
		auto it = m_clients.find(fd);
		if (it == m_clients.end())
		{
			return;
		}
		auto parsed = IpcMapper::ParseSnapshotRequest(payload, len);
		if (!parsed.has_value())
		{
			const uint64_t reqId = TryExtractRequestId(payload, len).value_or(0);
			LOG_WARN("[ipc] Malformed RPC request type=SNAPSHOT fd={} uid={} req_id={}",
				fd, it->second.uid, reqId);
			WriteToClient(fd, IpcMapper::BuildRpcError(
				reqId, RpcErrorCode::INVALID_REQUEST, "Malformed SNAPSHOT_REQ or non-zero flags"));
			return;
		}

		if (!CheckRpcEligibility(it->second, parsed->requestId))
		{
			return;
		}

		RpcJob job{};
		job.type = RpcJob::Type::SNAPSHOT;
		job.connectionId = it->second.connectionId;
		job.fd = fd;
		job.uid = it->second.uid;
		job.isAdmin = it->second.isAdmin;
		job.requestId = parsed->requestId;

		EnqueueRpcJob(std::move(job));
	}

	void IpcStreamServer::HandleHistoryRequest(int fd, const uint8_t* payload, size_t len)
	{
		auto it = m_clients.find(fd);
		if (it == m_clients.end())
		{
			return;
		}
		auto parsed = IpcMapper::ParseHistoryRequest(payload, len);
		if (!parsed.has_value())
		{
			const uint64_t reqId = TryExtractRequestId(payload, len).value_or(0);
			LOG_WARN("[ipc] Malformed RPC request type=HISTORY fd={} uid={} req_id={}",
				fd, it->second.uid, reqId);
			WriteToClient(fd, IpcMapper::BuildRpcError(
				reqId, RpcErrorCode::INVALID_REQUEST, "Malformed HISTORY_REQ"));
			return;
		}

		if (!CheckRpcEligibility(it->second, parsed->requestId))
		{
			return;
		}

		RpcJob job{};
		job.type = RpcJob::Type::HISTORY;
		job.connectionId = it->second.connectionId;
		job.fd = fd;
		job.uid = it->second.uid;
		job.isAdmin = it->second.isAdmin;
		job.requestId = parsed->requestId;
		job.historyQuery = parsed->query;

		EnqueueRpcJob(std::move(job));
	}

	void IpcStreamServer::EnqueueRpcJob(RpcJob job)
	{
		{
			std::lock_guard lock(m_rpcJobMutex);
			if (m_rpcJobQueue.size() >= MAX_RPC_QUEUE_DEPTH)
			{
				LOG_WARN("[ipc] RPC rejected; server RPC queue full fd={} uid={} req_id={} capacity={}",
					job.fd, job.uid, job.requestId, MAX_RPC_QUEUE_DEPTH);
				WriteToClient(job.fd, IpcMapper::BuildRpcError(
					job.requestId, RpcErrorCode::BUSY, "Server RPC queue is full"));
				return;
			}

			auto it = m_clients.find(job.fd);
			if (it == m_clients.end())
			{
				return;
			}
			it->second.rpcInFlight = true;
			it->second.snapshotRpcInFlight = (job.type == RpcJob::Type::SNAPSHOT);
			m_rpcJobQueue.push_back(std::move(job));
		}
		m_rpcJobCv.notify_one();
	}

	void IpcStreamServer::StartRpcWorker()
	{
		if (m_queryProvider == nullptr || m_rpcThread.joinable())
		{
			return;
		}
		{
			std::lock_guard lock(m_rpcJobMutex);
			m_rpcWorkerStop = false;
			m_rpcJobQueue.clear();
		}
		{
			std::lock_guard lock(m_rpcCompletionMutex);
			m_completedRpcs.clear();
		}
		m_rpcThread = std::thread([this]() { RpcWorkerLoop(); });
	}

	void IpcStreamServer::StopRpcWorker()
	{
		{
			std::lock_guard lock(m_rpcJobMutex);
			m_rpcWorkerStop = true;
		}
		m_rpcJobCv.notify_all();
		if (m_rpcThread.joinable())
		{
			m_rpcThread.join();
		}
	}

	void IpcStreamServer::RpcWorkerLoop()
	{
		while (true)
		{
			RpcJob job{};
			{
				std::unique_lock lock(m_rpcJobMutex);
				m_rpcJobCv.wait(lock, [this]()
					{
						return m_rpcWorkerStop || !m_rpcJobQueue.empty();
					});
				if (m_rpcWorkerStop && m_rpcJobQueue.empty())
				{
					break;
				}
				job = std::move(m_rpcJobQueue.front());
				m_rpcJobQueue.pop_front();
			}

			RpcCompletion completion{};
			completion.connectionId = job.connectionId;
			completion.fd = job.fd;

			const std::optional<uint32_t> uidFilter = job.isAdmin
				? std::nullopt
				: std::optional<uint32_t>(job.uid);

			if (m_queryProvider == nullptr)
			{
				LOG_ERROR("[ipc] RPC query failed type={} conn_id={} uid={} req_id={} error='Query provider unavailable'",
					job.type == RpcJob::Type::SNAPSHOT ? "SNAPSHOT" : "HISTORY",
					job.connectionId, job.uid, job.requestId);
				completion.frames.push_back(IpcMapper::BuildRpcError(
					job.requestId, RpcErrorCode::UNAVAILABLE, "Query provider unavailable"));
			}
			else if (job.type == RpcJob::Type::SNAPSHOT)
			{
				auto res = m_queryProvider->QuerySnapshot(uidFilter);
				if (res.HasValue())
				{
					completion.frames = IpcMapper::BuildSnapshotChunks(
						job.requestId, res.Value(), job.isAdmin, job.uid);
					LOG_DEBUG("[ipc] RPC query completed type=SNAPSHOT conn_id={} uid={} req_id={} chunks={}",
						job.connectionId, job.uid, job.requestId, completion.frames.size());
				}
				else
				{
					LOG_ERROR("[ipc] RPC query failed type=SNAPSHOT conn_id={} uid={} req_id={} error='{}'",
						job.connectionId, job.uid, job.requestId, res.Error().message);
					completion.frames.push_back(IpcMapper::BuildRpcError(
						job.requestId,
						MapQueryErrorCode(res.Error().code),
						res.Error().message));
				}
			}
			else
			{
				auto res = m_queryProvider->QueryHistory(uidFilter, job.historyQuery);
				if (res.HasValue())
				{
					completion.frames = IpcMapper::BuildHistoryChunks(
						job.requestId, res.Value(), job.isAdmin);
					LOG_DEBUG("[ipc] RPC query completed type=HISTORY conn_id={} uid={} req_id={} chunks={}",
						job.connectionId, job.uid, job.requestId, completion.frames.size());
				}
				else
				{
					LOG_ERROR("[ipc] RPC query failed type=HISTORY conn_id={} uid={} req_id={} error='{}'",
						job.connectionId, job.uid, job.requestId, res.Error().message);
					completion.frames.push_back(IpcMapper::BuildRpcError(
						job.requestId,
						MapQueryErrorCode(res.Error().code),
						res.Error().message));
				}
			}

			{
				std::lock_guard lock(m_rpcCompletionMutex);
				m_completedRpcs.push_back(std::move(completion));
			}
			WakeEpollLoop();
		}
	}

	void IpcStreamServer::ProcessCompletedRpcs()
	{
		std::deque<RpcCompletion> completions;
		{
			std::lock_guard lock(m_rpcCompletionMutex);
			if (m_completedRpcs.empty())
			{
				return;
			}
			completions.swap(m_completedRpcs);
		}

		for (auto& comp : completions)
		{
			auto it = m_clients.find(comp.fd);
			if (it == m_clients.end() || it->second.connectionId != comp.connectionId)
			{
				continue;
			}
			it->second.rpcInFlight = false;
			it->second.snapshotRpcInFlight = false;

			if (!it->second.EnqueueRpcFrames(std::move(comp.frames)))
			{
				DisconnectClient(comp.fd, "pending RPC buffer limit exceeded", true);
				continue;
			}
			FlushRpcChunks(comp.fd);
		}
	}

	void IpcStreamServer::WakeEpollLoop()
	{
		if (m_wakeupFd != -1 && !m_wakeupPending.exchange(true, std::memory_order_acq_rel))
		{
			uint64_t one = 1;
			ssize_t r = write(m_wakeupFd, &one, sizeof(one));
			(void)r;
		}
	}

	void IpcStreamServer::ProcessQueuedEvents()
	{
		m_wakeupPending.store(false, std::memory_order_release);

		bool overflow = m_overflowFlag.exchange(false, std::memory_order_acq_rel);
		if (overflow)
		{
			LOG_WARN("[ipc] Event queue overflow detected; disconnecting all clients current_seq={}", CurrentSeq());
			DisconnectAllClients(ResyncReason::QUEUE_OVERFLOW);

			const uint64_t overflowHighSeq = CurrentSeq();
			uint64_t drained = 0;
			while (auto evt = m_eventQueue.TryPop())
			{
				++drained;
				(void)BuildTrackedFrame(*evt);
				m_processedSeq = std::max(m_processedSeq, evt->seq);
			}
			if (drained > 0)
			{
				m_totalEventsProcessed.fetch_add(drained, std::memory_order_relaxed);
			}
			m_processedSeq = std::max(m_processedSeq, overflowHighSeq);
			m_replayBuffer.Clear();
			RebuildFlowStateFromSnapshot();
			LOG_INFO("[ipc] Rebuilt IPC flow state after overflow drained={} processed_seq={} active_flows={}",
				drained, m_processedSeq, m_flowStates.size());
			return;
		}

		uint64_t drained = 0;
		std::vector<int> liveFds;
		liveFds.reserve(m_clients.size());
		while (auto evt = m_eventQueue.TryPop())
		{
			++drained;
			auto frame = BuildTrackedFrame(*evt);
			const uint64_t seq = evt->seq;
			m_processedSeq = seq;
			if (frame.data.empty())
			{
				continue;
			}

			if (!m_clients.empty())
			{
				liveFds.clear();
				for (auto& [fd, client] : m_clients)
				{
					if (client.state == ClientConnection::State::LIVE)
					{
						liveFds.push_back(fd);
					}
				}

				for (int fd : liveFds)
				{
					auto clientIt = m_clients.find(fd);
					if (clientIt == m_clients.end())
					{
						continue;
					}
					if (!IsEventVisibleToClient(clientIt->second, frame.uid))
					{
						continue;
					}
					if (seq <= clientIt->second.replayEndSeq)
					{
						continue;
					}

					const auto& bytes = (!clientIt->second.isAdmin && !frame.redactedData.empty())
						? frame.redactedData
						: frame.data;
					if (WriteToClient(fd, bytes))
					{
						clientIt->second.lastSentSeq = seq;
					}
				}
			}

			m_replayBuffer.Push(std::move(frame));
		}
		if (drained > 0)
		{
			m_totalEventsProcessed.fetch_add(drained, std::memory_order_relaxed);
		}
	}

	SerializedFrame IpcStreamServer::BuildTrackedFrame(const processing::SequencedEvent& event)
	{
		return std::visit([this, &event](const auto& e) -> SerializedFrame
			{
				using T = std::decay_t<decltype(e)>;
				SerializedFrame frame{};
				frame.seq = event.seq;

				if constexpr (std::is_same_v<T, processing::ProcessDiscoveredEvent>)
				{
					RecordProcessIdentity(e.processInfo);
					frame.uid = e.processInfo.uid;
					frame.data = m_mapper.SerializeProcessEvent(
						event.seq, ProcessChangeType::CREATED, e.processInfo, false);
					if (e.processInfo.parent_pid != 0 && !IsParentVisibleToSameUid(e.processInfo))
					{
						frame.redactedData = m_mapper.SerializeProcessEvent(
							event.seq, ProcessChangeType::CREATED, e.processInfo, true);
					}
				}
				else if constexpr (std::is_same_v<T, processing::ProcessClosedEvent>)
				{
					RecordProcessIdentity(e.processInfo);
					frame.uid = e.processInfo.uid;
					frame.data = m_mapper.SerializeProcessEvent(
						event.seq, ProcessChangeType::CLOSED, e.processInfo, false);
					if (e.processInfo.parent_pid != 0 && !IsParentVisibleToSameUid(e.processInfo))
					{
						frame.redactedData = m_mapper.SerializeProcessEvent(
							event.seq, ProcessChangeType::CLOSED, e.processInfo, true);
					}
				}
				else if constexpr (std::is_same_v<T, processing::FlowCreatedEvent>)
				{
					RecordProcessIdentity(e.process);
					const uint64_t startTime = (e.flowSnapshot.process_start_time != 0)
						? e.flowSnapshot.process_start_time
						: e.process.start_time;
					const std::optional<uint32_t> uid = e.flowSnapshot.uid.has_value()
						? e.flowSnapshot.uid
						: e.process.uid;
					const bool isClosed = (e.flowSnapshot.state == flow::FlowState::CLOSED);

					auto [it, inserted] = m_flowStates.emplace(
						e.flowSnapshot.flow_id,
						TrackedFlowState{ startTime, uid, isClosed });
					if (inserted && !isClosed && uid.has_value())
					{
						++m_activeFlowsByUid[*uid];
					}
					else if (!inserted)
					{
						const bool wasActive = !it->second.isClosed && it->second.uid.has_value();
						if (wasActive && isClosed)
						{
							auto cntIt = m_activeFlowsByUid.find(*it->second.uid);
							if (cntIt != m_activeFlowsByUid.end() && --cntIt->second == 0)
							{
								m_activeFlowsByUid.erase(cntIt);
							}
						}
						it->second.processStartTime = startTime;
						if (!it->second.uid.has_value())
						{
							it->second.uid = uid;
						}
						it->second.isClosed = isClosed;
					}

					frame.uid = uid;
					frame.data = m_mapper.SerializeFlowDelta(
						event.seq, FlowChangeType::CREATED, e.flowSnapshot, &e.process, startTime, uid);
				}
				else if constexpr (std::is_same_v<T, processing::FlowUpdatedEvent>)
				{
					auto it = m_flowStates.find(e.flowSnapshot.flow_id);
					const uint64_t startTime = (e.flowSnapshot.process_start_time != 0)
						? e.flowSnapshot.process_start_time
						: (it != m_flowStates.end() ? it->second.processStartTime : 0);
					const std::optional<uint32_t> uid = e.flowSnapshot.uid.has_value()
						? e.flowSnapshot.uid
						: (it != m_flowStates.end() ? it->second.uid : std::nullopt);

					if (it == m_flowStates.end())
					{
						const bool isClosed = (e.flowSnapshot.state == flow::FlowState::CLOSED);
						m_flowStates.emplace(e.flowSnapshot.flow_id, TrackedFlowState{ startTime, uid, isClosed });
						if (!isClosed && uid.has_value())
						{
							++m_activeFlowsByUid[*uid];
						}
					}

					frame.uid = uid;
					frame.data = m_mapper.SerializeFlowDelta(
						event.seq, FlowChangeType::UPDATED, e.flowSnapshot, nullptr, startTime, uid);
				}
				else if constexpr (std::is_same_v<T, processing::FlowClosedEvent>)
				{
					auto it = m_flowStates.find(e.flowSnapshot.flow_id);
					const uint64_t startTime = (e.flowSnapshot.process_start_time != 0)
						? e.flowSnapshot.process_start_time
						: (it != m_flowStates.end() ? it->second.processStartTime : 0);
					const std::optional<uint32_t> uid = e.flowSnapshot.uid.has_value()
						? e.flowSnapshot.uid
						: (it != m_flowStates.end() ? it->second.uid : std::nullopt);

					if (it != m_flowStates.end())
					{
						if (!it->second.isClosed && it->second.uid.has_value())
						{
							auto cntIt = m_activeFlowsByUid.find(*it->second.uid);
							if (cntIt != m_activeFlowsByUid.end() && --cntIt->second == 0)
							{
								m_activeFlowsByUid.erase(cntIt);
							}
						}
						it->second.isClosed = true;
						m_closedFlowOrder.push_back(e.flowSnapshot.flow_id);
						while (m_closedFlowOrder.size() > kMaxClosedFlowsRetained)
						{
							const uint64_t oldId = m_closedFlowOrder.front();
							m_closedFlowOrder.pop_front();
							auto oldIt = m_flowStates.find(oldId);
							if (oldIt != m_flowStates.end() && oldIt->second.isClosed)
							{
								m_flowStates.erase(oldIt);
							}
						}
					}

					frame.uid = uid;
					frame.data = m_mapper.SerializeFlowDelta(
						event.seq, FlowChangeType::CLOSED, e.flowSnapshot, nullptr, startTime, uid);
				}

				return frame;
			}, event.event);
	}

	void IpcStreamServer::RecordProcessIdentity(const process::ProcessInfo& info)
	{
		if (info.pid == 0 || info.start_time == 0)
		{
			return;
		}
		ProcessIdKey key{ info.pid, info.start_time };
		auto [it, inserted] = m_processUidMap.emplace(key, info.uid);
		if (!inserted)
		{
			if (!it->second.has_value() && info.uid.has_value())
			{
				it->second = info.uid;
			}
			return;
		}
		m_processOrder.push_back(key);
		while (m_processOrder.size() > kMaxTrackedProcesses)
		{
			m_processUidMap.erase(m_processOrder.front());
			m_processOrder.pop_front();
		}
	}

	bool IpcStreamServer::IsParentVisibleToSameUid(const process::ProcessInfo& info) const
	{
		if (info.parent_pid == 0 || info.parent_start_time == 0)
		{
			return true;
		}
		if (!info.uid.has_value())
		{
			return false;
		}
		auto it = m_processUidMap.find(ProcessIdKey{ info.parent_pid, info.parent_start_time });
		return it != m_processUidMap.end() && it->second.has_value() && *it->second == *info.uid;
	}

	void IpcStreamServer::RebuildFlowStateFromSnapshot()
	{
		m_flowStates.clear();
		m_closedFlowOrder.clear();
		m_activeFlowsByUid.clear();

		if (!m_liveFlowsFn)
		{
			return;
		}

		for (const auto& snap : m_liveFlowsFn())
		{
			const bool isClosed = (snap.state == flow::FlowState::CLOSED);
			m_flowStates.emplace(
				snap.flow_id,
				TrackedFlowState{ snap.process_start_time, snap.uid, isClosed });
			if (!isClosed && snap.uid.has_value())
			{
				++m_activeFlowsByUid[*snap.uid];
			}
		}
	}

	uint32_t IpcStreamServer::GetActiveFlowCountForUid(uint32_t uid) const
	{
		auto it = m_activeFlowsByUid.find(uid);
		return (it != m_activeFlowsByUid.end()) ? it->second : 0u;
	}

	bool IpcStreamServer::IsEventVisibleToClient(
		const ClientConnection& client,
		std::optional<uint32_t> eventUid)
	{
		if (client.isAdmin)
		{
			return true;
		}
		return eventUid.has_value() && *eventUid == client.uid;
	}

	void IpcStreamServer::SendHeartbeats()
	{
		int64_t now = NowMs();
		int64_t intervalMs = static_cast<int64_t>(
			std::chrono::duration_cast<std::chrono::milliseconds>(Config::Get().heartbeatInterval).count());

		if (now - m_lastHeartbeatMs < intervalMs)
		{
			return;
		}
		m_lastHeartbeatMs = now;

		if (m_clients.empty())
		{
			return;
		}

		// Ensure m_processedSeq reflects all queued events already fanned out to LIVE clients.
		ProcessQueuedEvents();

		std::vector<int> liveFds;
		liveFds.reserve(m_clients.size());
		for (auto& [fd, client] : m_clients)
		{
			if (client.state == ClientConnection::State::LIVE)
			{
				liveFds.push_back(fd);
			}
		}
		if (liveFds.empty())
		{
			return;
		}

		const uint32_t adminActiveFlows = m_activeFlowCount.load(std::memory_order_acquire);
		std::vector<uint8_t> adminHeartbeat;
		std::unordered_map<uint32_t, std::vector<uint8_t>> userHeartbeats;

		for (int fd : liveFds)
		{
			auto clientIt = m_clients.find(fd);
			if (clientIt == m_clients.end())
			{
				continue;
			}
			if (clientIt->second.isAdmin)
			{
				if (adminHeartbeat.empty())
				{
					adminHeartbeat = IpcMapper::BuildHeartbeat(m_processedSeq, adminActiveFlows);
				}
				WriteToClient(fd, adminHeartbeat);
			}
			else
			{
				const uint32_t uid = clientIt->second.uid;
				auto [hbIt, inserted] = userHeartbeats.try_emplace(uid);
				if (inserted)
				{
					hbIt->second = IpcMapper::BuildHeartbeat(m_processedSeq, GetActiveFlowCountForUid(uid));
				}
				WriteToClient(fd, hbIt->second);
			}
		}
	}

	bool IpcStreamServer::WriteToClient(int fd, const uint8_t* data, size_t len)
	{
		auto it = m_clients.find(fd);
		if (it == m_clients.end()) return false;

		if (it->second.HasPendingWrites())
		{
			FlushPendingWrites(fd);
			it = m_clients.find(fd);
			if (it == m_clients.end()) return false;
		}

		auto& client = it->second;

		if (client.HasPendingWrites())
		{
			client.AppendToWriteBuffer(data, len);

			if (client.ExceedsSlowClientLimit())
			{
				DisconnectClient(fd, "slow client buffer exceeded", true);
				return false;
			}
			return true;
		}

		size_t totalWritten = 0;
		while (totalWritten < len)
		{
			ssize_t n = send(fd, data + totalWritten, len - totalWritten, MSG_NOSIGNAL);
			if (n > 0)
			{
				totalWritten += static_cast<size_t>(n);
			}
			else if (n == -1)
			{
				if (errno == EINTR)
				{
					continue;
				}
				if (errno == EAGAIN || errno == EWOULDBLOCK)
				{
					client.AppendToWriteBuffer(data + totalWritten, len - totalWritten);
					UpdateEpollOut(fd, true);

					if (client.ExceedsSlowClientLimit())
					{
						DisconnectClient(fd, "slow client buffer exceeded", true);
						return false;
					}
					return true;
				}
				else
				{
					DisconnectClient(fd, "write error");
					return false;
				}
			}
		}

		return true;
	}

	bool IpcStreamServer::WriteToClient(int fd, const std::vector<uint8_t>& data)
	{
		return WriteToClient(fd, data.data(), data.size());
	}

	void IpcStreamServer::FlushPendingWrites(int fd)
	{
		auto it = m_clients.find(fd);
		if (it == m_clients.end()) return;

		auto& client = it->second;
		auto& buf = client.pendingWriteBuffer;

		if (buf.empty()) return;

		size_t totalWritten = 0;
		while (totalWritten < buf.size())
		{
			ssize_t n = send(fd, buf.data() + totalWritten, buf.size() - totalWritten, MSG_NOSIGNAL);
			if (n > 0)
			{
				totalWritten += static_cast<size_t>(n);
			}
			else if (n == -1)
			{
				if (errno == EINTR)
				{
					continue;
				}
				if (errno == EAGAIN || errno == EWOULDBLOCK)
				{
					break;
				}
				else
				{
					DisconnectClient(fd, "flush write error");
					return;
				}
			}
		}

		if (totalWritten > 0)
		{
			buf.erase(buf.begin(), buf.begin() + totalWritten);
		}

		if (buf.empty())
		{
			UpdateEpollOut(fd, false);
		}
	}

	void IpcStreamServer::FlushRpcChunks(int fd)
	{
		while (true)
		{
			auto it = m_clients.find(fd);
			if (it == m_clients.end())
			{
				return;
			}
			auto& client = it->second;
			if (client.HasPendingWrites() || client.pendingRpcFrames.empty())
			{
				return;
			}

			auto chunk = std::move(client.pendingRpcFrames.front());
			client.pendingRpcFrames.pop_front();
			client.pendingRpcBytes = (client.pendingRpcBytes >= chunk.size())
				? (client.pendingRpcBytes - chunk.size())
				: 0;

			if (!WriteToClient(fd, chunk))
			{
				return;
			}
		}
	}

	void IpcStreamServer::UpdateEpollOut(int fd, bool enable)
	{
		struct epoll_event ev {};
		ev.events = EPOLLIN | (enable ? EPOLLOUT : 0);
		ev.data.fd = fd;
		epoll_ctl(m_epollFd, EPOLL_CTL_MOD, fd, &ev);
	}

	int64_t IpcStreamServer::NowMs()
	{
		return std::chrono::duration_cast<std::chrono::milliseconds>(
			std::chrono::steady_clock::now().time_since_epoch()).count();
	}
}
