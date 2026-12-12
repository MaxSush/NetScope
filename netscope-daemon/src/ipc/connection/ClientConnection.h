#pragma once

#include <cstdint>
#include <cstddef>
#include <vector>

namespace netscope::ipc
{
	struct ClientConnection
	{
		int fd = -1;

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

		uint64_t lastSentSeq = 0;
		uint64_t replayEndSeq = 0;


		bool HasPendingWrites() const;
		size_t PendingBytes() const;
		void AppendToWriteBuffer(const uint8_t* data, size_t len);
		bool ExceedsSlowClientLimit() const;
	};
}