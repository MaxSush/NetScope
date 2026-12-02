#pragma once

#include <queue>
#include <mutex>
#include <optional>
#include <condition_variable>
#include <cstddef>

/*
* returns `false` when at capacity
* returns items even after `m_shutdown` is set AND returns `std::nullopt` only when both shutdown AND empty
*/

namespace netscope
{
	template<typename T>
	class BoundedEventQueue
	{
	public:
		explicit BoundedEventQueue(size_t capacity = 16384)
			: m_capacity(capacity)
		{
		}

		bool TryPush(const T& item)
		{
			{
				std::lock_guard lock(m_mutex);
				if (m_queue.size() >= m_capacity)
				{
					return false;
				}
				m_queue.push(item);
			}
			m_condition.notify_one();
			return true;
		}

		bool TryPush(T&& item)
		{
			{
				std::lock_guard lock(m_mutex);
				if (m_queue.size() >= m_capacity)
				{
					return false;
				}
				m_queue.push(std::move(item));
			}
			m_condition.notify_one();
			return true;
		}

		std::optional<T> Pop()
		{
			std::unique_lock lock(m_mutex);
			m_condition.wait(lock, [this]()
				{
					return m_shutdown || !m_queue.empty();
				}
			);

			if (!m_queue.empty())
			{
				T item = std::move(m_queue.front());
				m_queue.pop();
				return item;
			}

			return std::nullopt;
		}

		std::optional<T> TryPop()
		{
			std::lock_guard lock(m_mutex);
			if (m_queue.empty())
			{
				return std::nullopt;
			}
			T item = std::move(m_queue.front());
			m_queue.pop();
			return item;
		}

		void ShutDown()
		{
			{
				std::lock_guard lock(m_mutex);
				m_shutdown = true;
			}
			m_condition.notify_all();
		}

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

		size_t Capacity() const { return m_capacity; }

	private:
		std::queue<T> m_queue;
		size_t m_capacity;
		mutable std::mutex m_mutex;
		std::condition_variable m_condition;
		bool m_shutdown = false;
	};
}