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

}