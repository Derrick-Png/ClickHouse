#pragma once

/// The interface between the files of the evaluator: the package-level identifiers of VictoriaMetrics'
/// `app/vmselect/promql` package that are used outside the Go file defining them (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.x fixes.
///
/// Translation rules, applied everywhere in the evaluator:
/// - Go names are kept (`rollupRate` stays `rollupRate`; struct fields become snake_case). Go's `int` is `Int64` (64-bit on amd64).
/// - `[]*timeseries` is `TimeseriesList`, `[][]*timeseries` is `std::vector<TimeseriesList>`.
/// - A `[]float64` / `[]int64` parameter is `std::span<const Float64>` / `std::span<const Int64>`, or `std::span<Float64>`
///   when the Go function modifies the elements; a returned slice is a `std::vector`.
/// - `(T, error)` returns `T` and throws `DB::Exception` instead of returning an error.
/// - `*metricsql.X` parameters are `const X &` (or `X &` when modified); struct fields holding them are `const X *`.
/// - Go globals set from flags are read from `EvalConfig::settings`; functions that need them take the `EvalConfig`
///   or the `EvalSettings`.

#include <Parsers/MetricsQL/GoCompat/Math.h>
#include <Storages/TimeSeries/MetricsQL/EvalConfig.h>
#include <Storages/TimeSeries/MetricsQL/Timeseries.h>

#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <span>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>


namespace DB::MetricsQL
{

/// The AST (`src/Parsers/MetricsQL/AST.h`).
class Expr;
struct FuncExpr;
struct AggrFuncExpr;
struct BinaryOpExpr;
struct RollupExpr;
struct MetricExpr;
struct ModifierExpr;
struct LabelFilter;
using ExprPtr = std::shared_ptr<Expr>;

/// `math.NaN()`, with Go's bits.
inline const Float64 nan = GoCompat::nan();
inline const Float64 inf = std::numeric_limits<Float64>::infinity();


/// ---- eval.go (owner: `Eval.cpp`) ----

/// `evalExpr`
TimeseriesList evalExpr(const EvalConfig & ec, const ExprPtr & e);
/// `evalNumber`
TimeseriesList evalNumber(const EvalConfig & ec, Float64 n);
/// `evalTime`
TimeseriesList evalTime(const EvalConfig & ec);
/// `getTimestamps`, with its checks.
TimestampsPtr getTimestamps(Int64 start, Int64 end, Int64 step, Int64 max_points_per_series);
/// `ValidateMaxPointsPerSeries`
void validateMaxPointsPerSeries(Int64 start, Int64 end, Int64 step, Int64 max_points);
/// `AdjustStartEnd`
std::pair<Int64, Int64> adjustStartEnd(Int64 start, Int64 end, Int64 step, const EvalSettings & settings);


/// ---- exec.go (owner: `Exec.cpp`) ----

/// `removeEmptySeries`
TimeseriesList removeEmptySeries(TimeseriesList tss);
/// `sortSeriesByMetricName`
void sortSeriesByMetricName(TimeseriesList & tss);


/// ---- timeseries.go (owner: `Timeseries.cpp`) ----

/// `marshalMetricNameSorted`: a key identifying `mn` with its tags sorted by key. Sorts the tags of `mn`.
String marshalMetricNameSorted(MetricName & mn);
/// `marshalMetricTagsSorted`: the same, without the metric group.
String marshalMetricTagsSorted(MetricName & mn);
/// `stringMetricName`
String stringMetricName(MetricName & mn);
/// `stringMetricTags`
String stringMetricTags(MetricName & mn);


/// ---- rollup.go (owner: `Rollup.cpp`) ----

struct TimeseriesMap;

/// `rollupFuncArg`
struct RollupFuncArg
{
    Float64 prev_value = 0;
    Int64 prev_timestamp = 0;
    std::span<const Float64> values;
    std::span<const Int64> timestamps;
    Float64 real_prev_value = 0;
    Float64 real_next_value = 0;
    Int64 curr_timestamp = 0;
    int idx = 0;
    Int64 window = 0;
    TimeseriesMap * tsm = nullptr;
};

/// `rollupFunc`
using RollupFunc = std::function<Float64(RollupFuncArg & rfa)>;

/// An argument of a window function: an evaluated argument, or the window expression itself (`any` in Go).
using RollupArg = std::variant<TimeseriesList, std::shared_ptr<RollupExpr>>;

/// `newRollupFunc`
using NewRollupFunc = std::function<RollupFunc(const std::vector<RollupArg> & args, const EvalConfig & ec)>;

/// `rollupConfig`
struct RollupConfig
{
    String tag_value;
    RollupFunc func;
    Int64 start = 0;
    Int64 end = 0;
    Int64 step = 0;
    Int64 window = 0;
    Int64 max_points_per_series = 0;
    bool may_adjust_window = false;
    TimestampsPtr timestamps;
    Int64 lookback_delta = 0;
    bool is_default_rollup = false;
    int samples_scanned_per_call = 0;

    /// Settings the Go code reads from globals (`-search.minStalenessInterval` etc.).
    std::shared_ptr<const EvalSettings> settings;

    /// `Do`: appends the rollup values for `timestamps` to `dst_values`; returns the number of samples scanned.
    UInt64 doRollup(std::vector<Float64> & dst_values, std::span<const Float64> values, std::span<const Int64> timestamps) const;
    /// `DoTimeseriesMap`
    UInt64 doTimeseriesMap(TimeseriesMap & tsm, std::span<const Float64> values, std::span<const Int64> timestamps) const;
};

using RollupConfigPtr = std::shared_ptr<RollupConfig>;

/// `timeseriesMap`: the series of a function returning several series per input series. The map keeps insertion order,
/// so the output order is fixed (VictoriaMetrics iterates a Go map here, so its order is random).
struct TimeseriesMap
{
    TimeseriesPtr origin;
    std::vector<std::pair<String, TimeseriesPtr>> m;
    std::unordered_map<String, size_t> index;
    /// State of `histogram_over_time` (`metrics.Histogram`), owned by `Rollup.cpp`.
    std::shared_ptr<void> histogram;

    void appendTimeseriesTo(TimeseriesList & dst) const;
    Timeseries & getOrCreateTimeseries(std::string_view label_name, std::string_view label_value);
};

/// `newTimeseriesMap`: nullptr for functions returning one series per input series.
std::unique_ptr<TimeseriesMap>
newTimeseriesMap(std::string_view func_name, bool keep_metric_names, const TimestampsPtr & shared_timestamps, const MetricName & mn_src);

/// `getRollupFunc`: nullptr if `func_name` isn't a window function. Case-insensitive.
const NewRollupFunc * getRollupFunc(std::string_view func_name);

/// The result of `getRollupConfigs`: `preFunc` and the configs.
struct RollupConfigs
{
    std::function<void(std::span<Float64> values, std::span<const Int64> timestamps)> pre_func;
    std::vector<RollupConfigPtr> rcs;
};

/// `getRollupConfigs`
RollupConfigs getRollupConfigs(
    std::string_view func_name,
    const RollupFunc & rf,
    const Expr & expr,
    Int64 start,
    Int64 end,
    Int64 step,
    Int64 max_points_per_series,
    Int64 window,
    Int64 lookback_delta,
    const TimestampsPtr & shared_timestamps,
    const EvalConfig & ec);

/// `rollupDefault`
Float64 rollupDefault(RollupFuncArg & rfa);
/// `rollupFuncsKeepMetricName`
bool rollupFuncKeepsMetricName(std::string_view func_name);
/// `needSilenceIntervalForRollupFunc`
bool needSilenceIntervalForRollupFunc(std::string_view func_name);

/// `getScalar`
std::vector<Float64> getScalar(const RollupArg & arg, int arg_num);
std::vector<Float64> getScalar(const TimeseriesList & arg, int arg_num);
/// `getIntNumber`: Go's `int` is 64-bit on amd64.
Int64 getIntNumber(const RollupArg & arg, int arg_num);
Int64 getIntNumber(const TimeseriesList & arg, int arg_num);
/// `getString`
String getString(const TimeseriesList & tss, int arg_num);

Float64 stddev(std::span<const Float64> values);
Float64 stdvar(std::span<const Float64> values);
Float64 mad(std::span<const Float64> values);
/// `linearRegression`: returns (v, k).
std::pair<Float64, Float64> linearRegression(std::span<const Float64> values, std::span<const Int64> timestamps, Int64 intercept_time);


/// ---- transform.go (owner: `Transform.cpp`) ----

/// `transformFuncArg`
struct TransformFuncArg
{
    const EvalConfig * ec = nullptr;
    const FuncExpr * fe = nullptr;
    std::vector<TimeseriesList> args;
};

/// `transformFunc`
using TransformFunc = std::function<TimeseriesList(TransformFuncArg & tfa)>;

/// `getTransformFunc`: nullptr if unknown. Case-insensitive.
const TransformFunc * getTransformFunc(std::string_view name);
/// `getAbsentTimeseries`
TimeseriesList getAbsentTimeseries(const EvalConfig & ec, const Expr & arg);
/// `copyTimeseriesMetricNames`
TimeseriesList copyTimeseriesMetricNames(const TimeseriesList & tss, bool make_copy);
/// `expectTransformArgsNum`
void expectTransformArgsNum(const std::vector<TimeseriesList> & args, size_t expected_num);
/// `skipTrailingNaNs`
std::span<const Float64> skipTrailingNaNs(std::span<const Float64> values);
/// `vmrangeBucketsToLE`
TimeseriesList vmrangeBucketsToLE(TimeseriesList tss);


/// ---- aggr.go (owner: `Aggr.cpp`) ----

/// `aggrFuncArg`
struct AggrFuncArg
{
    std::vector<TimeseriesList> args;
    const AggrFuncExpr * ae = nullptr;
    const EvalConfig * ec = nullptr;
};

/// `aggrFunc`
using AggrFunc = std::function<TimeseriesList(AggrFuncArg & afa)>;

/// `getAggrFunc`: nullptr if unknown. Case-insensitive.
const AggrFunc * getAggrFunc(std::string_view name);

/// `floatToIntBounded`: Go's `int` is 64-bit on amd64.
Int64 floatToIntBounded(Float64 f);
Float64 lastValue(std::span<const Float64> values);
Float64 maxValue(std::span<const Float64> values);
Float64 minValue(std::span<const Float64> values);
/// `modeNoNaNs`: sorts `a` in place, as the Go code does.
Float64 modeNoNaNs(Float64 prev_value, std::span<Float64> a);
Float64 quantile(Float64 phi, std::span<const Float64> origin_values);
Float64 quantileSorted(Float64 phi, std::span<const Float64> values);
std::vector<Float64> quantiles(std::span<const Float64> phis, std::span<const Float64> origin_values);
inline const std::vector<Float64> iqr_phis = {0.25, 0.75};
/// `removeGroupTags`
void removeGroupTags(MetricName & metric_name, const ModifierExpr & modifier);


/// ---- aggr_incremental.go (owner: `AggrIncremental.cpp`) ----

struct IncrementalAggrFuncCallbacks;
class IncrementalAggrFuncContext;

/// `getIncrementalAggrFuncCallbacks`: nullptr if `name` has no incremental implementation. Case-insensitive.
const IncrementalAggrFuncCallbacks * getIncrementalAggrFuncCallbacks(std::string_view name);
/// `newIncrementalAggrFuncContext`
std::unique_ptr<IncrementalAggrFuncContext> newIncrementalAggrFuncContext(const AggrFuncExpr & ae, const IncrementalAggrFuncCallbacks & callbacks);


/// ---- binary_op.go (owner: `BinaryOp.cpp`) ----

/// `binaryOpFuncArg`
struct BinaryOpFuncArg
{
    const BinaryOpExpr * be = nullptr;
    TimeseriesList left;
    TimeseriesList right;
};

/// `binaryOpFunc`
using BinaryOpFunc = std::function<TimeseriesList(BinaryOpFuncArg & bfa)>;

/// `getBinaryOpFunc`: nullptr if unknown. Case-insensitive.
const BinaryOpFunc * getBinaryOpFunc(std::string_view op);
/// `isScalar`
bool isScalar(const TimeseriesList & arg);
/// `mergeNonOverlappingTimeseries`
bool mergeNonOverlappingTimeseries(Timeseries & dst, const Timeseries & src);

}
