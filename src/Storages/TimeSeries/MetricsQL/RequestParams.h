#pragma once

/// Ported from VictoriaMetrics `app/vmselect/searchutil/searchutil.go` and `app/vmselect/prometheus/prometheus.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster with the fix #11618 (empty `extra_*` values are ignored).

#include <Parsers/MetricsQL/AST.h>

#include <functional>
#include <string_view>
#include <vector>


namespace DB::MetricsQL
{

/// The values of request parameter `name`, in order: from the URL query string if `from_query_string`, otherwise from the form body.
/// Empty if the parameter isn't there.
using GetParamValues = std::function<std::vector<String>(std::string_view name, bool from_query_string)>;

/// `searchutil.GetExtraTagFilters`: the `extra_label` (`name=value`) and `extra_filters` / `extra_filters[]` (selectors) of a request,
/// as `or` branches of label filters (`__name__` for the metric name). A parameter in the URL query string hides the same parameter
/// in the form body. Empty values are ignored. Throws `BAD_ARGUMENTS` (the HTTP API answers 400).
std::vector<std::vector<LabelFilter>> getExtraTagFilters(const GetParamValues & get_values);

/// `searchutil.ParseMetricSelector`: the label filters of selector `s`.
std::vector<std::vector<LabelFilter>> parseMetricSelector(std::string_view s);

/// `getRoundDigits`: `value` is `r.FormValue("round_digits")`; 100 (no rounding) if it is empty or not an integer.
/// The result is clamped to [-100, 100], which keeps its meaning: VictoriaMetrics doesn't round with 100 or more digits
/// or with -100 or fewer.
int getRoundDigits(std::string_view value);

}
