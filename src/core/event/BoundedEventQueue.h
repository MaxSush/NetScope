#pragma once

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <optional>
#include <queue>
#include <time/TimeUtils.h>

namespace netscope
{
	enum class QueuePushResult
	{
		OK,
		FULL,
		TIMEOUT,
		SHUTDOWN
	};

	template<typename T>
	class BoundedEventQueue
	{
	public:
		explicit BoundedEventQueue(size_t capacity = 16384)
			: m_capacity(std::max<size_t>(capacity, 1))
		{
		}

		QueuePushResult TryPush(const T& item)
		{
			{
				std::lock_guard lock(m_mutex);
				if (m_shutdown)
				{
					return QueuePushResult::SHUTDOWN;
				}
				if (m_queue.size() >= m_capacity)
				{
					return QueuePushResult::FULL;
				}
				m_queue.push(item);
			}
			m_notEmpty.notify_one();
			return QueuePushResult::OK;
		}

		QueuePushResult TryPush(T&& item)
		{
			{
				std::lock_guard lock(m_mutex);
				if (m_shutdown)
				{
					return QueuePushResult::SHUTDOWN;
				}
				if (m_queue.size() >= m_capacity)
				{
					return QueuePushResult::FULL;
				}
				m_queue.push(std::move(item));
			}
			m_notEmpty.notify_one();
			return QueuePushResult::OK;
		}

		QueuePushResult PushFor(const T& item, Milliseconds timeout)
		{
			{
				std::unique_lock lock(m_mutex);
				m_notFull.wait_for(lock, timeout, [this]()
					{
						return m_shutdown || m_queue.size() < m_capacity;
					});

				if (m_shutdown)
				{
					return QueuePushResult::SHUTDOWN;
				}
				if (m_queue.size() >= m_capacity)
				{
					return QueuePushResult::TIMEOUT;
				}
				m_queue.push(item);
			}
			m_notEmpty.notify_one();
			return QueuePushResult::OK;
		}

		QueuePushResult PushFor(T&& item, Milliseconds timeout)
		{
			{
				std::unique_lock lock(m_mutex);
				m_notFull.wait_for(lock, timeout, [this]()
					{
						return m_shutdown || m_queue.size() < m_capacity;
					});

				if (m_shutdown)
				{
					return QueuePushResult::SHUTDOWN;
				}
				if (m_queue.size() >= m_capacity)
				{
					return QueuePushResult::TIMEOUT;
				}
				m_queue.push(std::move(item));
			}
			m_notEmpty.notify_one();
			return QueuePushResult::OK;
		}

		// Returns std::nullopt ONLY when both shutdown AND empty (drain-on-shutdown)
		std::optional<T> Pop()
		{
			std::optional<T> result;
			{
				std::unique_lock lock(m_mutex);
				m_notEmpty.wait(lock, [this]()
					{
						return m_shutdown || !m_queue.empty();
					});

				if (m_queue.empty())
				{
					return std::nullopt;
				}

				result.emplace(std::move(m_queue.front()));
				m_queue.pop();
			}
			m_notFull.notify_one();
			return result;
		}

		std::optional<T> TryPop()
		{
			std::optional<T> result;
			{
				std::lock_guard lock(m_mutex);
				if (m_queue.empty())
				{
					return std::nullopt;
				}
				result.emplace(std::move(m_queue.front()));
				m_queue.pop();
			}
			m_notFull.notify_one();
			return result;
		}

		// Returns std::nullopt on BOTH timeout and (shutdown && empty) so batch callers flush cleanly
		std::optional<T> PopFor(Milliseconds timeout)
		{
			std::optional<T> result;
			{
				std::unique_lock lock(m_mutex);
				m_notEmpty.wait_for(lock, timeout, [this]()
					{
						return m_shutdown || !m_queue.empty();
					});

				if (m_queue.empty())
				{
					return std::nullopt;
				}

				result.emplace(std::move(m_queue.front()));
				m_queue.pop();
			}
			m_notFull.notify_one();
			return result;
		}

		void Shutdown()
		{
			{
				std::lock_guard lock(m_mutex);
				m_shutdown = true;
			}
			m_notEmpty.notify_all();
			m_notFull.notify_all();
		}

		void ShutDown() { Shutdown(); }

		bool IsShutdown() const
		{
			std::lock_guard lock(m_mutex);
			return m_shutdown;
		}

		size_t Size() const
		{
			std::lock_guard lock(m_mutex);
			return m_queue.size();
		}

		bool Empty() const
		{
			std::lock_guard lock(m_mutex);
			return m_queue.empty();
		}

		size_t Capacity() const { return m_capacity; }

	private:
		std::queue<T> m_queue;
		size_t m_capacity;
		mutable std::mutex m_mutex;
		std::condition_variable m_notEmpty;
		std::condition_variable m_notFull;
		bool m_shutdown = false;
	};
}