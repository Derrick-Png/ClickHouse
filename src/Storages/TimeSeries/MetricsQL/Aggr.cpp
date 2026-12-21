/// Ported from VictoriaMetrics `app/vmselect/promql/aggr.go` and `github.com/VictoriaMetrics/metrics/histogram.go`
/// (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.x fixes.

#include <Storages/TimeSeries/MetricsQL/Aggr.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/GoCompat/Convert.h>
#include <Parsers/MetricsQL/GoCompat/Math.h>
#include <Parsers/MetricsQL/GoCompat/Sort.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/AST.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wused-but-marked-unused"
#include <xxhash.h>

#include <algorithm>
#include <array>
#include <limits>
#include <unordered_map>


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


/// `prepareForQuantileFloat64`: the values without NaNs, sorted (Go's `sort.Sort` with `x[i] < x[j]`).
std::vector<Float64> prepareForQuantile(std::span<const Float64> src)
{
    std::vector<Float64> dst;
    dst.reserve(src.size());
    for (Float64 v : src)
    {
        if (!GoCompat::isNaN(v))
            dst.push_back(v);
    }
    GoCompat::sortSlice(dst.begin(), dst.end(), [](Float64 a, Float64 b) { return a < b; });
    return dst;
}


const std::unordered_map<std::string_view, AggrFunc> & aggrFuncs()
{
    static const std::unordered_map<std::string_view, AggrFunc> funcs = {
    };
    return funcs;
}

}

const AggrFunc * getAggrFunc(std::string_view name)
{
    const auto & funcs = aggrFuncs();
    auto it = funcs.find(GoCompat::toLower(name));
    return it == funcs.end() ? nullptr : &it->second;
}

void removeGroupTags(MetricName & metric_name, const ModifierExpr & modifier)
{
    String group_op = GoCompat::toLower(modifier.op);
    if (group_op.empty() || group_op == "by")
    {
        metric_name.removeTagsOn(modifier.args);
    }
    else if (group_op == "without")
    {
        metric_name.removeTagsIgnoring(modifier.args);
        /// Reset metric group as Prometheus does on `aggr(...) without (...)` call.
        metric_name.resetMetricGroup();
    }
    else
    {
        throw Exception(ErrorCodes::LOGICAL_ERROR, "BUG: unknown group modifier: {}", group_op);
    }
}

Int64 floatToIntBounded(Float64 f)
{
    if (f > static_cast<Float64>(std::numeric_limits<Int64>::max()))
        return std::numeric_limits<Int64>::max();
    if (f < static_cast<Float64>(std::numeric_limits<Int64>::min()))
        return std::numeric_limits<Int64>::min();
    /// `int(f)`: NaN and 2^63 give `math.MinInt64` on amd64.
    return GoCompat::float64ToInt64(f);
}


Float64 modeNoNaNs(Float64 prev_value, std::span<Float64> a)
{
    if (a.empty())
        return prev_value;
    GoCompat::sortFloat64s(a.begin(), a.end());
    Int64 j = -1;
    Int64 d_max = 0;
    Float64 mode = prev_value;
    for (size_t i = 0; i < a.size(); ++i)
    {
        Float64 v = a[i];
        if (prev_value == v)
            continue;
        if (Int64 d = static_cast<Int64>(i) - j; d > d_max || GoCompat::isNaN(mode))
        {
            d_max = d;
            mode = prev_value;
        }
        j = static_cast<Int64>(i);
        prev_value = v;
    }
    if (Int64 d = static_cast<Int64>(a.size()) - j; d > d_max || GoCompat::isNaN(mode))
        mode = prev_value;
    return mode;
}

Float64 quantileSorted(Float64 phi, std::span<const Float64> values)
{
    if (values.empty() || GoCompat::isNaN(phi))
        return nan;
    if (phi < 0)
        return GoCompat::inf(-1);
    if (phi > 1)
        return GoCompat::inf(1);
    Float64 n = static_cast<Float64>(values.size());
    Float64 rank = phi * (n - 1);

    Float64 lower_index = GoCompat::max(0, GoCompat::floor(rank));
    Float64 upper_index = GoCompat::min(n - 1, lower_index + 1);

    Float64 weight = rank - GoCompat::floor(rank);
    return values[GoCompat::float64ToInt64(lower_index)] * (1 - weight) + values[GoCompat::float64ToInt64(upper_index)] * weight;
}

Float64 quantile(Float64 phi, std::span<const Float64> origin_values)
{
    std::vector<Float64> a = prepareForQuantile(origin_values);
    return quantileSorted(phi, a);
}

std::vector<Float64> quantiles(std::span<const Float64> phis, std::span<const Float64> origin_values)
{
    std::vector<Float64> a = prepareForQuantile(origin_values);
    std::vector<Float64> qs;
    qs.reserve(phis.size());
    for (Float64 phi : phis)
        qs.push_back(quantileSorted(phi, a));
    return qs;
}

}

}

#pragma clang diagnostic pop
