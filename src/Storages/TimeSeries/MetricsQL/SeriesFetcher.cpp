#include <Storages/TimeSeries/MetricsQL/SeriesFetcher.h>

#include <Columns/ColumnArray.h>
#include <Columns/ColumnString.h>
#include <Columns/ColumnTuple.h>
#include <Columns/ColumnsNumber.h>
#include <Common/logger_useful.h>
#include <Common/quoteString.h>
#include <Core/Block.h>
#include <Interpreters/Context.h>
#include <Interpreters/DatabaseCatalog.h>
#include <Interpreters/InterpreterSelectQueryAnalyzer.h>
#include <Interpreters/SelectQueryOptions.h>
#include <Parsers/MetricsQL/AST.h>
#include <Parsers/ParserQuery.h>
#include <Parsers/Prometheus/PrometheusQueryParsingUtil.h>
#include <Parsers/Prometheus/TimeSeriesVersion.h>
#include <Parsers/parseQuery.h>
#include <Processors/Executors/PullingPipelineExecutor.h>
#include <Storages/StorageTimeSeries.h>
#include <Storages/TimeSeries/MetricsQL/Decimal.h>
#include <Storages/TimeSeries/MetricsQL/Dedup.h>

#include <algorithm>
#include <bit>
#include <unordered_map>


namespace DB
{

namespace ErrorCodes
{
    extern const int TOO_MANY_ROWS;
}

namespace MetricsQL
{

namespace
{

constexpr UInt64 STALE_NAN_BITS = 0x7ff0000000000002ULL;

/// A PromQL selector for `timeSeriesSelector` with the same meaning as one `or` branch of MetricsQL label filters.
/// `timeSeriesSelector` parses the selector as PromQL, which rejects a selector whose matchers all match the empty string,
/// so `__name__!=""` is added, as Prometheus remote read does: every series stored in VictoriaMetrics has a metric name.
String makeSelector(const std::vector<LabelFilter> & filters)
{
    String res = "{";
    for (const auto & filter : filters)
    {
        res += filter.label;
        if (filter.is_regexp)
            res += filter.is_negative ? "!~" : "=~";
        else
            res += filter.is_negative ? "!=" : "=";
        res += PrometheusQueryParsingUtil::quoteStringLiteral(filter.value);
        res += ',';
    }
    res += "__name__!=\"\"}";
    return res;
}

[[noreturn]] void throwTooManySeries(Int64 max_series)
{
    throw Exception(ErrorCodes::TOO_MANY_ROWS,
        "the number of matching timeseries exceeds {}; either narrow down the search or increase -search.maxUniqueTimeseries", max_series);
}

}


SeriesFetcher::SeriesFetcher(ContextPtr context_, StorageID time_series_storage_id_, std::shared_ptr<const EvalSettings> settings_)
    : context(std::move(context_)), time_series_storage_id(std::move(time_series_storage_id_)), settings(std::move(settings_))
{
}


std::vector<FetchedSeries> SeriesFetcher::fetch(const SearchQuery & query)
{
    auto time_series_storage = storagePtrToTimeSeries(DatabaseCatalog::instance().getTable(time_series_storage_id, context));
    const bool bucketed = time_series_storage->getVersion() >= TimeSeriesVersion::MIN_WITH_BUCKETED_SAMPLES;

    /// The series of all the branches, by name: a series matching several branches is returned once.
    std::unordered_map<String, size_t> index_by_key;
    std::vector<FetchedSeries> result;
    Int64 total_samples = 0;

    for (const auto & filters : query.label_filterss)
    {
        String sql = fmt::format(
            "SELECT timeSeriesIdToTags(id) AS tags, "
            "arrayMap(s -> (toUnixTimestamp64Milli(toDateTime64(s.1, 3)), toFloat64(s.2)), timeSeriesGroupArray({})) AS samples "
            "FROM timeSeriesSelector({}, {}, {}, fromUnixTimestamp64Milli({}, 'UTC'), fromUnixTimestamp64Milli({}, 'UTC'), {}) "
            "GROUP BY id",
            bucketed ? "samples" : "timestamp, value",
            quoteString(time_series_storage_id.getDatabaseName()),
            quoteString(time_series_storage_id.getTableName()),
            quoteString(makeSelector(filters)),
            query.min_timestamp,
            query.max_timestamp,
            quoteString(bucketed ? "samples" : "timestamp_and_value"));
        if (query.max_series > 0)
            sql += fmt::format(" LIMIT {}", query.max_series + 1);

        ParserQuery parser(sql.data() + sql.size());
        ASTPtr ast = parseQuery(parser, sql, 0, DBMS_DEFAULT_MAX_PARSER_DEPTH, DBMS_DEFAULT_MAX_PARSER_BACKTRACKS);

        LOG_TEST(getLogger("MetricsQL"), "Fetching series: {}", sql);

        InterpreterSelectQueryAnalyzer interpreter(ast, context, SelectQueryOptions{});
        auto io = interpreter.execute();
        PullingPipelineExecutor executor(io.pipeline);
        Block block;
        while (executor.pull(block))
        {
            const auto & tags_column = assert_cast<const ColumnArray &>(*block.getByPosition(0).column->convertToFullColumnIfConst());
            const auto & tags_tuple = assert_cast<const ColumnTuple &>(tags_column.getData());
            const auto & tag_names = assert_cast<const ColumnString &>(tags_tuple.getColumn(0));
            const auto & tag_values = assert_cast<const ColumnString &>(tags_tuple.getColumn(1));
            const auto & tags_offsets = tags_column.getOffsets();

            const auto & samples_column = assert_cast<const ColumnArray &>(*block.getByPosition(1).column->convertToFullColumnIfConst());
            const auto & samples_tuple = assert_cast<const ColumnTuple &>(samples_column.getData());
            const auto & sample_timestamps = assert_cast<const ColumnInt64 &>(samples_tuple.getColumn(0)).getData();
            const auto & sample_values = assert_cast<const ColumnFloat64 &>(samples_tuple.getColumn(1)).getData();
            const auto & samples_offsets = samples_column.getOffsets();

            for (size_t row = 0; row < block.rows(); ++row)
            {
                FetchedSeries series;
                for (size_t i = tags_offsets[row - 1]; i < tags_offsets[row]; ++i)
                    series.metric_name.addTag(tag_names.getDataAt(i), tag_values.getDataAt(i));
                series.metric_name.sortTagsCanonical();

                String key = series.metric_name.key();
                if (index_by_key.contains(key))
                    continue;

                size_t samples_begin = samples_offsets[row - 1];
                size_t samples_end = samples_offsets[row];
                Int64 samples = static_cast<Int64>(samples_end - samples_begin);
                if (settings->max_samples_per_series > 0 && samples > settings->max_samples_per_series)
                    throw Exception(ErrorCodes::TOO_MANY_ROWS,
                        "cannot process more than {} samples per series; either increase -search.maxSamplesPerSeries "
                        "or reduce time range for the query", settings->max_samples_per_series);
                total_samples += samples;
                if (settings->max_samples_per_query > 0 && total_samples > settings->max_samples_per_query)
                    throw Exception(ErrorCodes::TOO_MANY_ROWS,
                        "cannot select more than -search.maxSamplesPerQuery={} samples; possible solutions: increase the -search.maxSamplesPerQuery; "
                        "reduce time range for the query; use more specific label filters in order to select fewer series",
                        settings->max_samples_per_query);

                series.timestamps.reserve(samples);
                series.values.reserve(samples);
                for (size_t i = samples_begin; i < samples_end; ++i)
                {
                    Float64 value = sample_values[i];
                    /// VictoriaMetrics stores no NaN except staleness markers.
                    if (std::isnan(value) && std::bit_cast<UInt64>(value) != STALE_NAN_BITS)
                        continue;
                    /// VictoriaMetrics stores values as decimals (`lib/decimal`); each value is converted on its own here,
                    /// which equals the conversion of a block of values of similar magnitude.
                    if (!std::isnan(value))
                    {
                        auto [mantissa, exponent] = Decimal::fromFloat(value);
                        value = Decimal::toFloat(mantissa, exponent);
                    }
                    series.timestamps.push_back(sample_timestamps[i]);
                    series.values.push_back(value);
                }
                deduplicateSamples(series.timestamps, series.values, settings->dedup_min_scrape_interval);

                index_by_key.emplace(std::move(key), result.size());
                result.push_back(std::move(series));
                if (query.max_series > 0 && static_cast<Int64>(result.size()) > query.max_series)
                    throwTooManySeries(query.max_series);
            }
        }
    }

    std::sort(result.begin(), result.end(), [](const FetchedSeries & a, const FetchedSeries & b) { return metricNameLess(a.metric_name, b.metric_name); });
    return result;
}

}

}
