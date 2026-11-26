#pragma once

#include <Parsers/MetricsQL/AST.h>

#include <string_view>


/// Ported from VictoriaMetrics `metricsql` v0.87.6 `parser.go` (Apache-2.0), github.com/VictoriaMetrics/metricsql.
namespace DB::MetricsQL
{

/// `Parse`: parses a MetricsQL query, expands its `WITH` templates (and the four built-in ones), removes parentheses,
/// folds constant subexpressions and checks the function names. Throws `SYNTAX_ERROR` with VictoriaMetrics' message.
///
/// Constant folding computes `^` with Go's `math.Pow`, which reaches Go's `math.Exp`, so `use_fma` selects the path
/// `exp` takes, as on the CPU of the VictoriaMetrics instance being reproduced (see `GoCompat::exp`).
ExprPtr parse(std::string_view s, bool use_fma);

}
