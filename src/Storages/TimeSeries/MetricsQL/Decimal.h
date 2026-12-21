#pragma once

/// Ported from VictoriaMetrics `lib/decimal/decimal.go` (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0.
///
/// VictoriaMetrics stores sample values as decimals `v*10^e` (an `int64` mantissa and an `int16` exponent per block of
/// samples), so the values it reads back are the floats after `appendFloatToDecimal` and `appendDecimalToFloat`.

#include <base/types.h>

#include <bit>
#include <limits>
#include <span>
#include <utility>
#include <vector>


namespace DB::MetricsQL::Decimal
{

/// `staleNaNBits`: the Prometheus staleness mark.
inline constexpr UInt64 stale_nan_bits = 0x7ff0000000000002;

/// The special mantissas: `vInfPos`, `vInfNeg`, `vStaleNaN`, and the range of the ordinary ones, `vMin`..`vMax`.
inline constexpr Int64 v_inf_pos = std::numeric_limits<Int64>::max();
inline constexpr Int64 v_inf_neg = std::numeric_limits<Int64>::min();
inline constexpr Int64 v_stale_nan = std::numeric_limits<Int64>::max() - 1;
inline constexpr Int64 v_max = std::numeric_limits<Int64>::max() - 2;
inline constexpr Int64 v_min = std::numeric_limits<Int64>::min() + 1;

/// `StaleNaN`
inline const Float64 stale_nan = std::bit_cast<Float64>(stale_nan_bits);

/// `IsStaleNaN`
inline bool isStaleNaN(Float64 f)
{
    return std::bit_cast<UInt64>(f) == stale_nan_bits;
}

/// `IsStaleNaNInt64`
inline bool isStaleNaNInt64(Int64 i)
{
    return i == v_stale_nan;
}

/// `CalibrateScale`: calibrates `a` and `b` with the exponents `ae` and `be` in place and returns the resulting exponent.
Int16 calibrateScale(std::span<Int64> a, Int16 ae, std::span<Int64> b, Int16 be);

/// `AppendDecimalToFloat`: appends `v*10^e` for each `v` of `va` to `dst`.
void appendDecimalToFloat(std::vector<Float64> & dst, std::span<const Int64> va, Int16 e);

/// `AppendFloatToDecimal`: appends the mantissas of `src` with a common exponent to `dst` and returns the exponent.
Int16 appendFloatToDecimal(std::vector<Int64> & dst, std::span<const Float64> src);

/// `RoundToDecimalDigits`
Float64 roundToDecimalDigits(Float64 f, int digits);

/// `RoundToSignificantFigures`
Float64 roundToSignificantFigures(Float64 f, int digits);

/// `ToFloat`: `v*10^e`.
Float64 toFloat(Int64 v, Int16 e);

/// `FromFloat`: `f` as `v*10^e` with the smallest `v`. Doesn't work with NaNs other than the staleness mark.
std::pair<Int64, Int16> fromFloat(Float64 f);

}
