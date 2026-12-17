#pragma once

#include <chrono>
#include <cstdint>
#include <cstddef>
#include <deque>
#include <vector>

namespace netscope::ipc
{
	struct ClientConnection
	{
		int fd = -1;
		uint64_t connectionId = 0;
		uint32_t uid = 0;
		bool isAdmin = false;

		enum class State
		{
			AWAITING_HELLO,
			REPLAYING,
			LIVE,
			DISCONNECTING
		};

		State state = State::AWAITING_HELLO;

		std::vector<uint8_t> pendingWriteBuffer;
		std::vector<uint8_t> readBuffer;

		// Paced RPC chunks (SNAPSHOT_RESP / HISTORY_RESP) flushed as socket drains.
		std::deque<std::vector<uint8_t>> pendingRpcFrames;
		size_t pendingRpcBytes = 0;
		bool rpcInFlight = false;
		bool snapshotRpcInFlight = false;
		std::chrono::steady_clock::time_point rpcWindowStart{};
		uint32_t rpcWindowCount = 0;

		uint64_t lastSentSeq = 0;
		uint64_t replayEndSeq = 0;

		bool HasPendingWrites() const;
		size_t PendingBytes() const;
		void AppendToWriteBuffer(const uint8_t* data, size_t len);
		bool ExceedsSlowClientLimit() const;
		bool EnqueueRpcFrames(std::vector<std::vector<uint8_t>>&& frames);
	};
}