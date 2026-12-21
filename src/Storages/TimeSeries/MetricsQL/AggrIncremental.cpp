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


const std::unordered_map<std::string_view, IncrementalAggrFuncCallbacks> & incrementalAggrFuncCallbacksMap()
{
    static const std::unordered_map<std::string_view, IncrementalAggrFuncCallbacks> map = {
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
