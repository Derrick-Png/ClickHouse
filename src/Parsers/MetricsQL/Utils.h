#pragma once

#include <Parsers/MetricsQL/AST.h>

#include <functional>
#include <memory>
#include <string_view>

namespace re2
{
class RE2;
}


/// Ported from VictoriaMetrics `metricsql` v0.87.6 `utils.go` and `regexp_cache.go` (Apache-2.0),
/// github.com/VictoriaMetrics/metricsql.
namespace DB::MetricsQL
{

/// `VisitAll`: calls `f` for every expression in `e`, children before their parent. `f` may modify the expression
/// it gets, as in Go. Modifiers (`ModifierExpr`) and durations (`DurationExpr`) are visited too.
void visitAll(Expr & e, const std::function<void(Expr &)> & f);

/// `IsLikelyInvalid`: whether `e` contains an implicit conversion which is invalid most of the time,
/// such as `rate(sum(foo))` or `sum(foo)[5m]`.
/// See https://docs.victoriametrics.com/victoriametrics/metricsql/#implicit-query-conversions
bool isLikelyInvalid(Expr & e);

/// `ExpandWithExprs`: the query with its `WITH` templates expanded, as text. Throws `SYNTAX_ERROR`.
String expandWithExprs(std::string_view q, bool use_fma);

/// `CompileRegexpAnchored`: compiles `^(?:re)$` with `re2`, which has the syntax of Go's `regexp` (RE2).
/// Throws `CANNOT_COMPILE_REGEXP` if `re` is invalid.
std::shared_ptr<const re2::RE2> compileRegexpAnchored(std::string_view re);
/// The error of compiling `^(?:re)$`, or an empty string if `re` is valid.
String checkRegexpAnchored(std::string_view re);

}
