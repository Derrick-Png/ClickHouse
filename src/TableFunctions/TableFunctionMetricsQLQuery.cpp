#include <TableFunctions/TableFunctionMetricsQLQuery.h>

#include <Parsers/ASTFunction.h>


namespace DB
{

namespace ErrorCodes
{
    extern const int LOGICAL_ERROR;
}


template <bool over_range>
void TableFunctionMetricsQLQuery<over_range>::parseArguments(const ASTPtr & ast_function, ContextPtr context)
{
    const auto & args_func = ast_function->as<ASTFunction &>();

    if (!args_func.arguments)
        throw Exception(ErrorCodes::LOGICAL_ERROR, "Table function '{}' must have arguments.", name);

    auto & args = args_func.arguments->children;
    config = StorageMetricsQLQuery::getConfiguration(args, context, over_range);
}


template <bool over_range>
ColumnsDescription TableFunctionMetricsQLQuery<over_range>::getActualTableStructure(ContextPtr /* context */, bool /* is_insert_query */) const
{
    return StorageMetricsQLQuery::getColumns(over_range);
}


template <bool over_range>
StoragePtr TableFunctionMetricsQLQuery<over_range>::executeImpl(
    const ASTPtr & /* ast_function */,
    ContextPtr context,
    const String & table_name,
    ColumnsDescription /* cached_columns */,
    bool is_insert_query) const
{
    auto columns = getActualTableStructure(context, is_insert_query);
    auto res = std::make_shared<StorageMetricsQLQuery>(StorageID(getDatabaseName(), table_name), columns, config);
    res->startup();
    return res;
}


template class TableFunctionMetricsQLQuery</* over_range = */ false>;
template class TableFunctionMetricsQLQuery</* over_range = */ true>;

}
