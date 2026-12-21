/// Ported from VictoriaMetrics `metricsql` v0.87.6 `rollup.go`, `transform.go`, `aggr.go`, `binary_op.go` and `utils.go`
/// (Apache-2.0), github.com/VictoriaMetrics/metricsql.

#include <Parsers/MetricsQL/FunctionNames.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/AST.h>
#include <Parsers/MetricsQL/BinaryOpFuncs.h>

#include <algorithm>
#include <array>


namespace DB
{

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
}

namespace MetricsQL
{

namespace
{

/// Sorted, so a name is found by binary search.
template <size_t N>
bool contains(const std::array<std::string_view, N> & names, std::string_view name)
{
    return std::binary_search(names.begin(), names.end(), name);
}

constexpr auto rollup_funcs = std::to_array<std::string_view>({
    "absent_over_time", "aggr_over_time", "ascent_over_time", "avg_over_time", "changes", "changes_prometheus",
    "count_eq_over_time", "count_gt_over_time", "count_le_over_time", "count_ne_over_time", "count_over_time",
    "count_values_over_time", "decreases_over_time", "default_rollup", "delta", "delta_prometheus", "deriv", "deriv_fast",
    "descent_over_time", "distinct_over_time", "duration_over_time", "first_over_time", "geomean_over_time",
    "histogram_over_time", "hoeffding_bound_lower", "hoeffding_bound_upper", "holt_winters", "idelta", "ideriv", "increase",
    "increase_prometheus", "increase_pure", "increases_over_time", "integrate", "irate", "lag", "last_over_time", "lifetime",
    "mad_over_time", "max_over_time", "median_over_time", "min_over_time", "mode_over_time", "outlier_iqr_over_time",
    "predict_linear", "present_over_time", "quantile_over_time", "quantiles_over_time", "range_over_time", "rate",
    "rate_over_sum", "rate_prometheus", "resets", "rollup", "rollup_candlestick", "rollup_delta", "rollup_deriv",
    "rollup_increase", "rollup_rate", "rollup_scrape_interval", "scrape_interval", "share_eq_over_time",
    "share_gt_over_time", "share_le_over_time", "stale_samples_over_time", "stddev_over_time", "stdvar_over_time",
    "sum2_over_time", "sum_eq_over_time", "sum_gt_over_time", "sum_le_over_time", "sum_over_time", "tfirst_over_time",
    /// `timestamp` must return the timestamp of the last sample in the window, in order to handle offsets and timestamps
    /// unaligned to the step. See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/415
    "timestamp", "timestamp_with_name", "tlast_change_over_time", "tlast_over_time", "tmax_over_time", "tmin_over_time",
    "zscore_over_time",
});

constexpr auto transform_funcs = std::to_array<std::string_view>({
    "", /// the empty name is a synonym for `union`
    "abs", "absent", "acos", "acosh", "asin", "asinh", "atan", "atanh", "bitmap_and", "bitmap_or", "bitmap_xor",
    "buckets_limit", "ceil", "clamp", "clamp_max", "clamp_min", "cos", "cosh", "day_of_month", "day_of_week",
    "day_of_year", "days_in_month", "deg", "drop_common_labels", "drop_empty_series", "end", "exp", "floor",
    "histogram_avg", "histogram_fraction", "histogram_quantile", "histogram_quantiles", "histogram_share",
    "histogram_stddev", "histogram_stdvar", "hour", "interpolate", "keep_last_value", "keep_next_value", "label_copy",
    "label_del", "label_graphite_group", "label_join", "label_keep", "label_lowercase", "label_map", "label_match",
    "label_mismatch", "label_move", "label_replace", "label_set", "label_transform", "label_uppercase", "label_value",
    "labels_equal", "limit_offset", "ln", "log10", "log2", "minute", "month", "now", "pi", "prometheus_buckets", "rad",
    "rand", "rand_exponential", "rand_normal", "range_avg", "range_first", "range_last", "range_linear_regression",
    "range_mad", "range_max", "range_min", "range_normalize", "range_quantile", "range_stddev", "range_stdvar",
    "range_sum", "range_trim_outliers", "range_trim_spikes", "range_trim_zscore", "range_zscore", "remove_resets",
    "round", "running_avg", "running_max", "running_min", "running_sum", "scalar", "sgn", "sin", "sinh",
    "smooth_exponential", "sort", "sort_by_label", "sort_by_label_desc", "sort_by_label_numeric",
    "sort_by_label_numeric_desc", "sort_desc", "sqrt", "start", "step", "tan", "tanh", "time",
    /// `timestamp` is a rollup function. See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/415
    "timezone_offset", "union", "vector", "year",
});

constexpr auto aggr_funcs = std::to_array<std::string_view>({
    "any", "avg", "bottomk", "bottomk_avg", "bottomk_last", "bottomk_max", "bottomk_median", "bottomk_min", "count",
    "count_values", "distinct", "geomean", "group", "histogram", "limitk", "mad", "max", "median", "min", "mode",
    "outliers_iqr", "outliers_mad", "outliersk", "quantile", "quantiles", "share", "stddev", "stdvar", "sum", "sum2",
    "topk", "topk_avg", "topk_last", "topk_max", "topk_median", "topk_min", "zscore",
});

constexpr auto binary_ops = std::to_array<std::string_view>({
    "+", "-", "*", "/", "%", "^",
    /// See https://github.com/prometheus/prometheus/pull/9248
    "atan2",
    /// cmp ops
    "==", "!=", ">", "<", ">=", "<=",
    /// logical set ops
    "and", "or", "unless",
    /// New ops for MetricsQL
    "if", "ifnot", "default",
});

static_assert(std::is_sorted(rollup_funcs.begin(), rollup_funcs.end()));
static_assert(std::is_sorted(transform_funcs.begin(), transform_funcs.end()));
static_assert(std::is_sorted(aggr_funcs.begin(), aggr_funcs.end()));

}


bool isRollupFunc(std::string_view func_name)
{
    return contains(rollup_funcs, GoCompat::toLower(func_name));
}

bool isTransformFunc(std::string_view func_name)
{
    return contains(transform_funcs, GoCompat::toLower(func_name));
}

bool isAggrFunc(std::string_view func_name)
{
    return contains(aggr_funcs, GoCompat::toLower(func_name));
}

bool isSupportedFunction(std::string_view func_name)
{
    String name = GoCompat::toLower(func_name);
    return isRollupFunc(name) || isTransformFunc(name) || isAggrFunc(name);
}

int getRollupArgIdx(const FuncExpr & fe)
{
    String func_name = GoCompat::toLower(fe.name);
    if (!contains(rollup_funcs, func_name))
        return -1;
    if (func_name == "quantile_over_time" || func_name == "aggr_over_time" || func_name == "count_values_over_time"
        || func_name == "hoeffding_bound_lower" || func_name == "hoeffding_bound_upper")
        return 1;
    if (func_name == "quantiles_over_time")
        return static_cast<int>(fe.args.size()) - 1;
    return 0;
}

bool isAggrFuncModifier(std::string_view s)
{
    String l = GoCompat::toLower(s);
    return l == "by" || l == "without";
}

std::span<const std::string_view> binaryOps()
{
    return binary_ops;
}

bool isBinaryOp(std::string_view op)
{
    String l = GoCompat::toLower(op);
    return std::find(binary_ops.begin(), binary_ops.end(), l) != binary_ops.end();
}

bool isBinaryOpCmp(std::string_view op)
{
    return op == "==" || op == "!=" || op == ">" || op == "<" || op == ">=" || op == "<=";
}

bool isBinaryOpLogicalSet(std::string_view op)
{
    String l = GoCompat::toLower(op);
    return l == "and" || l == "or" || l == "unless";
}

bool isSetOperator(std::string_view op)
{
    String l = GoCompat::toLower(op);
    return l == "and" || l == "or" || l == "unless" || l == "if" || l == "ifnot" || l == "default";
}

int binaryOpPriority(std::string_view op)
{
    String l = GoCompat::toLower(op);
    if (l == "default")
        return -1;
    if (l == "if" || l == "ifnot")
        return 0;
    /// See https://prometheus.io/docs/prometheus/latest/querying/operators/#binary-operator-precedence
    if (l == "or")
        return 1;
    if (l == "and" || l == "unless")
        return 2;
    if (l == "==" || l == "!=" || l == "<" || l == ">" || l == "<=" || l == ">=")
        return 3;
    if (l == "+" || l == "-")
        return 4;
    if (l == "*" || l == "/" || l == "%" || l == "atan2")
        return 5;
    if (l == "^")
        return 6;
    return 0;
}

bool isRightAssociativeBinaryOp(std::string_view op)
{
    /// See https://prometheus.io/docs/prometheus/latest/querying/operators/#binary-operator-precedence
    return op == "^";
}

bool isBinaryOpGroupModifier(std::string_view s)
{
    /// See https://prometheus.io/docs/prometheus/latest/querying/operators/#vector-matching
    String l = GoCompat::toLower(s);
    return l == "on" || l == "ignoring";
}

bool isBinaryOpJoinModifier(std::string_view s)
{
    String l = GoCompat::toLower(s);
    return l == "group_left" || l == "group_right";
}

bool isBinaryOpBoolModifier(std::string_view s)
{
    return GoCompat::toLower(s) == "bool";
}

bool isBinaryOpFillModifier(std::string_view s)
{
    String l = GoCompat::toLower(s);
    return l == "fill" || l == "fill_left" || l == "fill_right";
}

bool isPrefixModifier(std::string_view s)
{
    return GoCompat::toLower(s) == "prefix";
}

bool isReservedBinaryOpIdent(std::string_view s)
{
    return isBinaryOpGroupModifier(s) || isBinaryOpJoinModifier(s) || isBinaryOpBoolModifier(s) || isPrefixModifier(s)
        || isBinaryOpFillModifier(s);
}

Float64 binaryOpEvalNumber(std::string_view op_orig, Float64 left, Float64 right, bool is_bool, bool use_fma)
{
    String op = GoCompat::toLower(op_orig);
    if (isBinaryOpCmp(op))
    {
        auto eval_cmp = [&](bool (*cf)(Float64, Float64)) -> Float64
        {
            if (is_bool)
                return cf(left, right) ? 1 : 0;
            if (cf(left, right))
                return left;
            return GoCompat::nan();
        };
        if (op == "==")
            return eval_cmp(binaryop::eq);
        if (op == "!=")
            return eval_cmp(binaryop::neq);
        if (op == ">")
            return eval_cmp(binaryop::gt);
        if (op == "<")
            return eval_cmp(binaryop::lt);
        if (op == ">=")
            return eval_cmp(binaryop::gte);
        return eval_cmp(binaryop::lte);
    }
    if (op == "+")
        return binaryop::plus(left, right);
    if (op == "-")
        return binaryop::minus(left, right);
    if (op == "*")
        return binaryop::mul(left, right);
    if (op == "/")
        return binaryop::div(left, right);
    if (op == "%")
        return binaryop::mod(left, right);
    if (op == "atan2")
        return binaryop::atan2(left, right);
    if (op == "^")
        return binaryop::pow(left, right, use_fma);
    if (op == "and")
        return binaryop::andOp(left, right);
    if (op == "or")
        return binaryop::orOp(left, right);
    if (op == "unless")
        return GoCompat::nan();
    if (op == "default")
        return binaryop::defaultOp(left, right);
    if (op == "if")
        return binaryop::ifOp(left, right);
    if (op == "ifnot")
        return binaryop::ifnot(left, right);
    throw Exception(ErrorCodes::LOGICAL_ERROR, "unexpected non-comparison binaryOp: {}", GoCompat::quote(op));
}

}

}
