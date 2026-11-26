#pragma once

/// Byte-exact ports of the responses of VictoriaMetrics `vmselect` (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics
/// at v1.148.0-cluster: the generated `app/vmselect/prometheus/query_response.qtpl.go`, `query_range_response.qtpl.go`,
/// the `promapi` format of `export.qtpl.go` and `lib/httpserver/prometheus_error_response.qtpl.go`.
///
/// `isPartial` is always false (tenant 0 has no partial responses), `executionTimeMsec` is always 0 (it is 0 in `vmselect`
/// with `-search.queryStats.lastQueriesCount=0`), and no query trace is written. No trailing newline, as in `vmselect`.

#include <Storages/TimeSeries/MetricsQL/Exec.h>

#include <string_view>
#include <vector>


namespace DB::MetricsQL
{

/// `/api/v1/query`: the first point of every series. Content-Type: `application/json`.
void writeQueryResponse(String & out, const std::vector<Result> & rs, Int64 series_fetched);

/// `/api/v1/query_range`. Content-Type: `application/json`.
void writeQueryRangeResponse(String & out, const std::vector<Result> & rs, Int64 series_fetched);

/// The raw samples of an instant `selector[window]` query, written by `exportHandler` in the `promapi` format.
/// Content-Type: `application/stream+json; charset=utf-8`.
void writeExportPromAPIResponse(String & out, const std::vector<Result> & rs);

/// `PrometheusErrorResponse`: `{"status":"error","errorType":"<status_code>","error":"<message>"}`.
/// `status_code` is 400 for missing or invalid request parameters and query parse errors (1.148.2, #11330), 422 otherwise.
void writePrometheusErrorResponse(String & out, int status_code, std::string_view message);

}
