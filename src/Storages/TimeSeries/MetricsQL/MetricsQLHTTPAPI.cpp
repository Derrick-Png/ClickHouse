/// Ported from VictoriaMetrics `app/vmselect/prometheus/prometheus.go` (`QueryHandler`, `QueryRangeHandler`) and
/// `app/vmselect/main.go` (status codes) (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.x fixes.

#include <Storages/TimeSeries/MetricsQL/MetricsQLHTTPAPI.h>

#include <Columns/ColumnArray.h>
#include <Columns/ColumnDecimal.h>
#include <Columns/ColumnTuple.h>
#include <Columns/ColumnsDateTime.h>
#include <Columns/ColumnsNumber.h>
#include <Common/DateLUT.h>
#include <Common/DateLUTImpl.h>
#include <Common/Exception.h>
#include <Common/ProfileEvents.h>
#include <Common/logger_useful.h>
#include <Common/quoteString.h>
#include <Core/Block.h>
#include <Core/Settings.h>
#include <IO/WriteBufferFromString.h>
#include <Interpreters/Context.h>
#include <Interpreters/ProcessList.h>
#include <Interpreters/executeQuery.h>
#include <Processors/Executors/PullingPipelineExecutor.h>
#include <Storages/TimeSeries/MetricsQL/QueryRunner.h>
#include <Storages/TimeSeries/MetricsQL/RequestParams.h>
#include <Storages/TimeSeries/MetricsQL/ResponseWriter.h>
#include <Storages/TimeSeries/MetricsQL/TimeParsing.h>

#include <optional>


namespace ProfileEvents
{
    extern const Event MetricsQLSeriesFetched;
}

namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int LOGICAL_ERROR;
    extern const int SYNTAX_ERROR;
}

namespace Setting
{
    extern const SettingsTimezone session_timezone;
}

namespace MetricsQL
{

namespace
{

/// An error the request parameters cause: `httpserver.InvalidParamError`, answered with status 400 since 1.148.2 (#11330).
class InvalidParamError : public Exception
{
public:
    explicit InvalidParamError(const String & message) : Exception(ErrorCodes::BAD_ARGUMENTS, "{}", message) {}
};

class RequestParamsReader
{
public:
    RequestParamsReader(const MetricsQLHTTPAPI::Params & query_params_, const MetricsQLHTTPAPI::Params & body_params_)
        : query_params(query_params_), body_params(body_params_)
    {
    }

    /// Go's `r.FormValue`: the first value from the form body, then from the URL query string; empty if missing.
    String formValue(std::string_view name) const
    {
        for (const auto & [key, value] : body_params)
            if (key == name)
                return value;
        for (const auto & [key, value] : query_params)
            if (key == name)
                return value;
        return {};
    }

    std::vector<String> getAll(std::string_view name, bool from_query_string) const
    {
        std::vector<String> res;
        for (const auto & [key, value] : from_query_string ? query_params : body_params)
            if (key == name)
                res.push_back(value);
        return res;
    }

    /// `httputil.GetDuration` for an optional parameter.
    std::optional<Int64> optionalDuration(std::string_view name) const
    {
        String value = formValue(name);
        if (value.empty() || value == "undefined")
            return std::nullopt;
        return getDuration(name, value, 0);
    }

private:
    const MetricsQLHTTPAPI::Params & query_params;
    const MetricsQLHTTPAPI::Params & body_params;
};

/// The offset of the local zone of `vmselect` at the current time, seconds east of UTC (`timeutil.GetLocalTimezoneOffsetNsecs`).
/// The local zone is the session time zone, which defaults to the server's, as for the evaluator (see `makeEvalSettings`).
Int64 getLocalTimezoneOffset(const ContextPtr & context, Int64 now)
{
    const String & zone = context->getSettingsRef()[Setting::session_timezone].value;
    const auto & lut = zone.empty() ? DateLUT::serverTimezoneInstance() : DateLUT::instance(zone);
    return lut.timezoneOffset(static_cast<time_t>(now / 1'000'000'000));
}

/// The request as the table function gets it.
struct Request
{
    String query;
    bool is_range = false;
    /// Milliseconds.
    Int64 time = 0;
    Int64 start = 0;
    Int64 end = 0;
    std::optional<Int64> step;
    std::optional<Int64> max_lookback;
    std::optional<Int64> latency_offset;
    bool no_cache = false;
    bool optimize_repeated_binary_op_subexprs = false;
    int round_digits = 100;
    std::vector<std::vector<LabelFilter>> extra_filters;
};

Request makeRequest(const RequestParamsReader & reader, const String & query)
{
    Request request;
    request.query = query;
    request.no_cache = getBool(reader.formValue("nocache"));
    request.optimize_repeated_binary_op_subexprs = getBool(reader.formValue("optimize_repeated_binary_op_subexprs"));
    request.round_digits = getRoundDigits(reader.formValue("round_digits"));
    request.max_lookback = reader.optionalDuration("max_lookback");
    request.latency_offset = reader.optionalDuration("latency_offset");
    request.extra_filters = getExtraTagFilters([&](std::string_view name, bool from_query_string) { return reader.getAll(name, from_query_string); });
    return request;
}

/// The query of `metricsqlQuery` or `metricsqlQueryRange` that answers the request. The parameters other than the times
/// are named arguments; the extra filters are written back as selectors, one per `or` branch.
String makeSQL(const StorageID & time_series_table, const Request & request)
{
    WriteBufferFromOwnString out;
    out << (request.is_range ? "SELECT tags, samples FROM metricsqlQueryRange(" : "SELECT tags, timestamp, value FROM metricsqlQuery(")
        << quoteString(time_series_table.getDatabaseName()) << ", " << quoteString(time_series_table.getTableName()) << ", "
        << quoteString(request.query) << ", ";
    if (request.is_range)
        out << "fromUnixTimestamp64Milli(" << request.start << "), fromUnixTimestamp64Milli(" << request.end
            << "), toIntervalMillisecond(" << *request.step << ")";
    else
        out << "fromUnixTimestamp64Milli(" << request.time << ")";
    out << ", nocache = " << request.no_cache << ", round_digits = " << request.round_digits
        << ", optimize_repeated_binary_op_subexprs = " << request.optimize_repeated_binary_op_subexprs;
    if (request.max_lookback)
        out << ", max_lookback = toIntervalMillisecond(" << *request.max_lookback << ")";
    if (request.latency_offset)
        out << ", latency_offset = toIntervalMillisecond(" << *request.latency_offset << ")";
    if (!request.is_range && request.step)
        out << ", step = toIntervalMillisecond(" << *request.step << ")";
    if (!request.extra_filters.empty())
    {
        out << ", extra_filters = [";
        for (size_t i = 0; i < request.extra_filters.size(); ++i)
        {
            String selector = "{";
            for (size_t j = 0; j < request.extra_filters[i].size(); ++j)
            {
                if (j)
                    selector += ',';
                request.extra_filters[i][j].appendString(selector);
            }
            selector += '}';
            out << (i ? ", " : "") << quoteString(selector);
        }
        out << "]";
    }
    out << ")";
    return out.str();
}

MetricName makeMetricName(const IColumn & names, const IColumn & values, size_t begin, size_t end)
{
    MetricName metric_name;
    for (size_t i = begin; i < end; ++i)
        metric_name.addTag(names.getDataAt(i), values.getDataAt(i));
    return metric_name;
}

/// Appends the series of a block of `metricsqlQueryRange` (a row per series) or `metricsqlQuery` (a row per point,
/// consecutive for the points of one series) to `series`.
void appendSeries(const Block & block, bool is_range, std::vector<Result> & series)
{
    const auto & tags = assert_cast<const ColumnArray &>(*block.getByPosition(0).column->convertToFullColumnIfConst());
    const auto & tags_tuple = assert_cast<const ColumnTuple &>(tags.getData());
    const auto & tags_offsets = tags.getOffsets();
    if (is_range)
    {
        const auto & samples = assert_cast<const ColumnArray &>(*block.getByPosition(1).column->convertToFullColumnIfConst());
        const auto & samples_tuple = assert_cast<const ColumnTuple &>(samples.getData());
        const auto & timestamps = assert_cast<const ColumnDateTime64 &>(samples_tuple.getColumn(0)).getData();
        const auto & values = assert_cast<const ColumnFloat64 &>(samples_tuple.getColumn(1)).getData();
        const auto & samples_offsets = samples.getOffsets();
        for (size_t row = 0; row < block.rows(); ++row)
        {
            Result result;
            result.metric_name = makeMetricName(tags_tuple.getColumn(0), tags_tuple.getColumn(1), tags_offsets[row - 1], tags_offsets[row]);
            for (size_t i = samples_offsets[row - 1]; i < samples_offsets[row]; ++i)
            {
                result.timestamps.push_back(timestamps[i].value);
                result.values.push_back(values[i]);
            }
            series.push_back(std::move(result));
        }
        return;
    }
    const auto & timestamps = assert_cast<const ColumnDateTime64 &>(*block.getByPosition(1).column->convertToFullColumnIfConst()).getData();
    const auto & values = assert_cast<const ColumnFloat64 &>(*block.getByPosition(2).column->convertToFullColumnIfConst()).getData();
    for (size_t row = 0; row < block.rows(); ++row)
    {
        auto metric_name = makeMetricName(tags_tuple.getColumn(0), tags_tuple.getColumn(1), tags_offsets[row - 1], tags_offsets[row]);
        if (series.empty() || series.back().metric_name.key() != metric_name.key())
            series.push_back(Result{std::move(metric_name), {}, {}});
        series.back().timestamps.push_back(timestamps[row].value);
        series.back().values.push_back(values[row]);
    }
}

/// `seriesFetched` of the query: the profile event the table function counts it in.
Int64 getSeriesFetched(const BlockIO & io)
{
    if (io.process_list_entries.empty())
        throw Exception(ErrorCodes::LOGICAL_ERROR, "The MetricsQL query has no process list entry");
    auto info = io.process_list_entries.front()->getQueryStatus()->getInfo(/* get_thread_list = */ false, /* get_profile_events = */ true);
    return static_cast<Int64>((*info.profile_counters)[ProfileEvents::MetricsQLSeriesFetched]);
}

/// Runs the query through `executeQuery`, so it is logged, listed and limited as any query.
std::vector<Result> runQuery(const ContextMutablePtr & context, const StorageID & time_series_table, const Request & request, Int64 & series_fetched)
{
    /// The SQL is generated by the server, so it is parsed as ClickHouse SQL without parser limits, whatever the dialect.
    auto [ast, io] = executeQuery(
        makeSQL(time_series_table, request), context, QueryFlags{.parse_server_owned_query_without_limits = true}, QueryProcessingStage::Complete);
    std::vector<Result> series;
    try
    {
        PullingPipelineExecutor executor(io.pipeline);
        Block block;
        while (executor.pull(block))
            appendSeries(block, request.is_range, series);
        series_fetched = getSeriesFetched(io);
    }
    catch (...)
    {
        io.onException();
        throw;
    }
    finishExecutedQuery(io, {});
    return series;
}

}


MetricsQLHTTPAPI::Response MetricsQLHTTPAPI::handle(
    const ContextMutablePtr & context, const StorageID & time_series_table, bool is_range, const Params & query_params,
    const Params & body_params, Int64 now)
{
    RequestParamsReader reader{query_params, body_params};
    String query = reader.formValue("query");
    Response response;
    response.content_type = "application/json";

    try
    {
        if (query.empty())
            throw InvalidParamError("missing `query` arg");

        Int64 local_tz_offset = getLocalTimezoneOffset(context, now);
        Int64 ct = now / 1'000'000;
        Request request;
        try
        {
            request = makeRequest(reader, query);
            request.is_range = is_range;
            if (is_range)
            {
                request.start = getTime("start", reader.formValue("start"), ct - DEFAULT_STEP, now, local_tz_offset);
                request.end = getTime("end", reader.formValue("end"), ct, now, local_tz_offset);
                request.step = getDuration("step", reader.formValue("step"), DEFAULT_STEP);
            }
            else
            {
                request.time = getTime("time", reader.formValue("time"), ct, now, local_tz_offset);
                request.step = reader.optionalDuration("step");
            }
        }
        catch (const Exception & e)
        {
            throw InvalidParamError(e.message());
        }

        QueryResponse::Type type = is_range ? QueryResponse::Type::Matrix : getInstantQueryType(context, query);
        Int64 series_fetched = 0;
        auto series = runQuery(context, time_series_table, request, series_fetched);
        switch (type)
        {
            case QueryResponse::Type::Vector:
                writeQueryResponse(response.body, series, series_fetched);
                break;
            case QueryResponse::Type::Matrix:
                writeQueryRangeResponse(response.body, series, series_fetched);
                break;
            case QueryResponse::Type::Export:
                response.content_type = "application/stream+json; charset=utf-8";
                writeExportPromAPIResponse(response.body, series);
                break;
        }
    }
    catch (const Exception & e)
    {
        /// VictoriaMetrics answers 400 for bad parameters and parse errors, and 422 for the other errors of the query.
        response.status = (dynamic_cast<const InvalidParamError *>(&e) || e.code() == ErrorCodes::SYNTAX_ERROR) ? 400 : 422;
        response.content_type = "application/json";
        response.body.clear();
        writePrometheusErrorResponse(response.body, response.status, e.message());
        LOG_DEBUG(getLogger("MetricsQLHTTPAPI"), "Error executing MetricsQL query {}: {}", query, e.displayText());
    }
    return response;
}

}

}
