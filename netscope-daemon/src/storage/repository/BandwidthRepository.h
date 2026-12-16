#pragma once
#include <database/IDatabase.h>

namespace netscope::storage
{
	class BandwidthRepository
	{
	public:
		explicit BandwidthRepository(IDatabase& database);

		DatabaseResult AccumulateHourly(int64_t processId, int64_t hourTimestamp,
			uint64_t uploadBytes, uint64_t downloadBytes, uint32_t flowCount);
		DatabaseResult AccumulateDaily(int64_t processId, int64_t dayTimestamp,
			uint64_t uploadBytes, uint64_t downloadBytes, uint32_t flowCount);

		DatabaseResult RollUpDaily(int64_t dayTimestamp);

		DatabaseResult PurgeHourlyBefore(int64_t cutoffTimestamp);
		DatabaseResult PurgeDailyBefore(int64_t cutoffTimestamp);

	private:
		DatabaseResult AccumulateBucket(const char* sql, int64_t processId, int64_t bucketTimestamp,
			uint64_t uploadBytes, uint64_t downloadBytes, uint32_t flowCount);

		IDatabase& m_db;
	};
}