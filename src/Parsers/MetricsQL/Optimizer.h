#pragma once

#include <Parsers/MetricsQL/AST.h>


/// Ported from VictoriaMetrics `metricsql` v0.87.6 `optimizer.go` (Apache-2.0), github.com/VictoriaMetrics/metricsql.
namespace DB::MetricsQL
{

/// `Optimize`: adds the label filters both sides of a binary operation share, e.g. `foo{a="b"} + bar` becomes
/// `foo{a="b"} + bar{a="b"}`. Returns a modified copy of `e` (or `e` itself if nothing applies).
/// `use_fma` is passed to `parse`, which the copy is made with.
ExprPtr optimize(const ExprPtr & e, bool use_fma);

/// `Clone`: a deep copy of `e`, made by parsing its canonical form.
ExprPtr clone(const Expr & e, bool use_fma);

/// `PushdownBinaryOpFilters`: a copy of `e` (one side of a binary operation) with `common_filters` pushed down into it
/// where that doesn't change the result.
ExprPtr pushdownBinaryOpFilters(const ExprPtr & e, const LabelFilters & common_filters, bool use_fma);

/// `TrimFiltersByGroupModifier`: `lfs` as `on(...)` or `ignoring(...)` of `be` restricts them.
LabelFilters trimFiltersByGroupModifier(const LabelFilters & lfs, const BinaryOpExpr & be);

/// `getCommonLabelFilters`: the label filters every series of `e` is known to match.
LabelFilters getCommonLabelFilters(const Expr & e);

}
