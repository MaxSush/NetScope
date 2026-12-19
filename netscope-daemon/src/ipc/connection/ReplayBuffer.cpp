#include "ReplayBuffer.h"
#include <logger/Logger.h>

namespace netscope::ipc
{
	ReplayBuffer::ReplayBuffer(size_t maxEntries, size_t maxBytes)
		: m_maxEntries(maxEntries),
		m_maxBytes(maxBytes)
	{
	}

	void ReplayBuffer::Push(SerializedFrame frame)
	{
		if (!m_buffer.empty() && frame.seq != m_buffer.back().seq + 1)
		{
			LOG_WARN("[ipc] Replay buffer sequence gap detected; clearing buffer expected_seq={} actual_seq={} dropped_entries={}",
				m_buffer.back().seq + 1, frame.seq, m_buffer.size());
			Clear();
		}

		m_totalBytes += frame.ByteFootprint();

		while (m_buffer.size() >= m_maxEntries || m_totalBytes > m_maxBytes)
		{
			if(m_buffer.empty())
			{
				break;
			}
			EvictOldest();
		}

		m_buffer.push_back(std::move(frame));
	}

	ReplayResult ReplayBuffer::ValidateAndReplay(uint64_t from_seq, uint64_t current_seq) const
	{
		if (HasGap())
		{
			return { ReplayStatus::TOO_OLD, {}, NewestSeq() };
		}
		if (from_seq > current_seq)
		{
			return { ReplayStatus::INVALID_SEQ, {}, 0 };
		}

		if (from_seq == current_seq)
		{
			return { ReplayStatus::EMPTY, {}, 0 };
		}

		if (from_seq == UINT64_MAX)
		{
			return { ReplayStatus::INVALID_SEQ, {}, 0 };
		}

		if (m_buffer.empty())
		{
			if (from_seq < current_seq)
			{
				return { ReplayStatus::TOO_OLD, {}, 0 };
			}
			return { ReplayStatus::EMPTY, {}, 0 };
		}

		uint64_t neededSeq = from_seq + 1;
		if (neededSeq < OldestSeq())
		{
			return { ReplayStatus::TOO_OLD, {}, OldestSeq() };
		}

		std::vector<const SerializedFrame*> frames;
		for (const auto& f : m_buffer)
		{
			if (f.seq > from_seq)
			{
				frames.push_back(&f);
			}
		}

		return { ReplayStatus::OK, std::move(frames), 0 };
	}

	void ReplayBuffer::Clear()
	{
		m_buffer.clear();
		m_totalBytes = 0;
	}

	uint64_t ReplayBuffer::OldestSeq() const
	{
		if (m_buffer.empty())
		{
			return 0;
		}
		return m_buffer.front().seq;
	}

	uint64_t ReplayBuffer::NewestSeq() const
	{
		if (m_buffer.empty())
		{
			return 0;
		}
		return m_buffer.back().seq;
	}

	bool ReplayBuffer::HasGap() const
	{
		if (m_buffer.size() <= 1)
		{
			return false;
		}
		return (NewestSeq() - OldestSeq() + 1) != m_buffer.size();
	}

	size_t ReplayBuffer::Count() const
	{
		return m_buffer.size();
	}

	size_t ReplayBuffer::TotalBytes() const
	{
		return m_totalBytes;
	}

	bool ReplayBuffer::Empty() const
	{
		return m_buffer.empty();
	}

	void ReplayBuffer::EvictOldest()
	{
		if (m_buffer.empty())
		{
			return;
		}
		m_totalBytes -= m_buffer.front().ByteFootprint();
		m_buffer.pop_front();
	}
}