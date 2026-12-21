/// Ported from VictoriaMetrics `app/vmselect/promql/transform.go` (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics
/// at v1.148.0-cluster + the 1.148.x fixes listed in docs (#11823: `running_avg`/`range_avg` count only non-NaN values;
/// #11423: `sort_by_label_numeric` with numbers too large for `float64`; #11561: negative `limit_offset` arguments).
/// The calendar code is ported from the Go standard library `time/time.go`, and `Regexp::replaceAll` from `regexp/regexp.go`
/// (BSD-3-Clause), Go 1.26.

#include <Storages/TimeSeries/MetricsQL/Common.h>
#include <Storages/TimeSeries/MetricsQL/Decimal.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/GoCompat/Convert.h>
#include <Parsers/MetricsQL/GoCompat/Math.h>
#include <Parsers/MetricsQL/GoCompat/Sort.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/AST.h>

#include <cctz/time_zone.h>
#include <Common/re2.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <numbers>
#include <optional>
#include <unordered_map>
#include <unordered_set>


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


/// The calendar computations of Go's `time` package for `time.Unix(sec, 0).UTC()`, with Go's integer wraparound,
/// so that the results match Go for any `int64` input.
namespace gotime
{


}


const std::unordered_map<std::string_view, TransformFunc> & transformFuncs()
{
    static const std::unordered_map<std::string_view, TransformFunc> funcs = {
        /// "timestamp" has been moved to rollup funcs.
    };
    return funcs;
}

}


const TransformFunc * getTransformFunc(std::string_view name)
{
    const auto & funcs = transformFuncs();
    auto it = funcs.find(GoCompat::toLower(name));
    if (it == funcs.end())
        return nullptr;
    return &it->second;
}

TimeseriesList getAbsentTimeseries(const EvalConfig & ec, const Expr & arg)
{
    /// Copy tags from arg
    TimeseriesList rvs = evalNumber(ec, 1);
    auto & rv = rvs[0];
    const auto * me = arg.as<MetricExpr>();
    if (!me)
        return rvs;
    if (me->label_filterss.size() != 1)
        return rvs;
    for (const auto & lf : me->label_filterss[0])
    {
        /// `searchutil.ToTagFilterss` gives `__name__` an empty key, which is skipped here.
        if (lf.label == "__name__")
            continue;
        if (lf.is_regexp || lf.is_negative)
            continue;
        rv->metric_name.addTag(lf.label, lf.value);
    }
    return rvs;
}

TimeseriesList copyTimeseriesMetricNames(const TimeseriesList & tss, bool make_copy)
{
    if (!make_copy)
        return tss;
    TimeseriesList rvs;
    rvs.reserve(tss.size());
    for (const auto & src : tss)
        rvs.push_back(copyTimeseriesMetricNames(*src));
    return rvs;
}


}

}
