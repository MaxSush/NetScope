#include "ClientConnection.h"
#include <protocol/WireProtocol.h>

namespace netscope::ipc
{

	bool ClientConnection::HasPendingWrites() const
	{
		return !pendingWriteBuffer.empty();
	}

	size_t ClientConnection::PendingBytes() const
	{
		return pendingWriteBuffer.size();
	}

	void ClientConnection::AppendToWriteBuffer(const uint8_t* data, size_t len)
	{
		pendingWriteBuffer.insert(pendingWriteBuffer.end(), data, data + len);
	}

	bool ClientConnection::ExceedsSlowClientLimit() const
	{
		return pendingWriteBuffer.size() > SLOW_CLIENT_BUFFER_LIMIT;
	}

	bool ClientConnection::EnqueueRpcFrames(std::vector<std::vector<uint8_t>>&& frames)
	{
		size_t added = 0;
		for (const auto& f : frames)
		{
			added += f.size();
		}
		if (pendingRpcBytes + added > MAX_PENDING_RPC_BYTES)
		{
			return false;
		}
		for (auto& f : frames)
		{
			pendingRpcBytes += f.size();
			pendingRpcFrames.push_back(std::move(f));
		}
		return true;
	}

}