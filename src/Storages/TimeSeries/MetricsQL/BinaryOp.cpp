/// Ported from VictoriaMetrics `app/vmselect/promql/binary_op.go` and `github.com/VictoriaMetrics/metricsql/binaryop`
/// (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.1 comparison fix (#11100),
/// metricsql v0.87.6.

#include <Storages/TimeSeries/MetricsQL/BinaryOp.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/GoCompat/Math.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/AST.h>
#include <Parsers/MetricsQL/FunctionNames.h>
#include <Storages/TimeSeries/MetricsQL/Aggr.h>

#include <algorithm>
#include <unordered_map>


namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int LOGICAL_ERROR;
}

namespace MetricsQL
{

namespace
{

using SeriesMap = InsertionOrderedMap<TimeseriesList>;

/// `github.com/VictoriaMetrics/metricsql/binaryop`.
namespace binaryop
{

bool eq(Float64 left, Float64 right)
{
    /// Special handling for nan == nan.
    if (GoCompat::isNaN(left))
        return GoCompat::isNaN(right);
    return left == right;
}

bool neq(Float64 left, Float64 right)
{
    /// Special handling for comparison with nan.
    if (GoCompat::isNaN(left))
        return !GoCompat::isNaN(right);
    if (GoCompat::isNaN(right))
        return true;
    return left != right;
}

bool gt(Float64 left, Float64 right) { return left > right; }
bool lt(Float64 left, Float64 right) { return left < right; }
bool gte(Float64 left, Float64 right) { return left >= right; }
bool lte(Float64 left, Float64 right) { return left <= right; }

Float64 plus(Float64 left, Float64 right) { return left + right; }
Float64 minus(Float64 left, Float64 right) { return left - right; }
Float64 mul(Float64 left, Float64 right) { return left * right; }
Float64 div(Float64 left, Float64 right) { return left / right; }
Float64 mod(Float64 left, Float64 right) { return GoCompat::mod(left, right); }

Float64 pow(Float64 left, Float64 right, bool use_fma)
{
    /// Special case for NaN^any.
    if (GoCompat::isNaN(left))
        return nan;
    return GoCompat::pow(left, right, use_fma);
}

Float64 atan2(Float64 left, Float64 right) { return GoCompat::atan2(left, right); }

}

template <typename T>
const T * asExpr(const ExprPtr & e)
{
    return e ? e->as<T>() : nullptr;
}

bool isUnionFunc(const ExprPtr & e)
{
    const auto * fe = asExpr<FuncExpr>(e);
    return fe && (fe->name.empty() || GoCompat::equalFold(fe->name, "union"));
}

bool containsValueAt(const TimeseriesList & tss, Float64 v, size_t idx)
{
    for (const auto & ts : tss)
    {
        if (ts->values[idx] == v)
            return true;
    }
    return false;
}

TimeseriesList binaryOpEqOrNeqUnion(BinaryOpFuncArg & bfa, bool is_eq)
{
    /// Special case for `q == (1,2,3)` and `q != (1,2,3)`.
    TimeseriesList * left = &bfa.left;
    TimeseriesList * right = &bfa.right;
    if (isUnionFunc(bfa.be->left))
        std::swap(left, right);
    if (left->empty())
        return {};
    if (right->empty())
    {
        if (is_eq)
            return {};
        return *left;
    }
    for (const auto & ts_left : *left)
    {
        auto & values = ts_left->values;
        for (size_t j = 0; j < values.size(); ++j)
        {
            if (containsValueAt(*right, values[j], j) == is_eq)
                continue;
            values[j] = nan;
        }
    }
    /// Do not remove time series containing only NaNs, since then the `(foo op bar) default N`
    /// won't work as expected if `(foo op bar)` results to NaN series.
    return *left;
}

/// `isScalarLikeExpr`: whether `e` always evaluates to a scalar value.
bool isScalarLikeExpr(const ExprPtr & e)
{
    if (asExpr<NumberExpr>(e) || asExpr<DurationExpr>(e))
        return true;
    if (const auto * be = asExpr<BinaryOpExpr>(e))
        return isScalarLikeExpr(be->left) && isScalarLikeExpr(be->right);
    if (const auto * fe = asExpr<FuncExpr>(e))
    {
        String name = GoCompat::toLower(fe->name);
        return name == "now" || name == "pi" || name == "scalar" || name == "start" || name == "end" || name == "step"
            || name == "time" || name == "timezone_offset";
    }
    return false;
}

/// `isVectorComparisonExpr`: whether `e` is a comparison operation with at least one non-scalar operand.
bool isVectorComparisonExpr(ExprPtr e)
{
    if (const auto * re = asExpr<RollupExpr>(e); re && !re->window)
    {
        /// Unwrap `(...) offset <d>` and `(...) @ <t>`, which do not change the shape of the result. Subqueries are
        /// left as is, since rollup functions skip NaN values on their own.
        e = re->expr;
    }
    const auto * be = asExpr<BinaryOpExpr>(e);
    if (!be || !isBinaryOpCmp(be->op))
        return false;
    return !isScalarLikeExpr(be->left) || !isScalarLikeExpr(be->right);
}

void resetMetricGroupIfRequired(const BinaryOpExpr & be, Timeseries & ts)
{
    if (isBinaryOpCmp(be.op) && !be.bool_modifier)
    {
        /// Do not reset MetricGroup for non-boolean `compare` binary ops like Prometheus does.
        return;
    }
    if (be.keep_metric_names)
    {
        /// Do not reset MetricGroup if it is explicitly requested via `a op b keep_metric_names`.
        return;
    }
    ts.metric_name.resetMetricGroup();
}

String modifierToString(const ModifierExpr & me)
{
    String res;
    me.appendString(res);
    return res;
}

/// `createTimeseriesMapByTagSet`
std::pair<SeriesMap, SeriesMap> createTimeseriesMapByTagSet(const BinaryOpExpr & be, const TimeseriesList & left, const TimeseriesList & right)
{
    const auto & group_tags = be.group_modifier.args;
    String group_op = GoCompat::toLower(be.group_modifier.op);
    if (group_op.empty())
        group_op = "ignoring";
    auto get_tags_map = [&](const TimeseriesList & arg)
    {
        SeriesMap m;
        MetricName mn;
        for (const auto & ts : arg)
        {
            mn = ts->metric_name;
            if (!be.keep_metric_names)
                mn.resetMetricGroup();
            if (group_op == "on")
                mn.removeTagsOn(group_tags);
            else if (group_op == "ignoring")
                mn.removeTagsIgnoring(group_tags);
            else
                throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: unexpected binary op modifier {}", group_op);
            m[marshalMetricNameSorted(mn)].push_back(ts);
        }
        return m;
    };
    SeriesMap m_left = get_tags_map(left);
    SeriesMap m_right = get_tags_map(right);
    return {std::move(m_left), std::move(m_right)};
}

/// `newFillTimeseries`: a time series filled with NaN values for the fill_left()/fill_right()/fill() modifiers.
/// These NaN values will be replaced later with the fill value if needed.
TimeseriesPtr newFillTimeseries(const BinaryOpExpr & be, const Timeseries & src)
{
    auto ts = copyTimeseriesShallowTimestamps(src);
    if (!be.keep_metric_names)
        ts->metric_name.resetMetricGroup();
    const auto & group_tags = be.group_modifier.args;
    if (GoCompat::toLower(be.group_modifier.op) == "on")
        ts->metric_name.removeTagsOn(group_tags);
    else
        ts->metric_name.removeTagsIgnoring(group_tags);
    for (auto & v : ts->values)
        v = GoCompat::nan();
    return ts;
}

void ensureSingleTimeseries(std::string_view side, const BinaryOpExpr & be, TimeseriesList & tss)
{
    if (tss.empty())
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: tss must contain at least one value");
    while (tss.size() > 1)
    {
        if (!mergeNonOverlappingTimeseries(*tss[0], *tss.back()))
            throw Exception(
                ErrorCodes::BAD_ARGUMENTS,
                "duplicate time series on the {} side of {} {}: {} and {}",
                side,
                be.op,
                modifierToString(be.group_modifier),
                stringMetricTags(tss[0]->metric_name),
                stringMetricTags(tss.back()->metric_name));
        tss.pop_back();
    }
}

void groupJoin(
    std::string_view single_timeseries_side,
    const BinaryOpExpr & be,
    TimeseriesList & rvs_left,
    TimeseriesList & rvs_right,
    const TimeseriesList & tss_left,
    const TimeseriesList & tss_right)
{
    const auto & join_tags = be.join_modifier.args;
    std::vector<String> skip_tags;
    if (GoCompat::equalFold(be.group_modifier.op, "on"))
        skip_tags = be.group_modifier.args;
    String join_prefix;
    if (be.join_modifier_prefix)
        join_prefix = be.join_modifier_prefix->s;

    struct TsPair
    {
        TimeseriesPtr left;
        TimeseriesPtr right;
    };
    /// VictoriaMetrics iterates a Go map here; insertion order keeps the output order fixed.
    InsertionOrderedMap<TsPair> m;
    for (const auto & ts_left : tss_left)
    {
        resetMetricGroupIfRequired(be, *ts_left);
        if (tss_right.size() == 1)
        {
            /// Easy case - right part contains only a single matching time series.
            ts_left->metric_name.setTags(join_tags, join_prefix, skip_tags, tss_right[0]->metric_name);
            rvs_left.push_back(ts_left);
            rvs_right.push_back(tss_right[0]);
            continue;
        }

        /// Hard case - right part contains multiple matching time series.
        /// Verify it doesn't result in duplicate MetricName values after adding missing tags.
        m.clear();
        for (const auto & ts_right : tss_right)
        {
            auto ts_copy = copyTimeseriesShallowTimestamps(*ts_left);
            ts_copy->metric_name.setTags(join_tags, join_prefix, skip_tags, ts_right->metric_name);
            String key = marshalMetricNameSorted(ts_copy->metric_name);
            TsPair * pair = m.find(key);
            if (!pair)
            {
                m[key] = TsPair{ts_copy, ts_right};
                continue;
            }
            /// Try merging pair.right with tsRight if they don't overlap.
            auto tmp = copyTimeseriesShallowTimestamps(*pair->right);
            if (!mergeNonOverlappingTimeseries(*tmp, *ts_right))
                throw Exception(
                    ErrorCodes::BAD_ARGUMENTS,
                    "duplicate time series on the {} side of `{} {} {}`: {} and {}",
                    single_timeseries_side,
                    be.op,
                    modifierToString(be.group_modifier),
                    modifierToString(be.join_modifier),
                    stringMetricTags(tmp->metric_name),
                    stringMetricTags(ts_right->metric_name));
            pair->right = tmp;
        }
        for (auto & [_, pair] : m)
        {
            rvs_left.push_back(pair.left);
            rvs_right.push_back(pair.right);
        }
    }
}

struct AdjustedTags
{
    TimeseriesList left;
    TimeseriesList right;
    TimeseriesList dst;
};

AdjustedTags adjustBinaryOpTags(const BinaryOpExpr & be, const TimeseriesList & left, const TimeseriesList & right)
{
    if (be.group_modifier.op.empty() && be.join_modifier.op.empty())
    {
        if (isScalar(left))
        {
            /// Fast path: `scalar op vector`
            TimeseriesList rvs_left(right.size());
            const auto & ts_left = left[0];
            for (size_t i = 0; i < right.size(); ++i)
            {
                resetMetricGroupIfRequired(be, *right[i]);
                rvs_left[i] = ts_left;
            }
            return {std::move(rvs_left), right, right};
        }
        if (isScalar(right))
        {
            /// Fast path: `vector op scalar`
            TimeseriesList rvs_right(left.size());
            const auto & ts_right = right[0];
            for (size_t i = 0; i < left.size(); ++i)
            {
                resetMetricGroupIfRequired(be, *left[i]);
                rvs_right[i] = ts_right;
            }
            return {left, std::move(rvs_right), left};
        }
    }

    /// Slow path: `vector op vector` or `a op {on|ignoring} {group_left|group_right} {fill|fill_left|fill_right} b`
    TimeseriesList rvs_left;
    TimeseriesList rvs_right;
    auto [m_left, m_right] = createTimeseriesMapByTagSet(be, left, right);
    String join_op = GoCompat::toLower(be.join_modifier.op);
    String group_op = GoCompat::toLower(be.group_modifier.op);
    if (group_op.empty())
        group_op = "ignoring";
    std::vector<String> group_tags = be.group_modifier.args;
    if (be.keep_metric_names && group_op == "on")
    {
        /// Add __name__ to groupTags if metric name must be preserved.
        group_tags.push_back("__name__");
    }
    /// Add missing keys from mRight to mLeft when fill_left()/fill() modifier is used.
    if (be.fill_left)
    {
        for (auto & [k, _] : m_right)
        {
            if (!m_left.contains(k))
                m_left[k];
        }
    }
    for (auto & [k, tss_left_ref] : m_left)
    {
        TimeseriesList tss_left = tss_left_ref;
        TimeseriesList tss_right;
        if (const auto * found = m_right.find(k))
            tss_right = *found;
        if (tss_left.empty())
        {
            if (!be.fill_left)
                throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: unexpected empty tssLeft when FillLeft is nil");
            tss_left = {newFillTimeseries(be, *tss_right[0])};
        }
        if (tss_right.empty())
        {
            if (!be.fill_right)
                continue;
            tss_right = {newFillTimeseries(be, *tss_left[0])};
        }
        if (join_op == "group_left")
        {
            groupJoin("right", be, rvs_left, rvs_right, tss_left, tss_right);
        }
        else if (join_op == "group_right")
        {
            groupJoin("left", be, rvs_right, rvs_left, tss_right, tss_left);
        }
        else if (join_op.empty())
        {
            ensureSingleTimeseries("left", be, tss_left);
            ensureSingleTimeseries("right", be, tss_right);
            const auto & ts_left = tss_left[0];
            resetMetricGroupIfRequired(be, *ts_left);
            if (group_op == "on")
                ts_left->metric_name.removeTagsOn(group_tags);
            else if (group_op == "ignoring")
                ts_left->metric_name.removeTagsIgnoring(group_tags);
            else
                throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: unexpected binary op modifier {}", group_op);
            rvs_left.push_back(ts_left);
            rvs_right.push_back(tss_right[0]);
        }
        else
        {
            throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: unexpected join modifier {}", join_op);
        }
    }
    TimeseriesList dst = join_op == "group_right" ? rvs_right : rvs_left;
    return {std::move(rvs_left), std::move(rvs_right), std::move(dst)};
}

using BinaryFunc = std::function<Float64(Float64 left, Float64 right, bool is_bool)>;

BinaryOpFunc newBinaryOpFunc(BinaryFunc bf)
{
    return [bf](BinaryOpFuncArg & bfa) -> TimeseriesList
    {
        TimeseriesList left = bfa.left;
        TimeseriesList right = bfa.right;
        const BinaryOpExpr & be = *bfa.be;
        bool is_cmp_op = isBinaryOpCmp(be.op);
        if (!is_cmp_op)
        {
            /// Do not remove empty series for comparison operations, since NaN can be an
            /// explicitly present sample value. In particular, `value != NaN` is true.
            left = removeEmptySeries(std::move(left));
            right = removeEmptySeries(std::move(right));
        }
        if (left.empty() && right.empty())
            return {};
        if (left.empty() && !be.fill_left)
            return {};
        if (right.empty() && !be.fill_right)
            return {};
        auto adjusted = adjustBinaryOpTags(be, left, right);
        if (adjusted.left.size() != adjusted.right.size() || adjusted.left.size() != adjusted.dst.size())
            throw Exception(
                ErrorCodes::LOGICAL_ERROR,
                "BUG: len(left) must match len(right) and len(dst); got {} vs {} vs {}",
                adjusted.left.size(),
                adjusted.right.size(),
                adjusted.dst.size());
        bool is_bool = be.bool_modifier;
        const auto & fill_left = be.fill_left;
        const auto & fill_right = be.fill_right;
        /// A NaN produced by a vector comparison denotes a filtered-out sample rather
        /// than an explicitly present NaN value. Drop it when this result is used as
        /// the right-hand side of another comparison.
        bool drop_nan_right = is_cmp_op && isVectorComparisonExpr(be.right);
        for (size_t i = 0; i < adjusted.left.size(); ++i)
        {
            /// `left`, `right` and `dst` may be the same series: read both operands before writing the result.
            const auto & left_values = adjusted.left[i]->values;
            const auto & right_values = adjusted.right[i]->values;
            auto & dst_values = adjusted.dst[i]->values;
            if (left_values.size() != right_values.size() || left_values.size() != dst_values.size())
                throw Exception(
                    ErrorCodes::LOGICAL_ERROR,
                    "BUG: len(leftValues) must match len(rightValues) and len(dstValues); got {} vs {} vs {}",
                    left_values.size(),
                    right_values.size(),
                    dst_values.size());
            for (size_t j = 0; j < left_values.size(); ++j)
            {
                Float64 a = left_values[j];
                Float64 b = right_values[j];
                bool left_is_nan = GoCompat::isNaN(a);
                bool right_is_nan = GoCompat::isNaN(b);
                /// Both sides are NaN.
                if (left_is_nan && right_is_nan)
                {
                    dst_values[j] = bf(a, b, is_bool);
                    continue;
                }
                if (drop_nan_right && right_is_nan && !fill_right)
                {
                    dst_values[j] = nan;
                    continue;
                }
                /// Apply the fill value when either the left or right side is NaN, but not both.
                if (left_is_nan && fill_left)
                    a = fill_left->n;
                if (right_is_nan && fill_right)
                    b = fill_right->n;
                dst_values[j] = bf(a, b, is_bool);
            }
        }
        /// Do not remove time series containing only NaNs, since then the `(foo op bar) default N`
        /// won't work as expected if `(foo op bar)` results to NaN series.
        return adjusted.dst;
    };
}

BinaryOpFunc newBinaryOpCmpFunc(bool (*cf)(Float64, Float64))
{
    return newBinaryOpFunc(
        [cf](Float64 left, Float64 right, bool is_bool) -> Float64
        {
            if (!is_bool)
            {
                if (cf(left, right))
                    return left;
                return nan;
            }
            if (GoCompat::isNaN(left))
                return nan;
            if (cf(left, right))
                return 1;
            return 0;
        });
}

BinaryOpFunc newBinaryOpArithFunc(std::function<Float64(Float64, Float64)> af)
{
    return newBinaryOpFunc([af](Float64 left, Float64 right, bool) { return af(left, right); });
}

/// `seriesByKey`
const TimeseriesList * seriesByKey(SeriesMap & m, const String & key)
{
    if (const auto * tss = m.find(key))
        return tss;
    if (m.size() != 1)
        return nullptr;
    auto & tss = m.begin()->second;
    if (isScalar(tss))
        return &tss;
    return nullptr;
}

TimeseriesList addRightNaNsToLeft(TimeseriesList tss_left, const TimeseriesList & tss_right)
{
    for (const auto & ts_left : tss_left)
    {
        auto & values_left = ts_left->values;
        for (size_t i = 0; i < values_left.size(); ++i)
        {
            bool has_value = false;
            for (const auto & ts_right : tss_right)
            {
                if (!GoCompat::isNaN(ts_right->values[i]))
                {
                    has_value = true;
                    break;
                }
            }
            if (!has_value)
                values_left[i] = nan;
        }
    }
    return removeEmptySeries(std::move(tss_left));
}

TimeseriesList addLeftNaNsIfNoRightNaNs(TimeseriesList tss_left, const TimeseriesList & tss_right)
{
    for (const auto & ts_left : tss_left)
    {
        auto & values_left = ts_left->values;
        for (size_t i = 0; i < values_left.size(); ++i)
        {
            for (const auto & ts_right : tss_right)
            {
                if (!GoCompat::isNaN(ts_right->values[i]))
                {
                    values_left[i] = nan;
                    break;
                }
            }
        }
    }
    return removeEmptySeries(std::move(tss_left));
}

void append(TimeseriesList & dst, const TimeseriesList & src)
{
    dst.insert(dst.end(), src.begin(), src.end());
}

TimeseriesList binaryOpIf(BinaryOpFuncArg & bfa)
{
    auto [m_left, m_right] = createTimeseriesMapByTagSet(*bfa.be, bfa.left, bfa.right);
    TimeseriesList rvs;
    for (auto & [k, tss_left] : m_left)
    {
        const auto * tss_right = seriesByKey(m_right, k);
        if (!tss_right)
            continue;
        append(rvs, addRightNaNsToLeft(tss_left, *tss_right));
    }
    return rvs;
}

TimeseriesList binaryOpAnd(BinaryOpFuncArg & bfa)
{
    auto [m_left, m_right] = createTimeseriesMapByTagSet(*bfa.be, bfa.left, bfa.right);
    TimeseriesList rvs;
    for (auto & [k, tss_right] : m_right)
    {
        const auto * tss_left = m_left.find(k);
        if (!tss_left)
            continue;
        append(rvs, addRightNaNsToLeft(*tss_left, tss_right));
    }
    return rvs;
}

void fillLeftNaNsWithRightValues(const TimeseriesList & tss_left, const TimeseriesList & tss_right)
{
    /// Fill gaps in tssLeft with values from tssRight as Prometheus does.
    for (const auto & ts_left : tss_left)
    {
        auto & values_left = ts_left->values;
        for (size_t i = 0; i < values_left.size(); ++i)
        {
            if (!GoCompat::isNaN(values_left[i]))
                continue;
            for (const auto & ts_right : tss_right)
            {
                Float64 v_right = ts_right->values[i];
                if (!GoCompat::isNaN(v_right))
                {
                    values_left[i] = v_right;
                    break;
                }
            }
        }
    }
}

TimeseriesList binaryOpDefault(BinaryOpFuncArg & bfa)
{
    auto [m_left, m_right] = createTimeseriesMapByTagSet(*bfa.be, bfa.left, bfa.right);
    TimeseriesList rvs;
    if (m_left.empty())
    {
        for (auto & [_, tss] : m_right)
            append(rvs, tss);
        return rvs;
    }
    for (auto & [k, tss_left] : m_left)
    {
        append(rvs, tss_left);
        const auto * tss_right = seriesByKey(m_right, k);
        if (!tss_right)
            continue;
        fillLeftNaNsWithRightValues(tss_left, *tss_right);
    }
    return rvs;
}

/// `fillLeftNaNsWithRightValuesOrMerge`: fills gaps in tssLeft with values from tssRight when labels match.
/// Sets NaNs to tssRight when tssLeft has corresponding values or if tssLeft and tssRight can be merged.
void fillLeftNaNsWithRightValuesOrMerge(TimeseriesList & tss_left, TimeseriesList & tss_right)
{
    if (isScalar(tss_right))
    {
        /// Fast path: if tssRight is scalar then it can be merged with tssLeft only when tssLeft is also a scalar.
        bool can_be_merged = isScalar(tss_left);
        auto & values_right = tss_right[0]->values;
        for (const auto & ts_left : tss_left)
        {
            auto & values_left = ts_left->values;
            for (size_t i = 0; i < values_left.size(); ++i)
            {
                bool left_is_nan = GoCompat::isNaN(values_left[i]);
                Float64 value_right = values_right[i];
                if (left_is_nan && can_be_merged)
                    values_left[i] = value_right;
                if (!left_is_nan || can_be_merged)
                    values_right[i] = nan;
            }
        }
        return;
    }

    for (const auto & ts_left : tss_left)
    {
        auto & values_left = ts_left->values;
        String name_left = marshalMetricNameSorted(ts_left->metric_name);
        for (size_t i = 0; i < values_left.size(); ++i)
        {
            bool left_is_nan = GoCompat::isNaN(values_left[i]);
            for (const auto & ts_right : tss_right)
            {
                String name_right = marshalMetricNameSorted(ts_right->metric_name);
                bool can_be_merged = name_left == name_right;
                Float64 value_right = ts_right->values[i];
                if (left_is_nan && can_be_merged)
                    values_left[i] = value_right;
                if (!left_is_nan || can_be_merged)
                    ts_right->values[i] = nan;
            }
        }
    }
}

TimeseriesList binaryOpOr(BinaryOpFuncArg & bfa)
{
    auto [m_left, m_right] = createTimeseriesMapByTagSet(*bfa.be, bfa.left, bfa.right);
    TimeseriesList rvs;

    for (auto & [k, tss] : m_left)
    {
        /// Re-assign the modified list to the map, since it can be referred later.
        tss = removeEmptySeries(std::move(tss));
        append(rvs, tss);
    }
    /// Sort left-hand-side series by metric name as Prometheus does.
    sortSeriesByMetricName(rvs);
    size_t rvs_len = rvs.size();

    for (auto & [k, tss_right] : m_right)
    {
        auto * tss_left = m_left.find(k);
        if (!tss_left)
        {
            append(rvs, tss_right);
            continue;
        }
        fillLeftNaNsWithRightValuesOrMerge(*tss_left, tss_right);
        /// tssRight might be filled with NaNs after merge.
        append(rvs, removeEmptySeries(tss_right));
    }
    /// Sort the added right-hand-side series by metric name as Prometheus does.
    TimeseriesList added(rvs.begin() + rvs_len, rvs.end());
    sortSeriesByMetricName(added);
    std::copy(added.begin(), added.end(), rvs.begin() + rvs_len);

    return rvs;
}

TimeseriesList binaryOpIfnot(BinaryOpFuncArg & bfa)
{
    auto [m_left, m_right] = createTimeseriesMapByTagSet(*bfa.be, bfa.left, bfa.right);
    TimeseriesList rvs;
    for (auto & [k, tss_left] : m_left)
    {
        const auto * tss_right = seriesByKey(m_right, k);
        if (!tss_right)
        {
            append(rvs, tss_left);
            continue;
        }
        append(rvs, addLeftNaNsIfNoRightNaNs(tss_left, *tss_right));
    }
    return rvs;
}

TimeseriesList binaryOpUnless(BinaryOpFuncArg & bfa)
{
    auto [m_left, m_right] = createTimeseriesMapByTagSet(*bfa.be, bfa.left, bfa.right);
    TimeseriesList rvs;
    for (auto & [k, tss_left] : m_left)
    {
        const auto * tss_right = m_right.find(k);
        if (!tss_right)
        {
            append(rvs, tss_left);
            continue;
        }
        append(rvs, addLeftNaNsIfNoRightNaNs(tss_left, *tss_right));
    }
    return rvs;
}

std::unordered_map<String, BinaryOpFunc> makeBinaryOpFuncs(bool use_fma)
{
    BinaryOpFunc eq_std = newBinaryOpCmpFunc(binaryop::eq);
    BinaryOpFunc neq_std = newBinaryOpCmpFunc(binaryop::neq);
    return {
        {"+", newBinaryOpArithFunc(binaryop::plus)},
        {"-", newBinaryOpArithFunc(binaryop::minus)},
        {"*", newBinaryOpArithFunc(binaryop::mul)},
        {"/", newBinaryOpArithFunc(binaryop::div)},
        {"%", newBinaryOpArithFunc(binaryop::mod)},
        {"^", newBinaryOpArithFunc([use_fma](Float64 left, Float64 right) { return binaryop::pow(left, right, use_fma); })},

        /// See https://github.com/prometheus/prometheus/pull/9248
        {"atan2", newBinaryOpArithFunc(binaryop::atan2)},

        /// cmp ops
        {"==",
         [eq_std](BinaryOpFuncArg & bfa)
         {
             if (!isUnionFunc(bfa.be->left) && !isUnionFunc(bfa.be->right))
                 return eq_std(bfa);
             return binaryOpEqOrNeqUnion(bfa, true);
         }},
        {"!=",
         [neq_std](BinaryOpFuncArg & bfa)
         {
             if (!isUnionFunc(bfa.be->left) && !isUnionFunc(bfa.be->right))
                 return neq_std(bfa);
             return binaryOpEqOrNeqUnion(bfa, false);
         }},
        {">", newBinaryOpCmpFunc(binaryop::gt)},
        {"<", newBinaryOpCmpFunc(binaryop::lt)},
        {">=", newBinaryOpCmpFunc(binaryop::gte)},
        {"<=", newBinaryOpCmpFunc(binaryop::lte)},

        /// logical set ops
        {"and", binaryOpAnd},
        {"or", binaryOpOr},
        {"unless", binaryOpUnless},

        /// New ops
        {"if", binaryOpIf},
        {"ifnot", binaryOpIfnot},
        {"default", binaryOpDefault},
    };
}

}

const BinaryOpFunc * getBinaryOpFunc(std::string_view op, bool use_fma)
{
    static const auto funcs_fma = makeBinaryOpFuncs(true);
    static const auto funcs_no_fma = makeBinaryOpFuncs(false);
    const auto & funcs = use_fma ? funcs_fma : funcs_no_fma;
    auto it = funcs.find(GoCompat::toLower(op));
    return it == funcs.end() ? nullptr : &it->second;
}

const BinaryOpFunc * getBinaryOpFunc(std::string_view op)
{
    return getBinaryOpFunc(op, true);
}

bool isScalar(const TimeseriesList & arg)
{
    if (arg.size() != 1)
        return false;
    const auto & mn = arg[0]->metric_name;
    if (!mn.metric_group.empty())
        return false;
    return mn.tags.empty();
}

bool mergeNonOverlappingTimeseries(Timeseries & dst, const Timeseries & src)
{
    /// Verify whether the time series can be merged.
    const auto & src_values = src.values;
    auto & dst_values = dst.values;
    if (src_values.empty() || dst_values.size() < src_values.size())
        throw Exception(
            ErrorCodes::LOGICAL_ERROR, "BUG: cannot merge {} values into {} values", src_values.size(), dst_values.size());
    int overlaps = 0;
    for (size_t i = 0; i < src_values.size(); ++i)
    {
        if (GoCompat::isNaN(src_values[i]))
            continue;
        if (!GoCompat::isNaN(dst_values[i]))
            ++overlaps;
    }
    /// Allow up to two overlapping datapoints, which can appear due to staleness algorithm,
    /// which can add a few datapoints in the end of time series.
    if (overlaps > 2)
        return false;
    /// Do not merge time series with too small number of datapoints.
    /// This can be the case during evaluation of instant queries (alerting or recording rules).
    if (src_values.size() <= 2 && dst_values.size() <= 2)
        return false;
    /// Time series can be merged. Merge them.
    for (size_t i = 0; i < src_values.size(); ++i)
    {
        if (GoCompat::isNaN(src_values[i]))
            continue;
        dst_values[i] = src_values[i];
    }
    return true;
}

}

}
