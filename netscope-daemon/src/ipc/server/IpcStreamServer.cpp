#include "IpcStreamServer.h"

#include <logger/Logger.h>
#include <config/Config.h>
#include <protocol/WireProtocol.h>

#include <sys/socket.h>
#include <sys/un.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include <fcntl.h>
#include <grp.h>
#include <sys/stat.h>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <vector>

namespace netscope::ipc
{
	IpcStreamServer::IpcStreamServer(const hostname::DnsCache& dnsCache, std::string socketPath, uint64_t instanceId, uint32_t daemonPid, size_t queueCapacity)
		: m_socketPath(std::move(socketPath)),
		m_instanceId(instanceId),
		m_daemonPid(daemonPid),
		m_startTimeMs(NowMs()),
		m_eventQueue(queueCapacity),
		m_mapper(dnsCache)
	{
	}

	IpcStreamServer::~IpcStreamServer()
	{
		CleanUp();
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
				LOG_WARN("IPC event queue overflow started at seq={}", event.seq);
			}
		}

		if (m_wakeupFd != -1 && !m_wakeupPending.exchange(true, std::memory_order_acq_rel))
		{
			uint64_t one = 1;
			ssize_t r = write(m_wakeupFd, &one, sizeof(one));
			(void)r;
		}
	}

	void IpcStreamServer::Run()
	{
		if (!SetupListenSocket())
		{
			LOG_ERROR("IPC: Failed to setup listen socket");
			return;
		}

		LOG_INFO("IPC server listening on {}", m_socketPath);

		constexpr int MAX_EVENTS = 64;
		struct epoll_event events[MAX_EVENTS];
		m_lastHeartbeatMs = NowMs();

		while (!m_shutdown.load(std::memory_order_acquire))
		{
			ProcessQueuedEvents();

			int nfds = epoll_wait(m_epollFd, events, MAX_EVENTS, 100);
			if (nfds < 0)
			{
				if (errno == EINTR) continue;
				LOG_ERROR("IPC: epoll_wait error: {}", strerror(errno));
				break;
			}

			for (int i = 0; i < nfds; ++i)
			{
				int fd = events[i].data.fd;

				if (fd == m_shutdownPipe[0])	// Shutdown signal
				{
					// Drain the pipe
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
		LOG_INFO("IPC server stopped");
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

	bool IpcStreamServer::SetupListenSocket()
	{
		if (m_socketPath.empty() || m_socketPath.size() >= sizeof(sockaddr_un::sun_path))
		{
			LOG_ERROR("IPC: Invalid socket path length: {}", m_socketPath);
			return false;
		}

		std::error_code ec;
		auto parentDir = std::filesystem::path(m_socketPath).parent_path();
		if (!parentDir.empty() && !std::filesystem::exists(parentDir, ec))
		{
			if (!std::filesystem::create_directories(parentDir, ec))
			{
				LOG_ERROR("IPC: Failed to create directory '{}': {}", parentDir.string(), ec.message());
				return false;
			}
			::chmod(parentDir.c_str(), 0775);
		}

		if (pipe(m_shutdownPipe) == -1)			// Create self-pipe for shutdown signaling
		{
			LOG_ERROR("IPC: pipe() failed: {}", strerror(errno));
			return false;
		}
		fcntl(m_shutdownPipe[0], F_SETFL, O_NONBLOCK);
		fcntl(m_shutdownPipe[1], F_SETFL, O_NONBLOCK);

		// Create Unix domain socket
		m_listenFd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
		if (m_listenFd == -1)
		{
			LOG_ERROR("IPC: socket() failed: {}", strerror(errno));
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
			LOG_ERROR("IPC: bind({}) failed: {}", m_socketPath, strerror(errno));
			CleanUp();
			return false;
		}
		::chmod(m_socketPath.c_str(), 0660);

		if (geteuid() == 0)
		{
			struct group grp {};
			struct group* result = nullptr;
			std::vector<char> buf(4096);
			if (getgrnam_r("netscope", &grp, buf.data(), buf.size(), &result) == 0 && result != nullptr)
			{
				if (::chown(m_socketPath.c_str(), -1, result->gr_gid) == -1)
				{
					LOG_WARN("IPC: Failed to chown {} to group netscope: {}", m_socketPath, strerror(errno));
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
						LOG_WARN("IPC: Failed to chown {} to SUDO_GID {}: {}", m_socketPath, gidVal, strerror(errno));
					}
				}
			}
#endif // NDEBUG
		}

		if (listen(m_listenFd, 16) == -1)
		{
			LOG_ERROR("IPC: listen() failed: {}", strerror(errno));
			CleanUp();
			return false;
		}

		// Create epoll instance
		m_epollFd = epoll_create1(0);
		if (m_epollFd == -1)
		{
			LOG_ERROR("IPC: epoll_create1() failed: {}", strerror(errno));
			CleanUp();
			return false;
		}

		// Register listen socket
		struct epoll_event ev {};
		ev.events = EPOLLIN;
		ev.data.fd = m_listenFd;
		if (epoll_ctl(m_epollFd, EPOLL_CTL_ADD, m_listenFd, &ev) == -1)
		{
			LOG_ERROR("IPC: epoll_ctl(listen) failed: {}", strerror(errno));
			CleanUp();
			return false;
		}

		// Register shutdown pipe read end
		ev.events = EPOLLIN;
		ev.data.fd = m_shutdownPipe[0];
		if (epoll_ctl(m_epollFd, EPOLL_CTL_ADD, m_shutdownPipe[0], &ev) == -1)
		{
			LOG_ERROR("IPC: epoll_ctl(pipe) failed: {}", strerror(errno));
			CleanUp();
			return false;
		}

		m_wakeupFd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
		if (m_wakeupFd == -1)
		{
			LOG_ERROR("IPC: eventfd() failed: {}", strerror(errno));
			CleanUp();
			return false;
		}

		ev.events = EPOLLIN;
		ev.data.fd = m_wakeupFd;
		if (epoll_ctl(m_epollFd, EPOLL_CTL_ADD, m_wakeupFd, &ev) == -1)
		{
			LOG_ERROR("IPC: epoll_ctl(wakeup) failed: {}", strerror(errno));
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

	void IpcStreamServer::AcceptNewClient()
	{
		while (true)
		{
			int clientFd = accept4(m_listenFd, nullptr, nullptr, SOCK_NONBLOCK);
			if (clientFd == -1)
			{
				if (errno == EAGAIN || errno == EWOULDBLOCK)
					break;  // No more pending connections
				LOG_WARN("IPC: accept4() failed: {}", strerror(errno));
				break;
			}
			// Register with epoll (read-only initially)
			struct epoll_event ev {};
			ev.events = EPOLLIN;
			ev.data.fd = clientFd;
			if (epoll_ctl(m_epollFd, EPOLL_CTL_ADD, clientFd, &ev) == -1)
			{
				LOG_WARN("IPC: epoll_ctl(client) failed: {}", strerror(errno));
				close(clientFd);
				continue;
			}

			// Create client state
			ClientConnection client;
			client.fd = clientFd;
			client.state = ClientConnection::State::AWAITING_HELLO;
			m_clients.emplace(clientFd, std::move(client));
			m_clientCount.store(static_cast<uint32_t>(m_clients.size()), std::memory_order_release);

			uint64_t uptimeMs = static_cast<uint64_t>(NowMs() - m_startTimeMs);
			auto hello = IpcMapper::BuildDaemonHello(
				m_instanceId,
				PROTOCOL_VERSION,
				IPC_SCHEMA_VERSION,  // schema_version
				m_daemonPid,
				uptimeMs,
				CurrentSeq(),
				m_activeFlowCount.load(std::memory_order_acquire));

			WriteToClient(clientFd, hello);

			LOG_INFO("IPC: Client connected fd={}", clientFd);
		}
	}

	void IpcStreamServer::DisconnectClient(int fd, const char* reason)
	{
		auto it = m_clients.find(fd);
		if (it == m_clients.end()) 
		{
			return;
		}
		LOG_INFO("IPC: Disconnecting client fd={} reason={}", fd, reason);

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
			// Best-effort send RESYNC_REQUIRED before disconnecting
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
		auto& client = it->second;

		char buf[4096];
		while (true)
		{
			ssize_t n = read(fd, buf, sizeof(buf));
			if (n > 0)
			{
				client.readBuffer.insert(client.readBuffer.end(), buf, buf + n);
			}
			else if (n == 0)
			{
				// Client disconnected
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

		while (client.readBuffer.size() >= FRAME_HEADER_SIZE)
		{
			// Read frame header: 4-byte payload_length (LE) + 1-byte frame_type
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
			// payload_length includes the frame_type byte
			// Total frame = 4 (length) + payloadLen
			size_t totalFrameSize = 4 + payloadLen;
			if (client.readBuffer.size() < totalFrameSize)
			{
				break;  // Incomplete frame, wait for more data
			}

			uint8_t frameType = hdr[4];
			const uint8_t* payload = hdr + FRAME_HEADER_SIZE;
			size_t payloadBodyLen = payloadLen - 1;  // subtract frame_type byte

			// Process frame based on client state
			if (client.state == ClientConnection::State::AWAITING_HELLO)
			{
				if (frameType == FrameType::CLIENT_HELLO)
				{
					HandleClientHello(fd, payload, payloadBodyLen);
					if (m_clients.find(fd) == m_clients.end())
					{
						return;
					}
				}
				else
				{
					DisconnectClient(fd, "expected CLIENT_HELLO");
					return;
				}
			}
			else
			{
				// Clients in LIVE/REPLAYING state should not send data frames
				// (protocol is server-push). Ignore unknown frames gracefully.
				LOG_WARN("IPC: Unexpected frame type=0x{:02x} from fd={}", frameType, fd);
			}

			// Consume the processed frame
			client.readBuffer.erase(client.readBuffer.begin(), client.readBuffer.begin() + totalFrameSize);
		}
	}

	void IpcStreamServer::HandleClientWrite(int fd)
	{
		FlushPendingWrites(fd);
	}

	void IpcStreamServer::HandleClientHello(int fd, const uint8_t* payload, size_t len)
	{
		auto it = m_clients.find(fd);
		if (it == m_clients.end()) 
		{
			return;
		}
		auto& client = it->second;

		auto hello = IpcMapper::ParseClientHello(payload, len);
		if (!hello.has_value())
		{
			DisconnectClient(fd, "malformed CLIENT_HELLO");
			return;
		}

		// Validate protocol version
		if (hello->protocolVersion != PROTOCOL_VERSION)
		{
			auto errFrame = IpcMapper::BuildErrVersion(PROTOCOL_VERSION, IPC_SCHEMA_VERSION);
			WriteToClient(fd, errFrame);
			DisconnectClient(fd, "protocol version mismatch");
			return;
		}

		// Drain pending events into m_replayBuffer before validating sequence bounds
		ProcessQueuedEvents();
		if (m_clients.find(fd) == m_clients.end())
		{
			return;
		}

		uint64_t fromSeq = hello->fromSeq;
		uint64_t latestSeq = CurrentSeq();
		// Catch any events pushed during ProcessQueuedEvents up to fromSeq
		if (fromSeq > m_processedSeq && fromSeq <= latestSeq)
		{
			ProcessQueuedEvents();
			if (m_clients.find(fd) == m_clients.end())
			{
				return;
			}
			latestSeq = CurrentSeq();
		}

		uint64_t validationSeq = (fromSeq > latestSeq) ? latestSeq : m_processedSeq;
		LOG_INFO("IPC: CLIENT_HELLO from fd={} from_seq={} processed_seq={} current_seq={}", fd, fromSeq, m_processedSeq, latestSeq);


		// Validate and replay
		auto result = m_replayBuffer.ValidateAndReplay(fromSeq, validationSeq);

		switch (result.status)
		{
		case ReplayStatus::OK:
			{
				// Send ACK first
				uint64_t replayStartSeq = result.frames.empty() ? 0 : result.frames.front()->seq;
				auto ack = IpcMapper::BuildAck(replayStartSeq, static_cast<uint32_t>(result.frames.size()));
				WriteToClient(fd, ack);

				// Send replayed frames in order
				for (const auto* frame : result.frames)
				{
					if (!WriteToClient(fd, frame->data))
					{
						// Client disconnected during replay (slow client)
						return;
					}
					client.lastSentSeq = frame->seq;
				}

				client.replayEndSeq = result.frames.empty() ? m_processedSeq : result.frames.back()->seq;
				client.state = ClientConnection::State::LIVE;
				LOG_INFO("IPC: Client fd={} → LIVE (replayed {} events from seq={})",
					fd, result.frames.size(), replayStartSeq);
				break;
			}
		case ReplayStatus::EMPTY:
			{
				// Client is fully caught up
				auto ack = IpcMapper::BuildAck(0, 0);
				WriteToClient(fd, ack);
				client.lastSentSeq = fromSeq;
				client.replayEndSeq = fromSeq;
				client.state = ClientConnection::State::LIVE;
				LOG_INFO("IPC: Client fd={} → LIVE (already caught up)", fd);
				break;
			}
		case ReplayStatus::TOO_OLD:
			{
				auto errFrame = IpcMapper::BuildErrSeqTooOld(result.oldestAvailableSeq);
				WriteToClient(fd, errFrame);
				DisconnectClient(fd, "sequence too old for replay");
				break;
			}
		case ReplayStatus::INVALID_SEQ:
			{
				auto errFrame = IpcMapper::BuildErrSeqTooOld(0);
				WriteToClient(fd, errFrame);
				DisconnectClient(fd, "invalid sequence (ahead of server)");
				break;
			}
		}
	}

	void IpcStreamServer::ProcessQueuedEvents()
	{
		// Clear pending flag BEFORE draining so concurrent producers cannot miss a wakeup.
		m_wakeupPending.store(false, std::memory_order_release);

		// Check overflow first
		bool overflow = m_overflowFlag.exchange(false, std::memory_order_acq_rel);
		if (overflow)
		{
			LOG_WARN("IPC: Queue overflow detected — disconnecting all clients");
			DisconnectAllClients(ResyncReason::QUEUE_OVERFLOW);
			m_replayBuffer.Clear();

			// Drain the queue (events may be non-contiguous after overflow)
			while (auto evt = m_eventQueue.TryPop())
			{
				auto serialized = m_mapper.Serialize(*evt);
				m_processedSeq = evt->seq;
				if (serialized.empty())
				{
					continue;
				}
				m_replayBuffer.Push(SerializedFrame{ evt->seq, std::move(serialized) });
			}
			return;
		}

		// Normal path: drain queue, serialize once, push to replay buffer, fan out
		while (auto evt = m_eventQueue.TryPop())
		{
			auto serialized = m_mapper.Serialize(*evt);
			uint64_t seq = evt->seq;
			m_processedSeq = seq;
			if (serialized.empty())
			{
				continue;
			}

			// Push to replay buffer (retains for future client replays)
			m_replayBuffer.Push(SerializedFrame{ seq, serialized });

			// Fan out to all LIVE clients
			// Collect fds first to avoid iterator invalidation from DisconnectClient
			std::vector<int> liveFds;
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
				
				if (seq <= clientIt->second.replayEndSeq)
				{
					continue;	// Already sent in replay phase
				}

				if (WriteToClient(fd, serialized))
				{
					clientIt->second.lastSentSeq = seq;
				}
				// WriteToClient handles disconnect on failure
			}
		}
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

		auto heartbeat = IpcMapper::BuildHeartbeat(
			CurrentSeq(),
			m_activeFlowCount.load(std::memory_order_acquire));

		std::vector<int> liveFds;
		for (auto& [fd, client] : m_clients)
		{
			if (client.state == ClientConnection::State::LIVE)
			{
				liveFds.push_back(fd);
			}
		}

		for (int fd : liveFds)
		{
			WriteToClient(fd, heartbeat);
		}
	}

	bool IpcStreamServer::WriteToClient(int fd, const uint8_t* data, size_t len)
	{
		auto it = m_clients.find(fd);
		if (it == m_clients.end()) return false;

		// Flush pending writes first so a client draining concurrently mid-burst
		// clears its buffer instead of accumulating to the slow-client limit.
		if (it->second.HasPendingWrites())
		{
			FlushPendingWrites(fd);
			it = m_clients.find(fd);
			if (it == m_clients.end()) return false;
		}

		auto& client = it->second;

		// If there's still pending data after trying to flush, append
		if (client.HasPendingWrites())
		{
			client.AppendToWriteBuffer(data, len);

			if (client.ExceedsSlowClientLimit())
			{
				DisconnectClient(fd, "slow client buffer exceeded");
				return false;
			}
			return true;
		}

		// Try direct write first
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
					// Buffer the remainder
					client.AppendToWriteBuffer(data + totalWritten, len - totalWritten);
					UpdateEpollOut(fd, true);

					if (client.ExceedsSlowClientLimit())
					{
						DisconnectClient(fd, "slow client buffer exceeded");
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

		// If fully flushed, disable EPOLLOUT
		if (buf.empty())
		{
			UpdateEpollOut(fd, false);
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
		return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
	}
}