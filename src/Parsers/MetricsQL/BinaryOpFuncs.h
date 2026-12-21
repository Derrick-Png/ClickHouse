#pragma once

#include <Parsers/MetricsQL/GoCompat/Math.h>


/// The arithmetic of MetricsQL binary operators on two numbers, shared by constant folding and the evaluator.
/// Ported from VictoriaMetrics `metricsql` v0.87.6 `binaryop/funcs.go` (Apache-2.0), github.com/VictoriaMetrics/metricsql.
namespace DB::MetricsQL::binaryop
{

/// `Eq`: NaN == NaN is true. See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/150 .
inline bool eq(Float64 left, Float64 right)
{
    if (GoCompat::isNaN(left))
        return GoCompat::isNaN(right);
    return left == right;
}

/// `Neq`.
inline bool neq(Float64 left, Float64 right)
{
    if (GoCompat::isNaN(left))
        return !GoCompat::isNaN(right);
    if (GoCompat::isNaN(right))
        return true;
    return left != right;
}

inline bool gt(Float64 left, Float64 right) { return left > right; }
inline bool lt(Float64 left, Float64 right) { return left < right; }
inline bool gte(Float64 left, Float64 right) { return left >= right; }
inline bool lte(Float64 left, Float64 right) { return left <= right; }

inline Float64 plus(Float64 left, Float64 right) { return left + right; }
inline Float64 minus(Float64 left, Float64 right) { return left - right; }
inline Float64 mul(Float64 left, Float64 right) { return left * right; }
inline Float64 div(Float64 left, Float64 right) { return left / right; }
inline Float64 mod(Float64 left, Float64 right) { return GoCompat::mod(left, right); }

/// `Pow`: NaN^any is NaN. See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/7359
inline Float64 pow(Float64 left, Float64 right, bool use_fma)
{
    if (GoCompat::isNaN(left))
        return GoCompat::nan();
    return GoCompat::pow(left, right, use_fma);
}

inline Float64 atan2(Float64 left, Float64 right) { return GoCompat::atan2(left, right); }

/// `Default`: right if left is NaN.
inline Float64 defaultOp(Float64 left, Float64 right) { return GoCompat::isNaN(left) ? right : left; }
/// `If`: left if right isn't NaN.
inline Float64 ifOp(Float64 left, Float64 right) { return GoCompat::isNaN(right) ? GoCompat::nan() : left; }
/// `Ifnot`: left if right is NaN.
inline Float64 ifnot(Float64 left, Float64 right) { return GoCompat::isNaN(right) ? left : GoCompat::nan(); }
/// `And`: left if neither is NaN.
inline Float64 andOp(Float64 left, Float64 right)
{
    if (GoCompat::isNaN(left) || GoCompat::isNaN(right))
        return GoCompat::nan();
    return left;
}
/// `Or`: the first non-NaN.
inline Float64 orOp(Float64 left, Float64 right) { return GoCompat::isNaN(left) ? right : left; }

}
