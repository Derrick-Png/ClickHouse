#pragma once

#include <Storages/StorageMetricsQLQuery.h>
#include <TableFunctions/ITableFunction.h>


namespace DB
{

/// Table function metricsqlQuery('mydb', 'my_ts_table', 'metricsql_query', evaluation_time) evaluates a MetricsQL query at one time.
/// Table function metricsqlQueryRange('mydb', 'my_ts_table', 'metricsql_query', start_time, end_time, step) evaluates it over a range of times.
/// The time series table can be specified either as two arguments 'mydb', 'my_ts_table', or one argument mydb.my_ts_table, or just 'my_ts_table'.
template <bool over_range>
class TableFunctionMetricsQLQuery : public ITableFunction
{
public:
    static constexpr auto name = over_range ? "metricsqlQueryRange" : "metricsqlQuery";

    String getName() const override { return name; }

private:
    void parseArguments(const ASTPtr & ast_function, ContextPtr context) override;

    StoragePtr executeImpl(
        const ASTPtr & ast_function,
        ContextPtr context,
        const std::string & table_name,
        ColumnsDescription cached_columns,
        bool is_insert_query) const override;

    ColumnsDescription getActualTableStructure(ContextPtr context, bool is_insert_query) const override;

    const char * getStorageEngineName() const override
    {
        /// Technically it's MetricsQLQuery but it doesn't register itself
        return "";
    }

    StorageMetricsQLQuery::Configuration config;
};

}
