/// Ported from VictoriaMetrics `app/vmselect/searchutil/searchutil.go` and `app/vmselect/prometheus/prometheus.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster with the fix #11618 (empty `extra_*` values are ignored).

#include <Storages/TimeSeries/MetricsQL/RequestParams.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>
#include <Parsers/MetricsQL/Parser.h>

#include <algorithm>


namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
}

namespace MetricsQL
{

std::vector<std::vector<LabelFilter>> parseMetricSelector(std::string_view s)
{
    /// `use_fma` only matters for constant folding of `^`, which a selector doesn't have.
    ExprPtr expr = parse(s, /* use_fma = */ true);
    const auto * me = expr->as<MetricExpr>();
    if (!me)
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "expecting metricSelector; got {}", GoCompat::quote(expr->toString()));
    if (me->label_filterss.empty())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "labelFilterss cannot be empty");
    return me->label_filterss;
}

std::vector<std::vector<LabelFilter>> getExtraTagFilters(const GetParamValues & get_values)
{
    /// A parameter in the query string takes precedence over the form body, to simplify security enforcement policies.
    auto get_request_param = [&](std::string_view name)
    {
        auto values = get_values(name, /* from_query_string = */ true);
        if (!values.empty())
            return values;
        return get_values(name, /* from_query_string = */ false);
    };

    std::vector<LabelFilter> tag_filters;
    for (const auto & match : get_request_param("extra_label"))
    {
        if (match.empty())
            continue;
        size_t pos = match.find('=');
        if (pos == String::npos)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "`extra_label` query arg must have the format `name=value`; got {}", GoCompat::quote(match));
        String key = match.substr(0, pos);
        /// An empty name is the metric name in VictoriaMetrics' storage filters, as `__name__` is.
        if (key.empty())
            key = "__name__";
        tag_filters.push_back(LabelFilter{.label = std::move(key), .value = match.substr(pos + 1)});
    }

    auto extra_filters = get_request_param("extra_filters");
    auto extra_filters_array = get_request_param("extra_filters[]");
    extra_filters.insert(extra_filters.end(), extra_filters_array.begin(), extra_filters_array.end());

    std::vector<std::vector<LabelFilter>> etfs;
    for (const auto & extra_filter : extra_filters)
    {
        if (extra_filter.empty())
            continue;
        std::vector<std::vector<LabelFilter>> tfss;
        try
        {
            tfss = parseMetricSelector(extra_filter);
        }
        catch (const Exception & e)
        {
            /// Not a fallback: the error propagates with the context VictoriaMetrics adds.
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "cannot parse extra_filters={}: {}", extra_filter, e.message());
        }
        for (auto & tfs : tfss)
            tfs.insert(tfs.end(), tag_filters.begin(), tag_filters.end());
        etfs.insert(etfs.end(), std::make_move_iterator(tfss.begin()), std::make_move_iterator(tfss.end()));
    }
    if (etfs.empty())
    {
        if (tag_filters.empty())
            return {};
        return {std::move(tag_filters)};
    }
    return etfs;
}

int getRoundDigits(std::string_view value)
{
    if (value.empty())
        return 100;
    auto n = GoCompat::atoi(value);
    if (n.error != GoCompat::StrconvError::None)
        return 100;
    return static_cast<int>(std::clamp<Int64>(n.value, -100, 100));
}

}

}
