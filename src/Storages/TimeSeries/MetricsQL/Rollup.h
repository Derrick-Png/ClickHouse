#pragma once

/// Ported from VictoriaMetrics `app/vmselect/promql/rollup.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster (no 1.148.x fix changes this file).
///
/// The declarations shared with the other files of the evaluator are in `Common.h`; this header adds the window
/// functions themselves and the helpers which only `rollup.go` and its tests use.

#include <Storages/TimeSeries/MetricsQL/Common.h>

#include <optional>


namespace DB::MetricsQL
{

/// `rollupFuncsRemoveCounterResets`
bool rollupFuncRemovesCounterResets(std::string_view func_name);

/// `rollupAggrFuncs`: the window functions `aggr_over_time` accepts; `std::nullopt` for other names.
/// `use_fma` is for `geomean_over_time`, which reaches Go's `math.Exp`.
std::optional<RollupFunc> getRollupAggrFunc(std::string_view name, bool use_fma);

/// `removeCounterResets`
void removeCounterResets(std::span<Float64> values, std::span<const Int64> timestamps, Int64 max_staleness_interval);
/// `deltaValues`
void deltaValues(std::span<Float64> values);
/// `derivValues`
void derivValues(std::span<Float64> values, std::span<const Int64> timestamps);

/// `getScrapeInterval`
Int64 getScrapeInterval(std::span<const Int64> timestamps, Int64 default_interval);
/// `getMaxPrevInterval`
Int64 getMaxPrevInterval(Int64 scrape_interval);

Float64 rollupAvg(RollupFuncArg & rfa);
Float64 rollupClose(RollupFuncArg & rfa);
Float64 rollupGeomean(RollupFuncArg & rfa, bool use_fma);
Float64 rollupHigh(RollupFuncArg & rfa);
Float64 rollupLow(RollupFuncArg & rfa);
Float64 rollupMax(RollupFuncArg & rfa);
Float64 rollupMin(RollupFuncArg & rfa);
Float64 rollupOpen(RollupFuncArg & rfa);
Float64 rollupResets(RollupFuncArg & rfa);
/// `rollupDecreases` and `rollupLast` are aliases in Go.
inline Float64 rollupDecreases(RollupFuncArg & rfa) { return rollupResets(rfa); }
inline Float64 rollupLast(RollupFuncArg & rfa) { return rollupDefault(rfa); }

}
