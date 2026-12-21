#pragma once

/// Ported from VictoriaMetrics `app/vmselect/prometheus/prometheus.go` (`QueryHandler`, `queryRangeHandler`) (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.x fixes.

#include <Interpreters/Context_fwd.h>
#include <Interpreters/StorageID.h>
#include <Parsers/MetricsQL/AST.h>
#include <Storages/TimeSeries/MetricsQL/EvalConfig.h>
#include <Storages/TimeSeries/MetricsQL/Exec.h>

#include <optional>


namespace DB
{
struct Settings;
}

namespace DB::MetricsQL
{

/// The parameters of an instant or range query: the parsed parameters of `/api/v1/query` and `/api/v1/query_range`
/// (see `MetricsQLHTTPAPI`), or the arguments of the table functions. Times and durations are in milliseconds.
struct QueryRequest
{
    String query;

    /// The time the request started (`ct` in `vmselect`): the latency offset and the newest points depend on it.
    Int64 now = 0;

    /// Instant queries: `time`.
    Int64 time = 0;

    /// Range queries: `start`, `end`.
    Int64 start = 0;
    Int64 end = 0;

    /// `step`: required for range queries; optional for instant queries.
    std::optional<Int64> step;

    /// `max_lookback`, `latency_offset`
    std::optional<Int64> max_lookback;
    std::optional<Int64> latency_offset;

    bool no_cache = false;
    bool optimize_repeated_binary_op_subexprs = false;
    int round_digits = 100;

    /// `extra_label` and `extra_filters[]`: the filters every selector of the query is joined with.
    std::vector<std::vector<LabelFilter>> extra_filters;
};

struct QueryResponse
{
    enum class Type : uint8_t
    {
        /// `/api/v1/query`: one point per series.
        Vector,
        /// `/api/v1/query_range` (and instant `expr[window]`): NaN points removed.
        Matrix,
        /// Instant `selector[window]`: the raw samples of the series, as `/api/v1/export` returns them.
        Export,
    };

    Type type = Type::Vector;
    std::vector<Result> series;
    Int64 series_fetched = 0;
};

/// The settings mirroring `vmselect` flags (`metricsql_*`).
std::shared_ptr<const EvalSettings> makeEvalSettings(const Settings & settings);

/// The kind of response of an instant query, which only its outermost expression decides: one point per series, the
/// points of a range query (`expr[window]`), or the raw samples of a selector (`selector[window]`).
QueryResponse::Type getInstantQueryType(const Expr & expr);
QueryResponse::Type getInstantQueryType(const ContextPtr & context, const String & query);

/// `QueryHandler` from its `start` on.
QueryResponse runInstantQuery(const ContextPtr & context, const StorageID & time_series_table, const QueryRequest & request);

/// `queryRangeHandler`
QueryResponse runRangeQuery(const ContextPtr & context, const StorageID & time_series_table, const QueryRequest & request);

/// The default `step`: 5 minutes.
constexpr Int64 DEFAULT_STEP = 5 * 60 * 1000;

}
