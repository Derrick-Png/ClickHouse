#pragma once

/// Ported from VictoriaMetrics `app/vmselect/promql/eval.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.x fixes.
///
/// The functions of `eval.go` used by other files are declared in `Common.h`; this header adds the ones the HTTP layer
/// and the tests need.

#include <Storages/TimeSeries/MetricsQL/Common.h>


namespace DB::MetricsQL
{

/// `alignStartEnd`: rounds start down and end up to multiples of step.
std::pair<Int64, Int64> alignStartEnd(Int64 start, Int64 end, Int64 step);

/// `evalString`
TimeseriesList evalString(const EvalConfig & ec, std::string_view s);

/// `maxSilenceInterval`: `-search.minStalenessInterval`, or 5 minutes if it is not set.
Int64 maxSilenceInterval(const EvalSettings & settings);

/// `getCommonLabelFilters`: the label filters every series of `tss` matches.
std::vector<LabelFilter> getCommonLabelFilters(const TimeseriesList & tss, Int64 max_binary_op_pushdown_label_values);

}
