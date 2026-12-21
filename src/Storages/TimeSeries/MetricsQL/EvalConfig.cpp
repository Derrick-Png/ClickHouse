/// Ported from VictoriaMetrics `app/vmselect/promql/eval.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.x fixes.

#include <Storages/TimeSeries/MetricsQL/EvalConfig.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/AST.h>
#include <Storages/TimeSeries/MetricsQL/Common.h>


namespace DB
{

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
}

namespace MetricsQL
{

std::shared_ptr<EvalConfig> EvalConfig::copy() const
{
    auto res = std::make_shared<EvalConfig>(*this);
    /// Do not copy the shared timestamps: they must be generated again for the new time range.
    res->shared_timestamps.reset();
    return res;
}

void EvalConfig::validate() const
{
    if (start > end)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: start cannot exceed end; got {} vs {}", start, end);
    if (step <= 0)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: step must be greater than 0; got {}", step);
}

bool EvalConfig::mayCache() const
{
    if (settings && settings->disable_cache)
        return false;
    if (no_cache)
        return false;
    if (start == end)
    {
        /// There is no need in aligning start and end to step for instant query in order to cache its results.
        return true;
    }
    if (start % step != 0)
        return false;
    if (end % step != 0)
        return false;
    return true;
}

TimestampsPtr EvalConfig::getSharedTimestamps() const
{
    if (!shared_timestamps)
        shared_timestamps = getTimestamps(start, end, step, max_points_per_series);
    return shared_timestamps;
}

}

}
