#pragma once

#include <model/FlowStatistics.h>
#include <model/FlowKey.h>
#include <model/FlowSnapshot.h>
#include <model/FlowState.h>
#include <event/NetworkEvent.h>

#include <time/TimeUtils.h>

#include <sys/types.h>
#include <optional>


namespace netscope::flow
{
	class Flow
	{
	public:
		explicit Flow(const NetworkEvent& event, const FlowKey& key);

		void Update(const NetworkEvent& event);

		void SetFlowId(uint64_t id) { m_snapshot.flow_id = id; }
		uint64_t GetFlowId() const { return m_snapshot.flow_id; }
		void SetIfIndex(uint32_t ifindex, InterfaceAttribution attribution = InterfaceAttribution::INFERRED);
		void SetInferredIfIndex(uint32_t ifindex);
		uint32_t IfIndex() const { return m_snapshot.ifindex; }
		InterfaceAttribution GetInterfaceAttribution() const { return m_snapshot.interfaceAttribution; }
		bool HasExactInterface() const { return m_snapshot.HasExactInterface(); }
		bool HasAttemptedRouteResolution() const { return m_snapshot.routeResolutionAttempted; }
		void MarkRouteResolutionAttempted() { m_snapshot.routeResolutionAttempted = true; }
		void SetProcessIdentity(uint64_t startTime, std::optional<uint32_t> uid)
		{
			m_snapshot.process_start_time = startTime;
			if (!m_snapshot.uid.has_value() && uid.has_value())
			{
				m_snapshot.uid = uid;
			}
		}
		uint64_t GetProcessStartTime() const { return m_snapshot.process_start_time; }
		std::optional<uint32_t> GetUid() const { return m_snapshot.uid; }

		pid_t GetPID() const;
		const FlowKey& GetKey() const;

		bool IsIdle(Steady_TimePoint timeout) const;
		Duration GetIdleTime() const;

		FlowSnapshot GetSnapshot() const;

		inline FlowState GetState() const { return m_snapshot.state; }
		void SetState(FlowState state);

		void SetCloseReason(CloseReason reason);
		void SetTerminationInfo(FlowTerminationInfo info);
		
		inline void SetCloseInfo(FlowTerminationInfo reason) { m_snapshot.terminationInfo = reason; }
		inline std::optional<FlowTerminationInfo> GetCloseReason() const { return m_snapshot.terminationInfo; }

		bool CanEvict(Steady_TimePoint now) const;
		bool HasTcpIdleTimeout(Steady_TimePoint now) const;
		bool HasUdpIdleTimeout(Steady_TimePoint now) const;
	private:
		FlowSnapshot m_snapshot;

		Steady_TimePoint m_lastActivity;
	};
}