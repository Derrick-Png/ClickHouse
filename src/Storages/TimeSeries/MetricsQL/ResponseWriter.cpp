/// Byte-exact ports of the responses of VictoriaMetrics `vmselect` (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics
/// at v1.148.0-cluster: the generated `app/vmselect/prometheus/query_response.qtpl.go`, `query_range_response.qtpl.go`,
/// the `promapi` format of `export.qtpl.go` and `lib/httpserver/prometheus_error_response.qtpl.go`.

#include <Storages/TimeSeries/MetricsQL/ResponseWriter.h>

#include <base/defines.h>
#include <Parsers/MetricsQL/GoCompat/Convert.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>


namespace DB::MetricsQL
{

namespace
{

/// `metricNameObject` (util.qtpl)
void writeMetricNameObject(String & out, const MetricName & mn)
{
    out += '{';
    if (!mn.metric_group.empty())
    {
        out += "\"__name__\":";
        GoCompat::appendJSONString(out, mn.metric_group, true);
        if (!mn.tags.empty())
            out += ',';
    }
    for (size_t j = 0; j < mn.tags.size(); ++j)
    {
        GoCompat::appendJSONString(out, mn.tags[j].key, true);
        out += ':';
        GoCompat::appendJSONString(out, mn.tags[j].value, true);
        if (j + 1 < mn.tags.size())
            out += ',';
    }
    out += '}';
}

/// `metricRow`: `[<timestamp in seconds>,"<value>"]`, both written by quicktemplate's `F`.
void writeMetricRow(String & out, Int64 timestamp, Float64 value)
{
    out += '[';
    GoCompat::appendQuickTemplateFloat(out, GoCompat::int64ToFloat64(timestamp) / 1e3);
    out += ",\"";
    GoCompat::appendQuickTemplateFloat(out, value);
    out += "\"]";
}

/// `valuesWithTimestamps`
void writeValuesWithTimestamps(String & out, const std::vector<Float64> & values, const std::vector<Int64> & timestamps)
{
    if (values.empty())
    {
        out += "[]";
        return;
    }
    out += '[';
    for (size_t i = 0; i < values.size(); ++i)
    {
        if (i > 0)
            out += ',';
        writeMetricRow(out, timestamps[i], values[i]);
    }
    out += ']';
}

/// `metricNameObject` and the values of a series: `queryRangeLine` and `ExportPromAPILine`.
void writeSeriesWithValues(String & out, const Result & r)
{
    out += "{\"metric\":";
    writeMetricNameObject(out, r.metric_name);
    out += ",\"values\":";
    writeValuesWithTimestamps(out, r.values, r.timestamps);
    out += '}';
}

void writeStats(String & out, Int64 series_fetched)
{
    /// `seriesFetched` is a string in VictoriaMetrics' responses.
    out += "]},\"stats\":{\"seriesFetched\": \"";
    GoCompat::appendInt(out, series_fetched);
    out += "\",\"executionTimeMsec\":0}}";
}

}


void writeQueryResponse(String & out, const std::vector<Result> & rs, Int64 series_fetched)
{
    out += "{\"status\":\"success\",\"isPartial\":false,\"data\":{\"resultType\":\"vector\",\"result\":[";
    for (size_t i = 0; i < rs.size(); ++i)
    {
        const auto & r = rs[i];
        chassert(!r.values.empty() && !r.timestamps.empty());
        out += i > 0 ? ",{\"metric\":" : "{\"metric\":";
        writeMetricNameObject(out, r.metric_name);
        out += ",\"value\":";
        writeMetricRow(out, r.timestamps[0], r.values[0]);
        out += '}';
    }
    writeStats(out, series_fetched);
}

void writeQueryRangeResponse(String & out, const std::vector<Result> & rs, Int64 series_fetched)
{
    out += "{\"status\":\"success\",\"isPartial\":false,\"data\":{\"resultType\":\"matrix\",\"result\":[";
    for (size_t i = 0; i < rs.size(); ++i)
    {
        if (i > 0)
            out += ',';
        writeSeriesWithValues(out, rs[i]);
    }
    writeStats(out, series_fetched);
}

void writeExportPromAPIResponse(String & out, const std::vector<Result> & rs)
{
    out += "{\"status\":\"success\",\"data\":{\"resultType\":\"matrix\",\"result\":[";
    for (size_t i = 0; i < rs.size(); ++i)
    {
        if (i > 0)
            out += ',';
        writeSeriesWithValues(out, rs[i]);
    }
    out += "]}}";
}

void writePrometheusErrorResponse(String & out, int status_code, std::string_view message)
{
    out += "{\"status\":\"error\",\"errorType\":\"";
    GoCompat::appendInt(out, status_code);
    out += "\",\"error\":";
    GoCompat::appendJSONString(out, message, true);
    out += '}';
}

}
