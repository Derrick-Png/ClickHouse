#pragma once

/// Ported from VictoriaMetrics `app/vmselect/promql/aggr_incremental.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster.
///
/// Incremental calculations for aggregate functions over window functions over a selector, e.g. `sum(rate(x[5m]))`:
/// each input series is folded into its group as soon as its window function is computed, so the input series
/// need not be held in memory.

#include <Storages/TimeSeries/MetricsQL/Aggr.h>
#include <Storages/TimeSeries/MetricsQL/Common.h>


namespace DB::MetricsQL
{

/// `incrementalAggrContext`
struct IncrementalAggrContext
{
    TimeseriesPtr ts;
    std::vector<Float64> values;
};

/// `incrementalAggrFuncCallbacks`. `mergeAggrFunc` isn't ported: VictoriaMetrics keeps one map per worker and merges
/// them; the port uses a single map, which gives the same values and a fixed order.
struct IncrementalAggrFuncCallbacks
{
    void (*update_aggr_func)(IncrementalAggrContext & iac, std::span<const Float64> values);
    void (*finalize_aggr_func)(IncrementalAggrContext & iac, bool use_fma);

    /// Whether to keep the original MetricName for every time series during aggregation.
    bool keep_original = false;
};

/// `incrementalAggrFuncContext`
class IncrementalAggrFuncContext
{
public:
    IncrementalAggrFuncContext(const AggrFuncExpr & ae_, const IncrementalAggrFuncCallbacks & callbacks_) : ae(ae_), callbacks(callbacks_) { }

    /// `updateTimeseries`. Like the Go code, removes the grouping tags from `ts_orig` unless the function keeps the
    /// original names. The series are processed in the order of the calls, so `limit N` keeps the first N groups.
    void updateTimeseries(Timeseries & ts_orig);

    /// `finalizeTimeseries`: the groups in the order they were created. `use_fma` is for `geomean`, which reaches
    /// Go's `math.Exp` (`EvalSettings::exp_with_fma`). Resets the state, so the context can be reused.
    TimeseriesList finalizeTimeseries(bool use_fma);

private:
    const AggrFuncExpr & ae;
    const IncrementalAggrFuncCallbacks & callbacks;
    InsertionOrderedMap<IncrementalAggrContext> m;
};

}
