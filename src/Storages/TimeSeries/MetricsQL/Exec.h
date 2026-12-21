#pragma once

/// Ported from VictoriaMetrics `app/vmselect/promql/exec.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.x fixes (#11330).

#include <Storages/TimeSeries/MetricsQL/Common.h>


namespace DB::MetricsQL
{

/// A series of a query result: `netstorage.Result`. The tags are sorted by key.
struct Result
{
    MetricName metric_name;
    std::vector<Float64> values;
    std::vector<Int64> timestamps;
};

/// `parsePromQLWithCache` without the cache: parses `query`, optimizes it, and applies `adjustCmpOps` and
/// `-search.treatDotsAsIsInRegexps`. Throws `SYNTAX_ERROR` for invalid queries.
ExprPtr parseQuery(std::string_view query, const EvalSettings & settings);

/// `Exec`: evaluates `query` with `ec`. With `is_first_point_only`, leaves only the first point of every series.
std::vector<Result> exec(const EvalConfigPtr & ec, std::string_view query, bool is_first_point_only);

/// `maySortResults`
bool maySortResults(const Expr & e);

}
