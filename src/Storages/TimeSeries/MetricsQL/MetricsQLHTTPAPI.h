#pragma once

/// Ported from VictoriaMetrics `app/vmselect/prometheus/prometheus.go` (`QueryHandler`, `QueryRangeHandler`) and
/// `app/vmselect/main.go` (status codes) (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.x fixes.

#include <Interpreters/Context_fwd.h>
#include <Interpreters/StorageID.h>

#include <vector>


namespace DB::MetricsQL
{

/// The `/api/v1/query` and `/api/v1/query_range` endpoints of VictoriaMetrics `vmselect`, as the Prometheus query handler
/// serves them with `<query_language>metricsql</query_language>`: the same parameters, results and response bytes.
/// The query runs as `metricsqlQuery` or `metricsqlQueryRange` through `executeQuery`, so it gets a `query_log` row,
/// a process list entry, quotas and `KILL QUERY`, as the PromQL query API does.
/// Named like `PrometheusHTTPProtocolAPI`, since `DB::HTTPHandler` exists.
class MetricsQLHTTPAPI
{
public:
    using Params = std::vector<std::pair<String, String>>;

    struct Response
    {
        int status = 200;
        String content_type;
        String body;
    };

    /// `is_range`: `/api/v1/query_range` or `/api/v1/query`. `query_params` and `body_params` are the parameters of the URL
    /// query string and of the form body, in order. `now` is the time the request started, in nanoseconds.
    static Response handle(
        const ContextMutablePtr & context,
        const StorageID & time_series_table,
        bool is_range,
        const Params & query_params,
        const Params & body_params,
        Int64 now);
};

}
