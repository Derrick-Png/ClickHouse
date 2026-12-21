/// Ported from VictoriaMetrics `lib/decimal/decimal.go` and `lib/fastnum/fastnum.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0.
///
/// Go wraps `int16` and `int64` arithmetic on overflow; the casts below keep that where it can happen.

#include <Storages/TimeSeries/MetricsQL/Decimal.h>

#include <Parsers/MetricsQL/GoCompat/Convert.h>
#include <Parsers/MetricsQL/GoCompat/Math.h>

#include <cmath>


namespace DB::MetricsQL::Decimal
{

namespace
{

constexpr Int64 int64_max = std::numeric_limits<Int64>::max();

/// `float64(math.Ln2 / math.Ln10)`: Go computes the constant exactly, then rounds it; dividing the rounded constants
/// would give a different last bit.
const Float64 ln2_div_ln10 = std::bit_cast<Float64>(UInt64{0x3fd34413509f79ff});

/// `conversionPrecision`
constexpr Float64 conversion_precision = 1e12;

constexpr Int64 decimal_multipliers[] = {
    1, 10, 100, 1000, 10000, 100000, 1000000, 10000000, 100000000, 1000000000, 10000000000, 100000000000, 1000000000000,
    10000000000000, 100000000000000, 1000000000000000, 10000000000000000, 100000000000000000, 1000000000000000000};

Int16 sub16(Int16 a, Int16 b)
{
    return static_cast<Int16>(a - b);
}

Int64 mulWrap(Int64 a, Int64 b)
{
    return static_cast<Int64>(static_cast<UInt64>(a) * static_cast<UInt64>(b));
}

bool isSpecialValue(Int64 v)
{
    return v > v_max || v < v_min;
}

Int64 getDecimalMultiplier(UInt16 exp)
{
    if (exp >= std::size(decimal_multipliers))
        return 1;
    return decimal_multipliers[exp];
}

/// `fastnum.IsFloat64Zeros` and `IsFloat64Ones` compare bits, so -0 is not a zero.
bool isFloat64Data(std::span<const Float64> a, Float64 value)
{
    UInt64 bits = std::bit_cast<UInt64>(value);
    for (Float64 f : a)
    {
        if (std::bit_cast<UInt64>(f) != bits)
            return false;
    }
    return true;
}

bool isInt64Data(std::span<const Int64> a, Int64 value)
{
    for (Int64 v : a)
    {
        if (v != value)
            return false;
    }
    return true;
}

Int16 maxUpExponent(Int64 v)
{
    if (v == 0 || isSpecialValue(v))
    {
        /// Any exponent allowed for zeroes and special values.
        return 1024;
    }
    if (v == std::numeric_limits<Int64>::min())
    {
        /// Handle corner case for v=-1<<63
        return 0;
    }
    if (v < 0)
        v = -v;
    for (int e = 18; e >= 1; --e)
    {
        if (v <= int64_max / decimal_multipliers[e])
            return static_cast<Int16>(e);
    }
    return 0;
}

Float64 specialValueToFloat(Int64 v)
{
    if (v == v_inf_pos)
        return std::numeric_limits<Float64>::infinity();
    if (v == v_inf_neg)
        return -std::numeric_limits<Float64>::infinity();
    return stale_nan;
}

std::pair<Int64, Int16> getDecimalAndScale(UInt64 u)
{
    Int16 scale = 0;
    while (u >= (UInt64{1} << 55))
    {
        /// Remove trailing garbage bits left after float64->uint64 conversion,
        /// since float64 contains only 53 significant bits.
        u /= 10;
        ++scale;
    }
    if (u % 10 != 0)
        return {static_cast<Int64>(u), scale};
    /// Minimize v by converting trailing zeros to scale.
    u /= 10;
    ++scale;
    while (u != 0 && u % 10 == 0)
    {
        u /= 10;
        ++scale;
    }
    return {static_cast<Int64>(u), scale};
}

std::pair<Int64, Int16> positiveFloatToDecimalSlow(Float64 f)
{
    /// Slow path for floating point numbers.
    Int16 scale = 0;
    Float64 prec = conversion_precision;
    if (f > 1e6 || f < 1e-6)
    {
        /// Normalize f, so it is in the small range suitable for the next loop.
        if (f > 1e6)
        {
            /// Increase conversion precision for big numbers.
            prec = 1e15;
        }
        auto [_, exp] = GoCompat::frexp(f);
        /// Bound the exponent according to https://en.wikipedia.org/wiki/Double-precision_floating-point_format
        if (exp < -1022)
            exp = -1022;
        else if (exp > 1023)
            exp = 1023;
        scale = static_cast<Int16>(GoCompat::float64ToInt64(static_cast<Float64>(exp) * ln2_div_ln10));
        f *= GoCompat::pow10(-static_cast<Int64>(scale));
    }

    /// Multiply f by 100 until the fractional part becomes too small comparing to integer part.
    while (f < prec)
    {
        auto [x, frac] = GoCompat::modf(f);
        if (frac * prec < x)
        {
            f = x;
            break;
        }
        if ((1 - frac) * prec < x)
        {
            f = x + 1;
            break;
        }
        f *= 100;
        scale = static_cast<Int16>(scale - 2);
    }
    UInt64 u = GoCompat::float64ToUInt64(f);
    if (u % 10 != 0)
        return {static_cast<Int64>(u), scale};

    /// Minimize u by converting trailing zero to scale.
    u /= 10;
    scale = static_cast<Int16>(scale + 1);
    return {static_cast<Int64>(u), scale};
}

std::pair<Int64, Int16> positiveFloatToDecimal(Float64 f)
{
    UInt64 u = GoCompat::float64ToUInt64(f);
    if (static_cast<Float64>(u) != f)
        return positiveFloatToDecimalSlow(f);
    /// Fast path for integers.
    if (u < (UInt64{1} << 55) && u % 10 != 0)
        return {static_cast<Int64>(u), 0};
    return getDecimalAndScale(u);
}

}


Int16 calibrateScale(std::span<Int64> a, Int16 ae, std::span<Int64> b, Int16 be)
{
    if (ae == be)
    {
        /// Fast path - exponents are equal.
        return ae;
    }
    if (a.empty())
        return be;
    if (b.empty())
        return ae;

    if (ae < be)
    {
        std::swap(a, b);
        std::swap(ae, be);
    }

    Int16 up_exp = sub16(ae, be);
    Int16 down_exp = 0;
    for (Int64 v : a)
    {
        Int16 max_up_exp = maxUpExponent(v);
        if (sub16(up_exp, max_up_exp) > down_exp)
            down_exp = sub16(up_exp, max_up_exp);
    }
    up_exp = sub16(up_exp, down_exp);

    if (up_exp > 0)
    {
        Int64 m = getDecimalMultiplier(static_cast<UInt16>(up_exp));
        for (auto & v : a)
        {
            if (isSpecialValue(v))
            {
                /// Do not take into account special values.
                continue;
            }
            v = mulWrap(v, m);
        }
    }
    if (down_exp > 0)
    {
        if (down_exp > 18)
        {
            for (auto & v : b)
            {
                if (isSpecialValue(v))
                    continue;
                v = 0;
            }
        }
        else
        {
            Int64 m = getDecimalMultiplier(static_cast<UInt16>(down_exp));
            for (auto & v : b)
            {
                if (isSpecialValue(v))
                    continue;
                v = v / m;
            }
        }
    }
    return static_cast<Int16>(be + down_exp);
}

void appendDecimalToFloat(std::vector<Float64> & dst, std::span<const Int64> va, Int16 e)
{
    if (isInt64Data(va, 0))
    {
        dst.insert(dst.end(), va.size(), 0.0);
        return;
    }
    if (e == 0)
    {
        if (isInt64Data(va, 1))
        {
            dst.insert(dst.end(), va.size(), 1.0);
            return;
        }
        for (Int64 v : va)
            dst.push_back(isSpecialValue(v) ? specialValueToFloat(v) : static_cast<Float64>(v));
        return;
    }

    /// Increase conversion precision for negative exponents by dividing by e10.
    if (e < 0)
    {
        Float64 e10 = GoCompat::pow10(-static_cast<Int64>(e));
        for (Int64 v : va)
            dst.push_back(isSpecialValue(v) ? specialValueToFloat(v) : static_cast<Float64>(v) / e10);
        return;
    }
    Float64 e10 = GoCompat::pow10(e);
    for (Int64 v : va)
        dst.push_back(isSpecialValue(v) ? specialValueToFloat(v) : static_cast<Float64>(v) * e10);
}

Int16 appendFloatToDecimal(std::vector<Int64> & dst, std::span<const Float64> src)
{
    if (src.empty())
        return 0;
    if (isFloat64Data(src, 0.0))
    {
        dst.insert(dst.end(), src.size(), 0);
        return 0;
    }
    if (isFloat64Data(src, 1.0))
    {
        dst.insert(dst.end(), src.size(), 1);
        return 0;
    }

    std::vector<Int64> va(src.size());
    std::vector<Int16> ea(src.size());

    /// Determine the minimum exponent across all src items.
    Int16 min_exp = std::numeric_limits<Int16>::max();
    for (size_t i = 0; i < src.size(); ++i)
    {
        auto [v, exp] = fromFloat(src[i]);
        va[i] = v;
        ea[i] = exp;
        if (exp < min_exp && !isSpecialValue(v))
            min_exp = exp;
    }

    /// Determine whether all the src items may be upscaled to minExp. If not, adjust minExp accordingly.
    Int16 down_exp = 0;
    for (size_t i = 0; i < va.size(); ++i)
    {
        Int16 up_exp = sub16(ea[i], min_exp);
        Int16 max_up_exp = maxUpExponent(va[i]);
        if (sub16(up_exp, max_up_exp) > down_exp)
            down_exp = sub16(up_exp, max_up_exp);
    }
    min_exp = static_cast<Int16>(min_exp + down_exp);

    /// Scale each item in src to minExp and append it to dst.
    dst.reserve(dst.size() + va.size());
    for (size_t i = 0; i < va.size(); ++i)
    {
        Int64 v = va[i];
        if (isSpecialValue(v))
        {
            /// There is no need in scaling special values.
            dst.push_back(v);
            continue;
        }
        Int16 adj_exp = sub16(ea[i], min_exp);
        while (adj_exp > 0)
        {
            v = mulWrap(v, 10);
            --adj_exp;
        }
        while (adj_exp < 0)
        {
            v /= 10;
            ++adj_exp;
        }
        dst.push_back(v);
    }
    return min_exp;
}

Float64 roundToDecimalDigits(Float64 f, int digits)
{
    if (isStaleNaN(f))
    {
        /// Do not modify stale nan mark value.
        return f;
    }
    if (digits <= -100 || digits >= 100)
        return f;
    Float64 m = GoCompat::pow10(digits);
    return GoCompat::round(f * m) / m;
}

Float64 roundToSignificantFigures(Float64 f, int digits)
{
    if (isStaleNaN(f))
    {
        /// Do not modify stale nan mark value.
        return f;
    }
    if (digits <= 0 || digits >= 18)
        return f;
    if (std::isnan(f) || std::isinf(f) || f == 0)
        return f;
    Int64 n = GoCompat::float64ToInt64(GoCompat::pow10(digits));
    bool is_negative = f < 0;
    if (is_negative)
        f = -f;
    auto [v, e] = positiveFloatToDecimal(f);
    if (v > v_max)
        v = v_max;
    Int64 rem = 0;
    while (v > n)
    {
        rem = v % 10;
        v /= 10;
        e = static_cast<Int16>(e + 1);
    }
    if (rem >= 5)
        ++v;
    if (is_negative)
        v = -v;
    return toFloat(v, e);
}

Float64 toFloat(Int64 v, Int16 e)
{
    if (isSpecialValue(v))
        return specialValueToFloat(v);
    Float64 f = static_cast<Float64>(v);
    /// Increase conversion precision for negative exponents by dividing by e10.
    if (e < 0)
        return f / GoCompat::pow10(-static_cast<Int64>(e));
    return f * GoCompat::pow10(e);
}

std::pair<Int64, Int16> fromFloat(Float64 f)
{
    if (f == 0)
        return {0, 0};
    if (isStaleNaN(f))
        return {v_stale_nan, 0};
    if (std::isinf(f))
        return {f > 0 ? v_inf_pos : v_inf_neg, 0};
    if (f > 0)
    {
        auto [v, e] = positiveFloatToDecimal(f);
        if (v > v_max)
            v = v_max;
        return {v, e};
    }
    auto [v, e] = positiveFloatToDecimal(-f);
    v = std::max(-v, v_min);
    return {v, e};
}

}
