#include <Storages/TimeSeries/MetricsQL/MetricsQLHTTPAPI.h>

#include <Common/DateLUT.h>
#include <Common/DateLUTImpl.h>
#include <Common/Exception.h>
#include <Common/logger_useful.h>
#include <Core/Settings.h>
#include <Interpreters/Context.h>
#include <Storages/TimeSeries/MetricsQL/QueryRunner.h>
#include <Storages/TimeSeries/MetricsQL/RequestParams.h>
#include <Storages/TimeSeries/MetricsQL/ResponseWriter.h>
#include <Storages/TimeSeries/MetricsQL/TimeParsing.h>

#include <optional>


namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int SYNTAX_ERROR;
}

namespace Setting
{
    extern const SettingsString metricsql_timezone;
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

/// The offset of the `vmselect` host zone at the current time, seconds east of UTC (`timeutil.GetLocalTimezoneOffsetNsecs`).
Int64 getLocalTimezoneOffset(const ContextPtr & context, Int64 now)
{
    const String & zone = context->getSettingsRef()[Setting::metricsql_timezone];
    const auto & lut = DateLUT::instance(zone.empty() ? "UTC" : zone);
    return lut.timezoneOffset(static_cast<time_t>(now / 1'000'000'000));
}

QueryRequest makeRequest(const RequestParamsReader & reader, const String & query, Int64 now)
{
    QueryRequest request;
    request.query = query;
    request.now = now / 1'000'000;
    request.no_cache = getBool(reader.formValue("nocache"));
    request.optimize_repeated_binary_op_subexprs = getBool(reader.formValue("optimize_repeated_binary_op_subexprs"));
    request.round_digits = getRoundDigits(reader.formValue("round_digits"));
    request.max_lookback = reader.optionalDuration("max_lookback");
    request.latency_offset = reader.optionalDuration("latency_offset");
    request.extra_filters = getExtraTagFilters([&](std::string_view name, bool from_query_string) { return reader.getAll(name, from_query_string); });
    return request;
}

}


MetricsQLHTTPAPI::Response MetricsQLHTTPAPI::handle(
    const ContextPtr & context, const StorageID & time_series_table, bool is_range, const Params & query_params, const Params & body_params, Int64 now)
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
        QueryResponse result;
        if (is_range)
        {
            QueryRequest request;
            try
            {
                request = makeRequest(reader, query, now);
                request.start = getTime("start", reader.formValue("start"), ct - DEFAULT_STEP, now, local_tz_offset);
                request.end = getTime("end", reader.formValue("end"), ct, now, local_tz_offset);
                request.step = getDuration("step", reader.formValue("step"), DEFAULT_STEP);
            }
            catch (const Exception & e)
            {
                throw InvalidParamError(e.message());
            }
            result = runRangeQuery(context, time_series_table, request);
        }
        else
        {
            QueryRequest request;
            try
            {
                request = makeRequest(reader, query, now);
                request.time = getTime("time", reader.formValue("time"), ct, now, local_tz_offset);
                request.step = reader.optionalDuration("step");
            }
            catch (const Exception & e)
            {
                throw InvalidParamError(e.message());
            }
            result = runInstantQuery(context, time_series_table, request);
        }

        switch (result.type)
        {
            case QueryResponse::Type::Vector:
                writeQueryResponse(response.body, result.series, result.series_fetched);
                break;
            case QueryResponse::Type::Matrix:
                writeQueryRangeResponse(response.body, result.series, result.series_fetched);
                break;
            case QueryResponse::Type::Export:
                response.content_type = "application/stream+json; charset=utf-8";
                writeExportPromAPIResponse(response.body, result.series);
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
