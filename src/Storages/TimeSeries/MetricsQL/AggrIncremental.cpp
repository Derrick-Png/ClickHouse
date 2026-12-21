/// Ported from VictoriaMetrics `app/vmselect/promql/aggr_incremental.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster.

#include <Storages/TimeSeries/MetricsQL/AggrIncremental.h>

#include <Parsers/MetricsQL/GoCompat/Math.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/AST.h>

#include <unordered_map>


namespace DB::MetricsQL
{

namespace
{

void finalizeAggrCommon(IncrementalAggrContext & iac, bool /*use_fma*/)
{
    const auto & counts = iac.values;
    auto & dst_values = iac.ts->values;
    for (size_t i = 0; i < counts.size(); ++i)
    {
        if (counts[i] == 0)
            dst_values[i] = nan;
    }
}

void updateAggrSum(IncrementalAggrContext & iac, std::span<const Float64> values)
{
    auto & dst_values = iac.ts->values;
    auto & dst_counts = iac.values;
    for (size_t i = 0; i < values.size(); ++i)
    {
        Float64 v = values[i];
        if (GoCompat::isNaN(v))
            continue;
        if (dst_counts[i] == 0)
        {
            dst_values[i] = v;
            dst_counts[i] = 1;
            continue;
        }
        dst_values[i] += v;
    }
}

void updateAggrMin(IncrementalAggrContext & iac, std::span<const Float64> values)
{
    auto & dst_values = iac.ts->values;
    auto & dst_counts = iac.values;
    for (size_t i = 0; i < values.size(); ++i)
    {
        Float64 v = values[i];
        if (GoCompat::isNaN(v))
            continue;
        if (dst_counts[i] == 0)
        {
            dst_values[i] = v;
            dst_counts[i] = 1;
            continue;
        }
        if (v < dst_values[i])
            dst_values[i] = v;
    }
}

void updateAggrMax(IncrementalAggrContext & iac, std::span<const Float64> values)
{
    auto & dst_values = iac.ts->values;
    auto & dst_counts = iac.values;
    for (size_t i = 0; i < values.size(); ++i)
    {
        Float64 v = values[i];
        if (GoCompat::isNaN(v))
            continue;
        if (dst_counts[i] == 0)
        {
            dst_values[i] = v;
            dst_counts[i] = 1;
            continue;
        }
        if (v > dst_values[i])
            dst_values[i] = v;
    }
}

void updateAggrAvg(IncrementalAggrContext & iac, std::span<const Float64> values)
{
    /// Do not use `Rapid calculation methods` at https://en.wikipedia.org/wiki/Standard_deviation,
    /// since it is slower and has no obvious benefits in increased precision.
    auto & dst_values = iac.ts->values;
    auto & dst_counts = iac.values;
    for (size_t i = 0; i < values.size(); ++i)
    {
        Float64 v = values[i];
        if (GoCompat::isNaN(v))
            continue;
        if (dst_counts[i] == 0)
        {
            dst_values[i] = v;
            dst_counts[i] = 1;
            continue;
        }
        dst_values[i] += v;
        dst_counts[i]++;
    }
}

void finalizeAggrAvg(IncrementalAggrContext & iac, bool /*use_fma*/)
{
    auto & dst_values = iac.ts->values;
    const auto & counts = iac.values;
    for (size_t i = 0; i < counts.size(); ++i)
    {
        if (counts[i] == 0)
        {
            dst_values[i] = nan;
            continue;
        }
        dst_values[i] /= counts[i];
    }
}

void updateAggrCount(IncrementalAggrContext & iac, std::span<const Float64> values)
{
    auto & dst_values = iac.ts->values;
    for (size_t i = 0; i < values.size(); ++i)
    {
        if (GoCompat::isNaN(values[i]))
            continue;
        dst_values[i]++;
    }
}

void finalizeAggrCount(IncrementalAggrContext & iac, bool /*use_fma*/)
{
    for (auto & v : iac.ts->values)
    {
        if (v == 0)
            v = nan;
    }
}

void finalizeAggrGroup(IncrementalAggrContext & iac, bool /*use_fma*/)
{
    for (auto & v : iac.ts->values)
    {
        if (v == 0)
            v = nan;
        else
            v = 1;
    }
}

void updateAggrSum2(IncrementalAggrContext & iac, std::span<const Float64> values)
{
    auto & dst_values = iac.ts->values;
    auto & dst_counts = iac.values;
    for (size_t i = 0; i < values.size(); ++i)
    {
        Float64 v = values[i];
        if (GoCompat::isNaN(v))
            continue;
        if (dst_counts[i] == 0)
        {
            dst_values[i] = v * v;
            dst_counts[i] = 1;
            continue;
        }
        dst_values[i] += v * v;
    }
}

void updateAggrGeomean(IncrementalAggrContext & iac, std::span<const Float64> values)
{
    auto & dst_values = iac.ts->values;
    auto & dst_counts = iac.values;
    for (size_t i = 0; i < values.size(); ++i)
    {
        Float64 v = values[i];
        if (GoCompat::isNaN(v))
            continue;
        if (dst_counts[i] == 0)
        {
            dst_values[i] = v;
            dst_counts[i] = 1;
            continue;
        }
        dst_values[i] *= v;
        dst_counts[i]++;
    }
}

void finalizeAggrGeomean(IncrementalAggrContext & iac, bool use_fma)
{
    auto & dst_values = iac.ts->values;
    const auto & counts = iac.values;
    for (size_t i = 0; i < counts.size(); ++i)
    {
        if (counts[i] == 0)
        {
            dst_values[i] = nan;
            continue;
        }
        dst_values[i] = GoCompat::pow(dst_values[i], 1 / counts[i], use_fma);
    }
}

void updateAggrAny(IncrementalAggrContext & iac, std::span<const Float64> values)
{
    auto & dst_counts = iac.values;
    if (dst_counts.empty() || dst_counts[0] > 0)
        return;
    for (size_t i = 0; i < values.size(); ++i)
        dst_counts[i] = 1;
    iac.ts->values.assign(values.begin(), values.end());
}

const std::unordered_map<std::string_view, IncrementalAggrFuncCallbacks> & incrementalAggrFuncCallbacksMap()
{
    static const std::unordered_map<std::string_view, IncrementalAggrFuncCallbacks> map = {
        {"sum", {updateAggrSum, finalizeAggrCommon}},
        {"min", {updateAggrMin, finalizeAggrCommon}},
        {"max", {updateAggrMax, finalizeAggrCommon}},
        {"avg", {updateAggrAvg, finalizeAggrAvg}},
        {"count", {updateAggrCount, finalizeAggrCount}},
        {"sum2", {updateAggrSum2, finalizeAggrCommon}},
        {"geomean", {updateAggrGeomean, finalizeAggrGeomean}},
        {"any", {updateAggrAny, finalizeAggrCommon, /*keep_original*/ true}},
        {"group", {updateAggrCount, finalizeAggrGroup}},
    };
    return map;
}

}

void IncrementalAggrFuncContext::updateTimeseries(Timeseries & ts_orig)
{
    MetricName name_copy;
    MetricName * mn = &ts_orig.metric_name;
    if (callbacks.keep_original)
    {
        name_copy = ts_orig.metric_name;
        mn = &name_copy;
    }
    removeGroupTags(*mn, ae.modifier);
    String key = marshalMetricNameSorted(*mn);
    IncrementalAggrContext * iac = m.find(key);
    if (!iac)
    {
        if (ae.limit > 0 && m.size() >= static_cast<size_t>(ae.limit))
        {
            /// Skip this time series, since the limit on the number of output time series has been already reached.
            return;
        }
        auto ts_aggr = std::make_shared<Timeseries>();
        ts_aggr->values.assign(ts_orig.values.size(), 0);
        ts_aggr->timestamps = ts_orig.timestamps;
        /// With `keep_original` the group key comes from the copy, while the output keeps the original name.
        ts_aggr->metric_name = ts_orig.metric_name;
        iac = &m[key];
        iac->ts = std::move(ts_aggr);
        iac->values.assign(ts_orig.values.size(), 0);
    }
    callbacks.update_aggr_func(*iac, ts_orig.values);
}

TimeseriesList IncrementalAggrFuncContext::finalizeTimeseries(bool use_fma)
{
    TimeseriesList tss;
    tss.reserve(m.size());
    for (auto & [_, iac] : m)
    {
        callbacks.finalize_aggr_func(iac, use_fma);
        tss.push_back(iac.ts);
    }
    /// Reset the state, so it could be reused.
    m.clear();
    return tss;
}

const IncrementalAggrFuncCallbacks * getIncrementalAggrFuncCallbacks(std::string_view name)
{
    const auto & map = incrementalAggrFuncCallbacksMap();
    auto it = map.find(GoCompat::toLower(name));
    return it == map.end() ? nullptr : &it->second;
}

std::unique_ptr<IncrementalAggrFuncContext> newIncrementalAggrFuncContext(const AggrFuncExpr & ae, const IncrementalAggrFuncCallbacks & callbacks)
{
    return std::make_unique<IncrementalAggrFuncContext>(ae, callbacks);
}

}
