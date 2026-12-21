#pragma once

#include <base/types.h>

#include <bit>
#include <cmath>
#include <limits>
#include <utility>


/// Go's `math` package as it runs on amd64 (`GOAMD64=v1`), bit for bit.
/// Ported from the Go standard library `src/math` (BSD-3-Clause), Go 1.26.
///
/// `exp` and `log` are ports of `exp_amd64.s` and `log_amd64.s`, which Go uses on amd64 instead of its pure-Go code;
/// the rest are ports of the pure-Go functions. `exp_amd64.s` takes a different path on a CPU with AVX and FMA, so
/// `exp` and every function that reaches it take `use_fma`: pass true to reproduce Go on such a CPU, false otherwise.
/// Functions which are exact everywhere (`sqrt`, `floor`, `ceil`, `trunc`, `abs`, `copysign`) use the C++ library.
namespace DB::GoCompat
{

/// `math.Pi`, `math.Ln2`, `math.Ln10`, and `math.Ln2 / math.Ln10` as Go folds it (exactly, then rounded; the division of
/// the rounded values differs in the last bit).
constexpr Float64 pi = std::bit_cast<Float64>(UInt64{0x400921FB54442D18});
constexpr Float64 ln2 = std::bit_cast<Float64>(UInt64{0x3FE62E42FEFA39EF});
constexpr Float64 ln10 = std::bit_cast<Float64>(UInt64{0x40026BB1BBB55516});
constexpr Float64 ln2_div_ln10 = std::bit_cast<Float64>(UInt64{0x3FD34413509F79FF});

Float64 exp(Float64 x, bool use_fma);
Float64 log(Float64 x);
Float64 log2(Float64 x);
Float64 log10(Float64 x);
Float64 log1p(Float64 x);
Float64 pow(Float64 x, Float64 y, bool use_fma);
/// `math.Pow10(n)`.
Float64 pow10(Int64 n);

Float64 sin(Float64 x);
Float64 cos(Float64 x);
Float64 tan(Float64 x);
Float64 asin(Float64 x);
Float64 acos(Float64 x);
Float64 atan(Float64 x);
Float64 atan2(Float64 y, Float64 x);

Float64 sinh(Float64 x, bool use_fma);
Float64 cosh(Float64 x, bool use_fma);
Float64 tanh(Float64 x, bool use_fma);
Float64 asinh(Float64 x);
Float64 acosh(Float64 x);
Float64 atanh(Float64 x);

Float64 mod(Float64 x, Float64 y);
/// `math.Modf(f)`: the integer and the fractional part.
std::pair<Float64, Float64> modf(Float64 f);
/// `math.Frexp(f)`: the fraction in [0.5, 1) and the exponent.
std::pair<Float64, Int64> frexp(Float64 f);
Float64 ldexp(Float64 frac, Int64 exp);
Float64 round(Float64 x);

/// `math.Max` and `math.Min` (`dim_amd64.s`): NaN wins, and `max(+0, -0) = +0`, `min(+0, -0) = -0`.
Float64 max(Float64 x, Float64 y);
Float64 min(Float64 x, Float64 y);

inline Float64 sqrt(Float64 x) { return std::sqrt(x); }
inline Float64 floor(Float64 x) { return std::floor(x); }
inline Float64 ceil(Float64 x) { return std::ceil(x); }
inline Float64 trunc(Float64 x) { return std::trunc(x); }
inline Float64 abs(Float64 x) { return std::fabs(x); }
inline Float64 copysign(Float64 f, Float64 sign) { return std::copysign(f, sign); }

inline bool isNaN(Float64 f) { return f != f; }
/// `math.IsInf(f, sign)`: sign > 0 checks +Inf, sign < 0 checks -Inf, sign == 0 checks either.
inline bool isInf(Float64 f, int sign)
{
    return (sign >= 0 && f > std::numeric_limits<Float64>::max()) || (sign <= 0 && f < -std::numeric_limits<Float64>::max());
}
inline Float64 inf(int sign) { return sign >= 0 ? std::numeric_limits<Float64>::infinity() : -std::numeric_limits<Float64>::infinity(); }
/// `math.NaN()`: the bits `0x7FF8000000000001`.
inline Float64 nan() { return std::bit_cast<Float64>(UInt64{0x7FF8000000000001}); }
inline UInt64 float64bits(Float64 f) { return std::bit_cast<UInt64>(f); }
inline Float64 float64frombits(UInt64 b) { return std::bit_cast<Float64>(b); }

}
