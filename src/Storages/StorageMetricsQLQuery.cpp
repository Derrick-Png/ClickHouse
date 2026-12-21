#include <Storages/StorageMetricsQLQuery.h>

#include <Columns/ColumnArray.h>
#include <Columns/ColumnDecimal.h>
#include <Columns/ColumnString.h>
#include <Columns/ColumnTuple.h>
#include <Columns/ColumnsNumber.h>
#include <Columns/ColumnsDateTime.h>
#include <Common/ProfileEvents.h>
#include <Core/ConstantValue.h>
#include <Core/Settings.h>
#include <DataTypes/DataTypeArray.h>
#include <DataTypes/DataTypeDateTime64.h>
#include <DataTypes/DataTypeLowCardinality.h>
#include <DataTypes/DataTypeString.h>
#include <DataTypes/DataTypeTuple.h>
#include <DataTypes/DataTypesNumber.h>
#include <Interpreters/Context.h>
#include <Interpreters/DatabaseCatalog.h>
#include <Interpreters/convertColumnToType.h>
#include <Common/FieldVisitorConvertToNumber.h>
#include <Interpreters/evaluateConstantExpression.h>
#include <Parsers/ASTFunction.h>
#include <Parsers/ASTIdentifier.h>
#include <Parsers/ASTLiteral.h>
#include <Parsers/Prometheus/parseTimeSeriesTypes.h>
#include <Processors/ISource.h>
#include <QueryPipeline/Pipe.h>
#include <Storages/StorageTimeSeries.h>
#include <Storages/TimeSeries/MetricsQL/QueryRunner.h>
#include <Storages/TimeSeries/MetricsQL/RequestParams.h>
#include <Storages/TimeSeries/checkTimeSeriesVersion.h>

#include <chrono>


namespace ProfileEvents
{
    extern const Event MetricsQLSeriesFetched;
}

namespace DB
{

namespace ErrorCodes
{
    extern const int BAD_ARGUMENTS;
    extern const int NUMBER_OF_ARGUMENTS_DOESNT_MATCH;
    extern const int SUPPORT_IS_DISABLED;
}

namespace Setting
{
    extern const SettingsBool enable_metricsql_dialect;
}

namespace
{

/// The scale of the timestamps MetricsQL works with: milliseconds.
constexpr UInt32 TIME_SCALE = 3;

String getStringConstArgument(const ASTPtr & arg, const ContextPtr & context, std::string_view arg_name)
{
    const auto value = evaluateConstantExpressionAsColumn(arg, context);
    if (!isStringOrFixedString(removeLowCardinalityAndNullable(value.getType())))
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Argument '{}' must be a literal with type String, got {}", arg_name, value.getType()->getName());
    if (value.isNull())
        throw Exception(ErrorCodes::BAD_ARGUMENTS, "Argument '{}' must be a literal with type String, got NULL", arg_name);
    return String(value.getDataAt());
}

DataTypePtr getTimestampType()
{
    return std::make_shared<DataTypeDateTime64>(TIME_SCALE, "UTC");
}

DataTypePtr getTagsType()
{
    return std::make_shared<DataTypeArray>(
        std::make_shared<DataTypeTuple>(DataTypes{std::make_shared<DataTypeString>(), std::make_shared<DataTypeString>()}));
}

void insertTags(const MetricsQL::MetricName & metric_name, IColumn & column)
{
    auto & tags_column = assert_cast<ColumnArray &>(column);
    auto & tuple = assert_cast<ColumnTuple &>(tags_column.getData());
    auto & names = assert_cast<ColumnString &>(tuple.getColumn(0));
    auto & values = assert_cast<ColumnString &>(tuple.getColumn(1));
    size_t num_tags = 0;
    if (!metric_name.metric_group.empty())
    {
        names.insertData("__name__", 8);
        values.insertData(metric_name.metric_group.data(), metric_name.metric_group.size());
        ++num_tags;
    }
    for (const auto & tag : metric_name.tags)
    {
        names.insertData(tag.key.data(), tag.key.size());
        values.insertData(tag.value.data(), tag.value.size());
        ++num_tags;
    }
    tags_column.getOffsets().push_back(tags_column.getOffsets().back() + num_tags);
}

MutableColumnPtr makeArrayOfPairs(MutableColumnPtr first, MutableColumnPtr second)
{
    MutableColumns elements;
    elements.push_back(std::move(first));
    elements.push_back(std::move(second));
    return ColumnArray::create(ColumnTuple::create(std::move(elements)), ColumnArray::ColumnOffsets::create());
}

/// Evaluates the query on the first call of `generate` and returns the whole result in one chunk, keeping the order of the series.
class MetricsQLSource final : public ISource
{
public:
    MetricsQLSource(SharedHeader header_, ContextPtr context_, StorageMetricsQLQuery::Configuration config_)
        : ISource(std::move(header_)), context(std::move(context_)), config(std::move(config_))
    {
    }

    String getName() const override { return "MetricsQLSource"; }

protected:
    Chunk generate() override
    {
        if (done)
            return {};
        done = true;

        MetricsQL::QueryRequest request;
        request.query = config.query;
        request.now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        request.no_cache = config.no_cache;
        request.round_digits = config.round_digits;
        request.max_lookback = config.max_lookback;
        request.latency_offset = config.latency_offset;
        request.optimize_repeated_binary_op_subexprs = config.optimize_repeated_binary_op_subexprs;
        request.extra_filters = config.extra_filters;

        MetricsQL::QueryResponse response;
        if (config.over_range)
        {
            request.start = config.start;
            request.end = config.end;
            request.step = config.step;
            response = MetricsQL::runRangeQuery(context, config.time_series_storage_id, request);
        }
        else
        {
            request.time = config.time;
            request.step = config.instant_step;
            response = MetricsQL::runInstantQuery(context, config.time_series_storage_id, request);
        }
        ProfileEvents::increment(ProfileEvents::MetricsQLSeriesFetched, response.series_fetched);

        const auto & header = getPort().getHeader();
        auto tags_column = makeArrayOfPairs(ColumnString::create(), ColumnString::create());
        MutableColumns all_columns;
        Names all_names;
        size_t num_rows = 0;

        if (config.over_range)
        {
            auto samples_column = makeArrayOfPairs(ColumnDateTime64::create(0, TIME_SCALE), ColumnFloat64::create());
            auto & samples_array = assert_cast<ColumnArray &>(*samples_column);
            auto & samples_tuple = assert_cast<ColumnTuple &>(samples_array.getData());
            auto & sample_timestamps = assert_cast<ColumnDateTime64 &>(samples_tuple.getColumn(0)).getData();
            auto & sample_values = assert_cast<ColumnFloat64 &>(samples_tuple.getColumn(1)).getData();
            for (const auto & series : response.series)
            {
                insertTags(series.metric_name, *tags_column);
                for (size_t i = 0; i < series.values.size(); ++i)
                {
                    sample_timestamps.push_back(DateTime64{series.timestamps[i]});
                    sample_values.push_back(series.values[i]);
                }
                samples_array.getOffsets().push_back(sample_values.size());
                ++num_rows;
            }
            all_names = {"tags", "samples"};
            all_columns.push_back(std::move(tags_column));
            all_columns.push_back(std::move(samples_column));
        }
        else
        {
            auto timestamp_column = ColumnDateTime64::create(0, TIME_SCALE);
            auto value_column = ColumnFloat64::create();
            for (const auto & series : response.series)
            {
                for (size_t i = 0; i < series.values.size(); ++i)
                {
                    insertTags(series.metric_name, *tags_column);
                    timestamp_column->getData().push_back(DateTime64{series.timestamps[i]});
                    value_column->getData().push_back(series.values[i]);
                    ++num_rows;
                }
            }
            all_names = {"tags", "timestamp", "value"};
            all_columns.push_back(std::move(tags_column));
            all_columns.push_back(std::move(timestamp_column));
            all_columns.push_back(std::move(value_column));
        }

        Columns columns;
        for (const auto & column_with_type : header)
        {
            auto it = std::find(all_names.begin(), all_names.end(), column_with_type.name);
            chassert(it != all_names.end());
            columns.push_back(std::move(all_columns[it - all_names.begin()]));
        }
        return Chunk{std::move(columns), num_rows};
    }

private:
    ContextPtr context;
    StorageMetricsQLQuery::Configuration config;
    bool done = false;
};

}


StorageMetricsQLQuery::Configuration StorageMetricsQLQuery::getConfiguration(ASTs & all_args, const ContextPtr & context, bool over_range)
{
    std::string_view function_name = over_range ? "metricsqlQueryRange" : "metricsqlQuery";

    /// Named arguments (`name = value`) are the request parameters; the others are positional.
    ASTs args;
    std::vector<std::pair<String, ASTPtr>> named_args;
    for (const auto & arg : all_args)
    {
        const auto * function = arg->as<ASTFunction>();
        if (function && function->name == "equals" && function->arguments && function->arguments->children.size() == 2)
        {
            if (const auto * name = function->arguments->children[0]->as<ASTIdentifier>())
            {
                named_args.emplace_back(name->name(), function->arguments->children[1]);
                continue;
            }
        }
        args.push_back(arg);
    }

    if (!context->getSettingsRef()[Setting::enable_metricsql_dialect])
        throw Exception(ErrorCodes::SUPPORT_IS_DISABLED,
            "Table function '{}' is experimental, turn on setting 'enable_metricsql_dialect' to use it", function_name);

    size_t min_num_args = 3 + over_range * 2;
    size_t max_num_args = 4 + over_range * 2;

    if ((args.size() < min_num_args) || (args.size() > max_num_args))
    {
        std::string_view expected_args = over_range ? "start_time, end_time, step" : "evaluation_time";
        throw Exception(ErrorCodes::NUMBER_OF_ARGUMENTS_DOESNT_MATCH,
                        "Table function '{}' requires {}..{} arguments: {}([database, ] time_series_table, metricsql_query, {})",
                        function_name, min_num_args, max_num_args, function_name, expected_args);
    }

    size_t argument_index = 0;
    StorageID time_series_storage_id = StorageID::createEmpty();

    if (args.size() == min_num_args)
    {
        /// metricsqlQuery( [my_db.]my_time_series_table, ... )
        if (const auto * id = args[argument_index]->as<ASTIdentifier>())
        {
            if (auto table_id = id->createTable())
            {
                time_series_storage_id = table_id->getTableId();
                ++argument_index;
            }
        }
    }

    if (time_series_storage_id.empty())
    {
        if (args.size() == min_num_args)
        {
            time_series_storage_id.table_name = getStringConstArgument(args[argument_index++], context, "table_name");
        }
        else
        {
            time_series_storage_id.database_name = getStringConstArgument(args[argument_index++], context, "database_name");
            time_series_storage_id.table_name = getStringConstArgument(args[argument_index++], context, "table_name");
        }
    }

    time_series_storage_id = context->resolveStorageID(time_series_storage_id);
    auto time_series_storage = storagePtrToTimeSeries(DatabaseCatalog::instance().getTable(time_series_storage_id, context));
    checkTimeSeriesVersionSupportedByPromQL(*time_series_storage);

    Configuration config;
    config.time_series_storage_id = std::move(time_series_storage_id);
    config.query = getStringConstArgument(args[argument_index++], context, "metricsql_query");
    config.over_range = over_range;

    if (over_range)
    {
        const auto start_time_value = evaluateConstantExpressionAsColumn(args[argument_index++], context);
        const auto end_time_value = evaluateConstantExpressionAsColumn(args[argument_index++], context);
        const auto step_value = evaluateConstantExpressionAsColumn(args[argument_index++], context);
        config.start = parseTimeSeriesTimestamp(resolveActiveAlternative(start_time_value), TIME_SCALE).value;
        config.end = parseTimeSeriesTimestamp(resolveActiveAlternative(end_time_value), TIME_SCALE).value;
        config.step = parseTimeSeriesDuration(resolveActiveAlternative(step_value), TIME_SCALE).value;
        if (config.step <= 0)
            throw Exception(ErrorCodes::BAD_ARGUMENTS, "Table function '{}' requires a positive step", function_name);
    }
    else
    {
        const auto time_value = evaluateConstantExpressionAsColumn(args[argument_index++], context);
        config.time = parseTimeSeriesTimestamp(resolveActiveAlternative(time_value), TIME_SCALE).value;
    }

    chassert(argument_index == args.size());

    auto number = [&](const ASTPtr & value)
    {
        return applyVisitor(FieldVisitorConvertToNumber<Int64>(), evaluateConstantExpressionAsLiteral(value, context)->as<ASTLiteral &>().value);
    };
    auto duration = [&](const ASTPtr & value)
    {
        return parseTimeSeriesDuration(resolveActiveAlternative(evaluateConstantExpressionAsColumn(value, context)), TIME_SCALE).value;
    };
    for (const auto & [name, value] : named_args)
    {
        if (name == "nocache")
            config.no_cache = number(value) != 0;
        else if (name == "round_digits")
            config.round_digits = static_cast<Int32>(std::clamp<Int64>(number(value), std::numeric_limits<Int32>::min(), std::numeric_limits<Int32>::max()));
        else if (name == "max_lookback")
            config.max_lookback = duration(value);
        else if (name == "latency_offset")
            config.latency_offset = duration(value);
        else if (name == "optimize_repeated_binary_op_subexprs")
            config.optimize_repeated_binary_op_subexprs = number(value) != 0;
        else if (name == "step" && !over_range)
            config.instant_step = duration(value);
        else if (name == "extra_filters")
        {
            /// Each selector adds its `or` branches, as each value of `extra_filters[]` does.
            const Field selectors = evaluateConstantExpressionAsLiteral(value, context)->as<ASTLiteral &>().value;
            for (const auto & selector : selectors.safeGet<Array>())
            {
                auto branches = MetricsQL::parseMetricSelector(selector.safeGet<String>());
                config.extra_filters.insert(config.extra_filters.end(), branches.begin(), branches.end());
            }
        }
        else
            throw Exception(ErrorCodes::BAD_ARGUMENTS,
                "Table function '{}' has no named argument '{}'; it accepts nocache, round_digits, max_lookback, latency_offset, "
                "optimize_repeated_binary_op_subexprs, extra_filters{}", function_name, name, over_range ? "" : " and step");
    }
    return config;
}


ColumnsDescription StorageMetricsQLQuery::getColumns(bool over_range)
{
    ColumnsDescription columns;
    columns.add(ColumnDescription{"tags", getTagsType()});
    if (over_range)
    {
        columns.add(ColumnDescription{
            "samples",
            std::make_shared<DataTypeArray>(std::make_shared<DataTypeTuple>(DataTypes{getTimestampType(), std::make_shared<DataTypeFloat64>()}))});
    }
    else
    {
        columns.add(ColumnDescription{"timestamp", getTimestampType()});
        columns.add(ColumnDescription{"value", std::make_shared<DataTypeFloat64>()});
    }
    return columns;
}


StorageMetricsQLQuery::StorageMetricsQLQuery(const StorageID & table_id_, const ColumnsDescription & columns_, const Configuration & config_)
    : StorageWithCommonVirtualColumns{table_id_}
    , config(config_)
{
    StorageInMemoryMetadata storage_metadata;
    storage_metadata.setColumns(columns_);
    storage_metadata.setVirtuals(createVirtuals());
    setInMemoryMetadata(storage_metadata);
}


VirtualColumnsDescription StorageMetricsQLQuery::createVirtuals()
{
    VirtualColumnsDescription desc;
    desc.addEphemeral("_table", std::make_shared<DataTypeLowCardinality>(std::make_shared<DataTypeString>()), "", VirtualsMaterializationPlace::Plan);
    desc.addEphemeral("_database", std::make_shared<DataTypeLowCardinality>(std::make_shared<DataTypeString>()), "", VirtualsMaterializationPlace::Plan);
    return desc;
}


Pipe StorageMetricsQLQuery::read(
    const Names & column_names,
    const StorageSnapshotPtr & storage_snapshot,
    SelectQueryInfo & /* query_info */,
    ContextPtr context,
    QueryProcessingStage::Enum /* processed_stage */,
    size_t /* max_block_size */,
    size_t /* num_streams */)
{
    auto header = std::make_shared<const Block>(storage_snapshot->getSampleBlockForColumns(column_names));
    return Pipe(std::make_shared<MetricsQLSource>(std::move(header), context, config));
}

}
