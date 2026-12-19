#include "NetworkCoordinator.h"

#include <pipeline/LifecycleContext.h>
#include <model/FlowResult.h>
#include <logger/Logger.h>

#include <activity/FlowCreatedEvent.h>
#include <activity/FlowUpdatedEvent.h>
#include <activity/FlowClosedEvent.h>
#include <activity/ProcessDiscoveredEvent.h>
#include <activity/ProcessClosedEvent.h>


namespace netscope::processing
{
	NetworkCoordinator::NetworkCoordinator()
	{
	}

	void NetworkCoordinator::Coordinate(const ProcessingContext& context)
	{
		// Emit process discoveries strictly root -> parent -> child BEFORE flow events.
		for (const auto& ancestor : context.newlyDiscoveredAncestors)
		{
			PublishOrdered(ProcessDiscoveredEvent{ ancestor });
		}

		if (context.process.has_value() && context.process->IsStarted())
		{
			PublishOrdered(ProcessDiscoveredEvent{ context.process->GetProcess() });
		}

		// Single-flow result (PACKET, CONNECTION_CLOSED)
        if (context.flow.has_value())
        {
            switch (context.flow->change)
            {
			case flow::FlowChange::CREATED:
				if (context.process.has_value())
				{
					auto snap = context.flow->GetSnapshot();
					if (snap.process_start_time == 0)
					{
						snap.process_start_time = context.process->GetProcess().start_time;
					}
					if (!snap.uid.has_value())
					{
						snap.uid = context.process->GetProcess().uid;
					}
					FlowCreatedEvent evt{ std::move(snap), context.process->GetProcess() };
					PublishOrdered(std::move(evt));
				}
				else
				{
					process::ProcessInfo unknownProc{};
					unknownProc.pid = context.input.pid;
					unknownProc.name = "Unknown";

					auto snap = context.flow->GetSnapshot();
					LOG_DEBUG("[processing] Flow created with unresolved process identity flow_id={} pid={}",
						snap.flow_id, context.input.pid);
					FlowCreatedEvent evt{ std::move(snap), unknownProc };
					PublishOrdered(std::move(evt));
				}
				break;
			case flow::FlowChange::UPDATED:
			case flow::FlowChange::RESUMED:
				{
					FlowUpdatedEvent evt{ context.flow->GetSnapshot() };
					PublishOrdered(std::move(evt));
					break;
				}
			case flow::FlowChange::CLOSED:
			{
				FlowClosedEvent evt{ context.flow->GetSnapshot() };
				PublishOrdered(std::move(evt));
				break;
			}
			default:
				break;
            }
        }

		// Multi-flow result (PROCESS_EXITED)
		for (const auto& closedFlow : context.closedFlows)
		{
			FlowClosedEvent evt{ closedFlow.GetSnapshot() };
			PublishOrdered(std::move(evt));
		}

		// Process exit event
		if (context.process.has_value() && context.process->IsExited())
		{
			ProcessClosedEvent evt{ context.process->GetProcess() };
			PublishOrdered(std::move(evt));
		}
	}

    void NetworkCoordinator::Coordinate(const LifecycleContext& context)
    {
		for (const auto& flow : context.flowChanges)
		{
            switch (flow.change)
            {
            case flow::FlowChange::IDLE:
			{
				FlowUpdatedEvent evt{ flow.GetSnapshot() };
				PublishOrdered(std::move(evt));
				break;
			}
			case flow::FlowChange::CLOSED:
			{
				FlowClosedEvent evt{ flow.GetSnapshot() };
				PublishOrdered(std::move(evt));
				break;
			}
			default:
                break;
            }
		}

		for (const auto& processResult : context.exitedProcess)
		{
			ProcessClosedEvent evt{ processResult.process };
			PublishOrdered(std::move(evt));
		}
    }

	void NetworkCoordinator::SubscribeOrdered(core::IOrderedEventSubscriber& subscriber)
	{
		m_orderedSubscribers.push_back(&subscriber);
		LOG_DEBUG("[processing] Registered ordered event subscriber total={}", m_orderedSubscribers.size());
	}

	void NetworkCoordinator::PublishOrdered(DomainEvent event)
	{
		std::lock_guard lock(m_publishMutex);

		uint64_t seq = m_nextSeq.fetch_add(1);
		SequencedEvent seqEvent{ seq, std::move(event) };

		for (auto* sub : m_orderedSubscribers)
		{
			sub->OnOrderedEvent(seqEvent);
		}
	}

}