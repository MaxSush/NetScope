#pragma once

#include "loader/BpfLoader.h"
#include <tracker/IBpfTracker.h>

#include <thread>

namespace netscope
{
	class CaptureRuntime : public IBpfTracker
	{
	public:
		CaptureRuntime(BoundedEventQueue<NetworkEvent>& queue);

		bool Initialize();
		void Run();
		void Stop();

		// Inherited via IBpfTracker
		bool TrackPid(uint32_t pid) const override;
		void UntrackPid(uint32_t pid) const override;

		uint64_t UserspaceDrops() const { return m_loader.UserspaceDrops(); }
		uint64_t KernelRingbufDrops() const { return m_loader.KernelRingbufDrops(); }
		bool IsCaptureDegraded() const { return m_loader.IsCaptureDegraded(); }

	private:
		BoundedEventQueue<NetworkEvent>& m_queue;
		BPFLoader m_loader;

	};
}