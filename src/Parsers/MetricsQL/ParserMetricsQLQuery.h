#pragma once

#include <Core/Field.h>
#include <Parsers/IParserBase.h>


namespace DB
{

/// Parses a MetricsQL query (the query language of VictoriaMetrics) and transforms it into
/// "SELECT * FROM metricsqlQuery('database_name', 'table_name', 'metricsql_query', evaluation_time)".
///
/// Even when the dialect is disabled, this parser still parses SET queries,
/// so that `SET dialect = 'clickhouse'` always works and users cannot lock themselves out.
class ParserMetricsQLQuery final : public IParserBase
{
public:
    ParserMetricsQLQuery(const String & database_name_, const String & table_name_, const Field & evaluation_time_, bool feature_enabled_);

    [[nodiscard]] const char * getName() const override { return "MetricsQL Statement"; }

    /// MetricsQL is parsed from the raw text by its own grammar, which has tokens such as `=~` that
    /// the SQL lexer rejects; the SQL tokens are only used here to find the end of the statement.
    [[nodiscard]] bool consumesRawText() const override { return true; }

protected:
    bool parseImpl(Pos & pos, ASTPtr & node, Expected & expected) override;

private:
    String database_name;
    String table_name;
    Field evaluation_time;
    bool feature_enabled;
};

}
