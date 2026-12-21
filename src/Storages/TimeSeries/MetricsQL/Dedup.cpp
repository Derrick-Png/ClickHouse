/// Ported from VictoriaMetrics `lib/storage/dedup.go` (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0.

#include <Storages/TimeSeries/MetricsQL/Dedup.h>

#include <bit>


namespace DB::MetricsQL
{

namespace
{

bool isStaleNaN(Float64 f)
{
    return std::bit_cast<UInt64>(f) == 0x7ff0000000000002ULL;
}

bool needsDedup(const std::vector<Int64> & timestamps, Int64 dedup_interval)
{
    if (timestamps.size() < 2 || dedup_interval <= 0)
        return false;
    Int64 ts_next = timestamps[0] + dedup_interval - 1;
    ts_next -= ts_next % dedup_interval;
    for (size_t i = 1; i < timestamps.size(); ++i)
    {
        Int64 ts = timestamps[i];
        if (ts <= ts_next)
            return true;
        ts_next += dedup_interval;
        if (ts_next < ts)
        {
            ts_next = ts + dedup_interval - 1;
            ts_next -= ts_next % dedup_interval;
        }
    }
    return false;
}

/// The value kept for the samples with the timestamp of `timestamps[j]` that end at index `j`.
Float64 lastValueWithMaxForEqualTimestamps(const std::vector<Int64> & timestamps, const std::vector<Float64> & values, size_t j)
{
    Int64 ts_prev = timestamps[j];
    Float64 v_prev = values[j];
    while (j > 0 && timestamps[j - 1] == ts_prev)
    {
        --j;
        if (isStaleNaN(values[j]))
            continue;
        if (isStaleNaN(v_prev))
        {
            v_prev = values[j];
            continue;
        }
        if (values[j] > v_prev)
            v_prev = values[j];
    }
    return v_prev;
}

}

void deduplicateSamples(std::vector<Int64> & timestamps, std::vector<Float64> & values, Int64 dedup_interval)
{
    if (!needsDedup(timestamps, dedup_interval))
        return;

    Int64 ts_next = timestamps[0] + dedup_interval - 1;
    ts_next -= ts_next % dedup_interval;
    std::vector<Int64> dst_timestamps;
    std::vector<Float64> dst_values;
    for (size_t k = 1; k < timestamps.size(); ++k)
    {
        Int64 ts = timestamps[k];
        if (ts <= ts_next)
            continue;
        size_t j = k - 1;
        dst_timestamps.push_back(timestamps[j]);
        dst_values.push_back(lastValueWithMaxForEqualTimestamps(timestamps, values, j));
        ts_next += dedup_interval;
        if (ts_next < ts)
        {
            ts_next = ts + dedup_interval - 1;
            ts_next -= ts_next % dedup_interval;
        }
    }
    size_t j = timestamps.size() - 1;
    dst_timestamps.push_back(timestamps[j]);
    dst_values.push_back(lastValueWithMaxForEqualTimestamps(timestamps, values, j));

    timestamps = std::move(dst_timestamps);
    values = std::move(dst_values);
}

}
