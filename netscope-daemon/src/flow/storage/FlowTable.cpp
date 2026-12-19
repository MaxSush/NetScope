#include "FlowTable.h"

#include <logger/Logger.h>
#include <utility>
#include <mutex>
#include <unordered_set>

#include <pipeline/LifecycleContext.h>
#include <model/ProcessInfo.h>
#include <model/ProcessResult.h>
#include "model/Flow.h"
#include "net/InterfaceResolver.h"

namespace netscope::flow
{
	namespace
	{
		void ResolveIfIndexIfMissing(
			Flow& flow,
			const IPAddress& source,
			const IPAddress& destination,
			InterfaceResolver* resolver)
		{
			if (flow.IfIndex() != 0 || flow.HasAttemptedRouteResolution() || resolver == nullptr)
			{
				return;
			}

			flow.MarkRouteResolutionAttempted();
			const uint32_t resolved = resolver->ResolveRoute(source, destination);
			if (resolved != 0)
			{
				flow.SetInferredIfIndex(resolved);
			}
		}
	}

	Flow* FlowTable::Find(const FlowKey& key)
	{
		std::shared_lock lock(m_mutex);

		auto it = m_flows.find(key);
		if (it != m_flows.end())
		{
			return &it->second;
		}
		return nullptr;
	}

	FlowResult FlowTable::GetOrDefault(
		const FlowKey& key,
		const NetworkEvent& event,
		InterfaceResolver* resolver,
		const process::ProcessInfo* processInfo)
	{
		std::lock_guard lock(m_mutex);

		auto it = m_flows.find(key);
		if (it != m_flows.end())
		{
			if (processInfo != nullptr && it->second.GetProcessStartTime() == 0)
			{
				it->second.SetProcessIdentity(processInfo->start_time, processInfo->uid);
			}
			// Flow Already Closed
			if (it->second.GetState() == FlowState::CLOSED)
			{
				return { it->second.GetSnapshot(), FlowChange::UPDATED};
			}

			FlowChange change = FlowChange::UPDATED;
			if(it->second.GetState() == FlowState::IDLE)
			{
				it->second.SetState(FlowState::ACTIVE);
				change = FlowChange::RESUMED;
			}
			it->second.Update(event);
			ResolveIfIndexIfMissing(it->second, event.sourceAddress, event.destinationAddress, resolver);
			return { it->second.GetSnapshot(), change };
		}
		auto result = m_flows.emplace(key, Flow(event, key));
		result.first->second.SetFlowId(m_next_flow_id.fetch_add(1));
		if (processInfo != nullptr)
		{
			result.first->second.SetProcessIdentity(processInfo->start_time, processInfo->uid);
		}
		result.first->second.Update(event);
		ResolveIfIndexIfMissing(result.first->second, event.sourceAddress, event.destinationAddress, resolver);
		return { result.first->second.GetSnapshot(), FlowChange::CREATED };
	}

	std::optional<FlowResult> FlowTable::CloseFlows(const FlowKey& key, FlowTerminationInfo info)
	{
		std::lock_guard lock(m_mutex);

		auto it = m_flows.find(key);
		if (it == m_flows.end())
		{
			return std::nullopt;
		}

		if (it->second.GetState() == FlowState::CLOSED)
		{
			return std::nullopt;
		}

		it->second.SetState(FlowState::CLOSED);
		it->second.SetTerminationInfo(info);
		
		return FlowResult{ it->second.GetSnapshot(), FlowChange::CLOSED };
	}

	std::vector<FlowResult> FlowTable::CloseFlowsByPid(const uint32_t pid, CloseReason reason)
	{
		std::vector<FlowResult> results;
		std::lock_guard lock(m_mutex);

		for (auto& [key, flow] : m_flows)
		{
			if (flow.GetPID() == pid && flow.GetState() != FlowState::CLOSED)
			{
				flow.SetState(FlowState::CLOSED);
				flow.SetCloseReason(reason);
				results.emplace_back(FlowResult{ flow.GetSnapshot(), FlowChange::CLOSED });
			}
		}

		return results;
	}

	std::vector<FlowResult> FlowTable::CloseAllActive(CloseReason reason)
	{
		std::vector<FlowResult> results;
		std::unique_lock lock(m_mutex);

		for (auto& [key, flow] : m_flows)
		{
			if (flow.GetState() != FlowState::CLOSED)
			{
				flow.SetState(FlowState::CLOSED);
				flow.SetCloseReason(reason);
				results.emplace_back(FlowResult{ flow.GetSnapshot(), FlowChange::CLOSED });
			}
		}

		return results;
	}

	void FlowTable::Remove(const FlowKey& key)
	{
		std::lock_guard lock(m_mutex);
		m_flows.erase(key);
	}

	void FlowTable::Clear()
	{
		std::lock_guard lock(m_mutex);

		m_flows.clear();
	}

	size_t FlowTable::Size() const
	{
		std::shared_lock lock(m_mutex);
		return m_flows.size();
	}

	bool FlowTable::Empty() const
	{
		std::shared_lock lock(m_mutex);
		return m_flows.empty();
	}

	void FlowTable::UpdateFlowLifeCycle(processing::LifecycleContext& context)
	{
		size_t idleCount = 0;
		size_t closedCount = 0;
		size_t totalFlows = 0;
		{
			std::lock_guard lock(m_mutex);

			std::unordered_set<uint32_t> exitedSet;
			for (const auto& proc : context.exitedProcess)
			{
				exitedSet.insert(proc.GetProcess().pid);
			}

			for (auto& [key, flow] : m_flows)
			{
				if (flow.GetState() == FlowState::CLOSED)
				{
					continue;
				}

				// Process Exit detection
				if (!exitedSet.empty() && exitedSet.count(flow.GetPID()))
				{
					flow.SetState(FlowState::CLOSED);
					flow.SetCloseReason(CloseReason::PROCESS_EXITED);
					context.flowChanges.emplace_back(FlowResult{ flow.GetSnapshot(), FlowChange::CLOSED });
					++closedCount;
					continue;
				}

				// Active -> Idle transition
				if (flow.GetState() == FlowState::ACTIVE && flow.IsIdle(context.now))
				{
					flow.SetState(FlowState::IDLE);
					context.flowChanges.emplace_back(FlowResult{ flow.GetSnapshot(), FlowChange::IDLE });
					++idleCount;
					continue;
				}

				// IDLE Flows timeout
				if (flow.GetState() == FlowState::IDLE)
				{
					bool shouldClose = false;

					if (flow.GetKey().protocol == Protocol::UDP)
					{
						shouldClose = flow.HasUdpIdleTimeout(context.now);
					}
					else if (flow.GetKey().protocol == Protocol::TCP)
					{
						shouldClose = flow.HasTcpIdleTimeout(context.now);
					}

					if (shouldClose)
					{
						flow.SetState(FlowState::CLOSED);
						flow.SetCloseReason(CloseReason::IDLE_TIMEOUT);
						context.flowChanges.emplace_back(FlowResult{ flow.GetSnapshot(), FlowChange::CLOSED });
						++closedCount;
					}
				}
			}
			totalFlows = m_flows.size();
		}

		if (idleCount > 0 || closedCount > 0)
		{
			LOG_DEBUG("[flow] Flow lifecycle sweep transitioned_idle={} closed={} total_flows={}",
				idleCount, closedCount, totalFlows);
		}
	}

	void FlowTable::CleanUpClosedFlows(Steady_TimePoint now)
	{
		size_t evicted = 0;
		size_t remaining = 0;
		{
			std::lock_guard lock(m_mutex);

			for (auto it = m_flows.begin(); it != m_flows.end(); )
			{
				if (it->second.CanEvict(now))
				{
					it = m_flows.erase(it);
					++evicted;
				}
				else
				{
					++it;
				}
			}
			remaining = m_flows.size();
		}

		if (evicted > 0)
		{
			LOG_DEBUG("[flow] Evicted closed flows count={} remaining_flows={}", evicted, remaining);
		}
	}

	std::vector<FlowSnapshot> FlowTable::GetSnapshot() const
	{
		std::vector<FlowSnapshot> snapshot;
		{
			std::shared_lock lock(m_mutex);
			snapshot.reserve(m_flows.size());
			for (const auto& [key, flow] : m_flows)
			{
				snapshot.emplace_back(flow.GetSnapshot());
			}
		}
		return snapshot;
	}

}
