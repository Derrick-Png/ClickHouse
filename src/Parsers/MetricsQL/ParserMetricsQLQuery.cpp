#include <Parsers/MetricsQL/ParserMetricsQLQuery.h>

#include <Parsers/ASTAsterisk.h>
#include <Parsers/ASTExpressionList.h>
#include <Parsers/ASTFunction.h>
#include <Parsers/ASTLiteral.h>
#include <Parsers/ASTSelectQuery.h>
#include <Parsers/ASTSelectWithUnionQuery.h>
#include <Parsers/ASTTablesInSelectQuery.h>
#include <Parsers/Access/ParserSetRoleQuery.h>
#include <Parsers/MetricsQL/Parser.h>
#include <Parsers/ParserSetQuery.h>
#include <Parsers/ParserTransactionControl.h>
#include <Parsers/Prometheus/PromQLStatementEndFinder.h>


namespace DB
{

namespace ErrorCodes
{
    extern const int INVALID_SETTING_VALUE;
    extern const int SUPPORT_IS_DISABLED;
    extern const int SYNTAX_ERROR;
}


ParserMetricsQLQuery::ParserMetricsQLQuery(
    const String & database_name_, const String & table_name_, const Field & evaluation_time_, bool feature_enabled_)
    : database_name(database_name_), table_name(table_name_), evaluation_time(evaluation_time_), feature_enabled(feature_enabled_)
{
}


bool ParserMetricsQLQuery::parseImpl(Pos & pos, ASTPtr & node, Expected & expected)
{
    /// As in `ParserPrometheusQuery`: SET is parsed only when the input unambiguously starts one,
    /// so a query over a metric named `set` keeps its meaning. It is parsed even when the dialect is disabled,
    /// so a session can always switch the dialect back.
    if (isCommittedToSetQuery(pos))
    {
        ParserSetRoleQuery set_role_p;
        if (set_role_p.parse(pos, node, expected))
            return true;
        ParserSetQuery set_p;
        if (set_p.parse(pos, node, expected))
            return true;
        ParserTransactionControl transaction_control_p;
        return transaction_control_p.parse(pos, node, expected);
    }

    if (!feature_enabled)
        throw Exception(ErrorCodes::SUPPORT_IS_DISABLED, "Support for MetricsQL dialect is disabled (turn on setting 'enable_metricsql_dialect')");

    if (table_name.empty())
    {
        throw Exception(ErrorCodes::INVALID_SETTING_VALUE,
                        "The name of a TimeSeries table to use with metricsql dialect is not specified, use: SET metricsql_table = '...'");
    }

    const auto * begin = pos->begin;

    /// Find the end of the statement the way `ParserPrometheusQuery` does: MetricsQL has the same comment and string rules.
    const char * end = nullptr;
    PromQLStatementEndFinder end_finder(begin);
    for (Pos lookahead = pos; !end; ++lookahead)
    {
        if (lookahead->type == TokenType::ErrorMaxQuerySizeExceeded)
            return false;

        if (lookahead->isEnd())
            end = end_finder.find(lookahead->begin);
        else if (lookahead->type == TokenType::Semicolon)
        {
            const char * found = end_finder.find(lookahead->end);
            if (found != lookahead->end)
                end = found;
        }
    }

    while (!pos->isEnd() && pos->end <= end)
        ++pos;

    if (pos->begin != end || !(pos->isEnd() || pos->type == TokenType::Semicolon))
        throw Exception(ErrorCodes::SYNTAX_ERROR,
                        "Cannot find the end of the MetricsQL statement: a comment or a string literal in it confuses the SQL lexer");

    String query{begin, end};

    /// Check the syntax here to report syntax errors early; the table function parses the query again.
    /// `use_fma` only changes the values of constants folded with `^`, which don't matter here.
    MetricsQL::parse(query, /*use_fma=*/ true);

    auto select_query = make_intrusive<ASTSelectQuery>();

    auto select_list_exp = make_intrusive<ASTExpressionList>();
    select_list_exp->children.push_back(make_intrusive<ASTAsterisk>());
    select_query->setExpression(ASTSelectQuery::Expression::SELECT, select_list_exp);

    ASTs arguments;
    if (!database_name.empty())
        arguments.push_back(make_intrusive<ASTLiteral>(Field{database_name}));
    arguments.push_back(make_intrusive<ASTLiteral>(Field{table_name}));
    arguments.push_back(make_intrusive<ASTLiteral>(Field{query}));
    ASTPtr evaluation_time_ast;
    if (evaluation_time == Field("auto"))
        evaluation_time_ast = makeASTFunction("now64", make_intrusive<ASTLiteral>(Field{UInt64{3}}));
    else
        evaluation_time_ast = make_intrusive<ASTLiteral>(evaluation_time);
    arguments.push_back(evaluation_time_ast);
    auto table_function = makeASTFunction("metricsqlQuery", std::move(arguments));

    auto tables = make_intrusive<ASTTablesInSelectQuery>();
    auto table = make_intrusive<ASTTablesInSelectQueryElement>();
    auto table_exp = make_intrusive<ASTTableExpression>();
    table_exp->table_function = table_function;
    table_exp->children.emplace_back(table_exp->table_function);
    table->table_expression = table_exp;
    /// AST visitors traverse children, not members, so the table expression must be linked as a child too.
    table->children.push_back(table->table_expression);
    tables->children.push_back(table);
    select_query->setExpression(ASTSelectQuery::Expression::TABLES, tables);

    auto select_with_union_query = make_intrusive<ASTSelectWithUnionQuery>();
    auto list_of_selects = make_intrusive<ASTExpressionList>();
    list_of_selects->children.push_back(std::move(select_query));
    select_with_union_query->list_of_selects = list_of_selects;
    select_with_union_query->children.push_back(list_of_selects);

    node = select_with_union_query;
    return true;
}

}
