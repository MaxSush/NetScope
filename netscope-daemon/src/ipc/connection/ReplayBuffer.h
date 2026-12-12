#pragma once

#include <cstdint>
#include <vector>
#include <deque>

namespace netscope::ipc
{
	struct SerializedFrame
	{
		uint64_t seq;
		std::vector<uint8_t> data;
	};

	enum class ReplayStatus
	{
		OK,
		EMPTY,
		TOO_OLD,
		INVALID_SEQ
	};

	struct ReplayResult
	{
		ReplayStatus status;
		std::vector<const SerializedFrame*> frames;
		uint64_t oldestAvailableSeq = 0;
	};

	class ReplayBuffer
	{
	public:
		static constexpr size_t DEFAULT_MAX_ENTRIES = 16384;
		static constexpr size_t DEFAULT_MAX_BYTES = 4 * 1024 * 1024;

		explicit ReplayBuffer(size_t maxEntries = DEFAULT_MAX_ENTRIES, size_t maxBytes = DEFAULT_MAX_BYTES);

		void Push(SerializedFrame frame);
		ReplayResult ValidateAndReplay(uint64_t from_seq, uint64_t current_seq) const;
		void Clear();

		uint64_t OldestSeq() const;
		uint64_t NewestSeq() const;
		bool HasGap() const;
		size_t Count() const;
		size_t TotalBytes() const;
		bool Empty() const;

	private:
		std::deque<SerializedFrame> m_buffer;
		size_t m_totalBytes = 0;
		size_t m_maxEntries;
		size_t m_maxBytes;

		void EvictOldest();
	};
}