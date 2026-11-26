#pragma once

#include <base/types.h>

#include <span>
#include <string_view>


/// The names MetricsQL knows: window (rollup), transform and aggregate functions, binary operators and their modifiers.
/// Ported from VictoriaMetrics `metricsql` v0.87.6 `rollup.go`, `transform.go`, `aggr.go`, `binary_op.go` and `utils.go`
/// (Apache-2.0), github.com/VictoriaMetrics/metricsql.
/// All checks of names ignore case with Go's `strings.ToLower` (non-ASCII letters included).
namespace DB::MetricsQL
{

struct FuncExpr;

/// `IsRollupFunc`.
bool isRollupFunc(std::string_view func_name);
/// `IsTransformFunc`. The empty name is `union`.
bool isTransformFunc(std::string_view func_name);
/// `IsAggrFunc`.
bool isAggrFunc(std::string_view func_name);
/// `IsSupportedFunction`.
bool isSupportedFunction(std::string_view func_name);
/// `GetRollupArgIdx`: the index of the argument of `fe` taking the rollup (series) argument, or -1 if `fe` isn't
/// a rollup function.
int getRollupArgIdx(const FuncExpr & fe);

/// `isAggrFuncModifier`: `by` or `without`.
bool isAggrFuncModifier(std::string_view s);

/// The binary operators, in lower case.
std::span<const std::string_view> binaryOps();
/// `isBinaryOp`.
bool isBinaryOp(std::string_view op);
/// `IsBinaryOpCmp`: `==`, `!=`, `>`, `<`, `>=`, `<=` (case matters, as in Go).
bool isBinaryOpCmp(std::string_view op);
/// `isBinaryOpLogicalSet`: `and`, `or`, `unless`.
bool isBinaryOpLogicalSet(std::string_view op);
/// `isSetOperator`: `and`, `or`, `unless`, `if`, `ifnot`, `default`.
bool isSetOperator(std::string_view op);
/// `binaryOpPriority`.
int binaryOpPriority(std::string_view op);
/// `isRightAssociativeBinaryOp`.
bool isRightAssociativeBinaryOp(std::string_view op);
/// `isBinaryOpGroupModifier`: `on` or `ignoring`.
bool isBinaryOpGroupModifier(std::string_view s);
/// `isBinaryOpJoinModifier`: `group_left` or `group_right`.
bool isBinaryOpJoinModifier(std::string_view s);
/// `isBinaryOpBoolModifier`.
bool isBinaryOpBoolModifier(std::string_view s);
/// `isBinaryOpFillModifier`: `fill`, `fill_left` or `fill_right`.
bool isBinaryOpFillModifier(std::string_view s);
/// `isPrefixModifier`.
bool isPrefixModifier(std::string_view s);
/// `isReservedBinaryOpIdent`.
bool isReservedBinaryOpIdent(std::string_view s);

/// `binaryOpEvalNumber`: `left op right` for two numbers, as constant folding computes it.
/// `use_fma` selects the path of Go's `math.Exp` which `^` reaches (see `GoCompat::exp`).
Float64 binaryOpEvalNumber(std::string_view op, Float64 left, Float64 right, bool is_bool, bool use_fma);

}
