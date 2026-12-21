/// Ported from the Go standard library `src/math` (BSD-3-Clause), Go 1.26: `exp_amd64.s`, `log_amd64.s`, `dim_amd64.s`,
/// and the pure-Go `pow.go`, `log10.go`, `log1p.go`, `sin.go`, `tan.go`, `trig_reduce.go`, `asin.go`, `atan.go`,
/// `atan2.go`, `sinh.go`, `tanh.go`, `asinh.go`, `acosh.go`, `atanh.go`, `mod.go`, `modf.go`, `frexp.go`, `ldexp.go`,
/// `pow10.go`, `floor.go` (`Round`) and `bits.go`. The order of operations is Go's, so the results are bit-identical.

#include <Parsers/MetricsQL/GoCompat/Math.h>

#include <cmath>


namespace DB::GoCompat
{

namespace
{

constexpr UInt64 mask = 0x7FF;
constexpr UInt64 shift = 64 - 11 - 1;
constexpr Int64 bias = 1023;
constexpr UInt64 sign_mask = UInt64{1} << 63;
constexpr UInt64 frac_mask = (UInt64{1} << shift) - 1;
constexpr UInt64 uvone = 0x3FF0000000000000;
constexpr UInt64 uvinf = 0x7FF0000000000000;


/// Constant expressions which Go evaluates exactly before rounding to `float64`; computing them in `double` can differ
/// in the last bit (e.g. `1 / Ln10`), so their bits are taken from Go.
constexpr Float64 pi_div_2 = std::bit_cast<Float64>(UInt64{0x3FF921FB54442D18});
constexpr Float64 pi_div_4 = std::bit_cast<Float64>(UInt64{0x3FE921FB54442D18});
constexpr Float64 three_pi_div_4 = std::bit_cast<Float64>(UInt64{0x4002D97C7F3321D2});
constexpr Float64 four_div_pi = std::bit_cast<Float64>(UInt64{0x3FF45F306DC9C883});
constexpr Float64 inv_ln10 = std::bit_cast<Float64>(UInt64{0x3FDBCB7B1526E50E});
constexpr Float64 inv_ln2 = std::bit_cast<Float64>(UInt64{0x3FF71547652B82FE});

inline bool signbit(Float64 x)
{
    return (float64bits(x) & sign_mask) != 0;
}

/// Go's `<<` and `>>` on `uint64`: a count of 64 or more gives 0.
inline UInt64 shl(UInt64 x, UInt64 n)
{
    return n >= 64 ? 0 : x << n;
}

inline UInt64 shr(UInt64 x, UInt64 n)
{
    return n >= 64 ? 0 : x >> n;
}

std::pair<Float64, Int64> normalize(Float64 x)
{
    constexpr Float64 smallest_normal = 2.2250738585072014e-308;
    if (std::fabs(x) < smallest_normal)
        return {x * 4503599627370496.0, -52};
    return {x, 0};
}

/// `CVTSD2SL`: rounds to nearest, ties to even (the default `MXCSR` mode); out of range gives `0x80000000`.
Int32 cvtsd2sl(Float64 x)
{
    Float64 r = std::nearbyint(x);
    if (r >= -2147483648.0 && r <= 2147483647.0)
        return static_cast<Int32>(r);
    return std::numeric_limits<Int32>::min();
}

}


Float64 exp(Float64 x, bool use_fma)
{
    constexpr Float64 log2e = 1.4426950408889634073599246810018920;
    constexpr Float64 ln2u = 0.69314718055966295651160180568695068359375;
    constexpr Float64 ln2l = 0.28235290563031577122588448175013436025525412068e-12;
    constexpr Float64 overflow = 7.09782712893384e+02;
    constexpr Float64 c0 = 0.5;
    constexpr Float64 c8 = 1.0;
    constexpr Float64 c16 = 2.0;
    constexpr Float64 c24 = 1.6666666666666666667e-1;
    constexpr Float64 c32 = 4.1666666666666666667e-2;
    constexpr Float64 c40 = 8.3333333333333333333e-3;
    constexpr Float64 c48 = 1.3888888888888888889e-3;
    constexpr Float64 c56 = 1.9841269841269841270e-4;
    constexpr Float64 c64 = 2.4801587301587301587e-5;

    UInt64 bits = float64bits(x);
    if ((bits & ~sign_mask) >= uvinf)
    {
        /// -Inf gives 0; NaN and +Inf are returned as is.
        if (bits == 0xFFF0000000000000)
            return 0;
        return x;
    }
    if (x > overflow)
        return float64frombits(uvinf);

    Int32 e = cvtsd2sl(log2e * x);
    Float64 k = static_cast<Float64>(e);
    Float64 x0 = x;
    Float64 x1;
    if (!use_fma)
    {
        x0 = x0 - ln2u * k;
        x0 = x0 - ln2l * k;
        x0 = x0 * 0.0625;
        x1 = c64 * x0;
        x1 = x1 + c56;
        x1 = x1 * x0;
        x1 = x1 + c48;
        x1 = x1 * x0;
        x1 = x1 + c40;
        x1 = x1 * x0;
        x1 = x1 + c32;
        x1 = x1 * x0;
        x1 = x1 + c24;
        x1 = x1 * x0;
        x1 = x1 + c0;
        x1 = x1 * x0;
        x1 = x1 + c8;
        x0 = x0 * x1;
        for (int i = 0; i < 4; ++i)
        {
            x1 = c16 + x0;
            x0 = x0 * x1;
        }
        x0 = x0 + c8;
    }
    else
    {
        x0 = std::fma(-k, ln2u, x0);
        x0 = std::fma(-k, ln2l, x0);
        x0 = x0 * 0.0625;
        x1 = c64;
        x1 = std::fma(x0, x1, c56);
        x1 = std::fma(x0, x1, c48);
        x1 = std::fma(x0, x1, c40);
        x1 = std::fma(x0, x1, c32);
        x1 = std::fma(x0, x1, c24);
        x1 = std::fma(x0, x1, c0);
        x1 = std::fma(x0, x1, c8);
        x0 = x0 * x1;
        for (int i = 0; i < 3; ++i)
        {
            x1 = x0 + c16;
            x0 = x0 * x1;
        }
        x1 = x0 + c16;
        x0 = std::fma(x1, x0, c8);
    }

    /// Return x0 * 2**e. The exponent is a 32-bit register here.
    Int32 b = e + 0x3FF;
    if (b <= 0)
    {
        if (b < -52)
            return 0;
        b += 0x3FE;
        x0 = x0 * float64frombits(static_cast<UInt64>(static_cast<UInt32>(b)) << 52);
        b = 1;
    }
    else if (b >= 0x7FF)
        return float64frombits(uvinf);
    return x0 * float64frombits(static_cast<UInt64>(static_cast<UInt32>(b)) << 52);
}


Float64 log(Float64 x)
{
    constexpr Float64 hsqrt2 = 7.07106781186547524401e-01;
    constexpr Float64 ln2hi = 6.93147180369123816490e-01;
    constexpr Float64 ln2lo = 1.90821492927058770002e-10;
    constexpr Float64 l1 = 6.666666666666735130e-01;
    constexpr Float64 l2 = 3.999999999940941908e-01;
    constexpr Float64 l3 = 2.857142874366239149e-01;
    constexpr Float64 l4 = 2.222219843214978396e-01;
    constexpr Float64 l5 = 1.818357216161805012e-01;
    constexpr Float64 l6 = 1.531383769920937332e-01;
    constexpr Float64 l7 = 1.479819860511658591e-01;

    UInt64 bits = float64bits(x);
    if ((bits & ~sign_mask) == 0)
        return float64frombits(0xFFF0000000000000);
    if (static_cast<Int64>(bits) < 0)
        return nan();
    if (bits >= uvinf)
        return x;

    Float64 f1 = float64frombits((bits & 0x000FFFFFFFFFFFFF) | 0x3FE0000000000000);
    Float64 k = static_cast<Float64>(static_cast<Int32>((bits >> 52) & 0x7FF) - 0x3FE);
    /// `CMPSD` with the predicate "not less than": `!(hsqrt2 < f1)`.
    Float64 x3 = !(hsqrt2 < f1) ? 1.0 : 0.0;
    k = k - x3;
    x3 = x3 + 1.0;
    f1 = f1 * x3;
    Float64 f = f1 - 1.0;
    Float64 s = f / (2.0 + f);
    Float64 s2 = s * s;
    Float64 s4 = s2 * s2;
    Float64 x6 = l7 * s4;
    x6 = x6 + l5;
    x6 = x6 * s4;
    x6 = x6 + l3;
    x6 = x6 * s4;
    x6 = x6 + l1;
    Float64 t1 = s2 * x6;
    x6 = l6 * s4;
    x6 = x6 + l4;
    x6 = x6 * s4;
    x6 = x6 + l2;
    Float64 t2 = s4 * x6;
    Float64 r = t1 + t2;
    Float64 hfsq = 0.5 * f;
    hfsq = hfsq * f;
    Float64 x0 = hfsq - (s * (r + hfsq) + ln2lo * k);
    x0 = x0 - f;
    return k * ln2hi - x0;
}


std::pair<Float64, Int64> frexp(Float64 f)
{
    if (f == 0)
        return {f, 0};
    if (isInf(f, 0) || isNaN(f))
        return {f, 0};
    auto [g, exp] = normalize(f);
    UInt64 x = float64bits(g);
    exp += static_cast<Int64>((x >> shift) & mask) - bias + 1;
    x &= ~(mask << shift);
    x |= static_cast<UInt64>(-1 + bias) << shift;
    return {float64frombits(x), exp};
}


Float64 ldexp(Float64 frac, Int64 exp)
{
    if (frac == 0)
        return frac;
    if (isInf(frac, 0) || isNaN(frac))
        return frac;
    auto [f, e] = normalize(frac);
    exp += e;
    UInt64 x = float64bits(f);
    exp += static_cast<Int64>((x >> shift) & mask) - bias;
    if (exp < -1075)
        return std::copysign(0.0, f);
    if (exp > 1023)
        return f < 0 ? inf(-1) : inf(1);
    Float64 m = 1;
    if (exp < -1022)
    {
        exp += 53;
        m = 1.0 / 9007199254740992.0;
    }
    x &= ~(mask << shift);
    x |= static_cast<UInt64>(exp + bias) << shift;
    return m * float64frombits(x);
}


std::pair<Float64, Float64> modf(Float64 f)
{
    Float64 integer = std::trunc(f);
    Float64 fractional = std::copysign(f - integer, f);
    return {integer, fractional};
}


Float64 log10(Float64 x)
{
    return log(x) * inv_ln10;
}


Float64 log2(Float64 x)
{
    auto [frac, exp] = frexp(x);
    if (frac == 0.5)
        return static_cast<Float64>(exp - 1);
    return log(frac) * inv_ln2 + static_cast<Float64>(exp);
}


Float64 log1p(Float64 x)
{
    constexpr Float64 sqrt2m1 = 4.142135623730950488017e-01;
    constexpr Float64 sqrt2halfm1 = -2.928932188134524755992e-01;
    constexpr Float64 small = 1.0 / (1 << 29);
    constexpr Float64 tiny = 1.0 / static_cast<Float64>(UInt64{1} << 54);
    constexpr Float64 two53 = static_cast<Float64>(UInt64{1} << 53);
    constexpr Float64 ln2hi = 6.93147180369123816490e-01;
    constexpr Float64 ln2lo = 1.90821492927058770002e-10;
    constexpr Float64 lp1 = 6.666666666666735130e-01;
    constexpr Float64 lp2 = 3.999999999940941908e-01;
    constexpr Float64 lp3 = 2.857142874366239149e-01;
    constexpr Float64 lp4 = 2.222219843214978396e-01;
    constexpr Float64 lp5 = 1.818357216161805012e-01;
    constexpr Float64 lp6 = 1.531383769920937332e-01;
    constexpr Float64 lp7 = 1.479819860511658591e-01;

    if (x < -1 || isNaN(x))
        return nan();
    if (x == -1)
        return inf(-1);
    if (isInf(x, 1))
        return inf(1);

    Float64 absx = std::fabs(x);
    Float64 f = 0;
    UInt64 iu = 0;
    Int64 k = 1;
    if (absx < sqrt2m1)
    {
        if (absx < small)
        {
            if (absx < tiny)
                return x;
            return x - x * x * 0.5;
        }
        if (x > sqrt2halfm1)
        {
            k = 0;
            f = x;
            iu = 1;
        }
    }
    Float64 c = 0;
    if (k != 0)
    {
        Float64 u;
        if (absx < two53)
        {
            u = 1.0 + x;
            iu = float64bits(u);
            k = static_cast<Int64>((iu >> 52) - 1023);
            if (k > 0)
                c = 1.0 - (u - x);
            else
                c = x - (u - 1.0);
            c /= u;
        }
        else
        {
            u = x;
            iu = float64bits(u);
            k = static_cast<Int64>((iu >> 52) - 1023);
            c = 0;
        }
        iu &= 0x000fffffffffffff;
        if (iu < 0x0006a09e667f3bcd)
        {
            u = float64frombits(iu | 0x3ff0000000000000);
        }
        else
        {
            ++k;
            u = float64frombits(iu | 0x3fe0000000000000);
            iu = (0x0010000000000000 - iu) >> 2;
        }
        f = u - 1.0;
    }
    Float64 hfsq = 0.5 * f * f;
    Float64 s;
    Float64 r;
    Float64 z;
    if (iu == 0)
    {
        if (f == 0)
        {
            if (k == 0)
                return 0;
            c += static_cast<Float64>(k) * ln2lo;
            return static_cast<Float64>(k) * ln2hi + c;
        }
        r = hfsq * (1.0 - 0.66666666666666666 * f);
        if (k == 0)
            return f - r;
        return static_cast<Float64>(k) * ln2hi - ((r - (static_cast<Float64>(k) * ln2lo + c)) - f);
    }
    s = f / (2.0 + f);
    z = s * s;
    r = z * (lp1 + z * (lp2 + z * (lp3 + z * (lp4 + z * (lp5 + z * (lp6 + z * lp7))))));
    if (k == 0)
        return f - (hfsq - s * (hfsq + r));
    return static_cast<Float64>(k) * ln2hi - ((hfsq - (s * (hfsq + r) + (static_cast<Float64>(k) * ln2lo + c))) - f);
}


namespace
{

bool isOddInt(Float64 x)
{
    if (std::fabs(x) >= 9007199254740992.0)
        return false;
    auto [xi, xf] = modf(x);
    return xf == 0 && (static_cast<Int64>(xi) & 1) == 1;
}

}

Float64 pow(Float64 x, Float64 y, bool use_fma)
{
    if (y == 0 || x == 1)
        return 1;
    if (y == 1)
        return x;
    if (isNaN(x) || isNaN(y))
        return nan();
    if (x == 0)
    {
        if (y < 0)
        {
            if (signbit(x) && isOddInt(y))
                return inf(-1);
            return inf(1);
        }
        if (y > 0)
        {
            if (signbit(x) && isOddInt(y))
                return x;
            return 0;
        }
    }
    else if (isInf(y, 0))
    {
        if (x == -1)
            return 1;
        if ((std::fabs(x) < 1) == isInf(y, 1))
            return 0;
        return inf(1);
    }
    else if (isInf(x, 0))
    {
        if (isInf(x, -1))
            return pow(1 / x, -y, use_fma);
        if (y < 0)
            return 0;
        if (y > 0)
            return inf(1);
    }
    else if (y == 0.5)
        return std::sqrt(x);
    else if (y == -0.5)
        return 1 / std::sqrt(x);

    auto [yi, yf] = modf(std::fabs(y));
    if (yf != 0 && x < 0)
        return nan();
    if (yi >= 9223372036854775808.0)
    {
        if (x == -1)
            return 1;
        if ((std::fabs(x) < 1) == (y > 0))
            return 0;
        return inf(1);
    }

    Float64 a1 = 1.0;
    Int64 ae = 0;

    if (yf != 0)
    {
        if (yf > 0.5)
        {
            yf--;
            yi++;
        }
        a1 = exp(yf * log(x), use_fma);
    }

    auto [x1, xe] = frexp(x);
    for (auto i = static_cast<Int64>(yi); i != 0; i >>= 1)
    {
        if (xe < -(1 << 12) || (1 << 12) < xe)
        {
            ae += xe;
            break;
        }
        if ((i & 1) == 1)
        {
            a1 *= x1;
            ae += xe;
        }
        x1 *= x1;
        xe <<= 1;
        if (x1 < .5)
        {
            x1 += x1;
            xe--;
        }
    }

    if (y < 0)
    {
        a1 = 1 / a1;
        ae = -ae;
    }
    return ldexp(a1, ae);
}


Float64 pow10(Int64 n)
{
    static constexpr Float64 pow10tab[] = {
        1e00, 1e01, 1e02, 1e03, 1e04, 1e05, 1e06, 1e07, 1e08, 1e09,
        1e10, 1e11, 1e12, 1e13, 1e14, 1e15, 1e16, 1e17, 1e18, 1e19,
        1e20, 1e21, 1e22, 1e23, 1e24, 1e25, 1e26, 1e27, 1e28, 1e29,
        1e30, 1e31,
    };
    static constexpr Float64 pow10postab32[] = {
        1e00, 1e32, 1e64, 1e96, 1e128, 1e160, 1e192, 1e224, 1e256, 1e288,
    };
    static constexpr Float64 pow10negtab32[] = {
        1e-00, 1e-32, 1e-64, 1e-96, 1e-128, 1e-160, 1e-192, 1e-224, 1e-256, 1e-288, 1e-320,
    };

    if (0 <= n && n <= 308)
        return pow10postab32[n / 32] * pow10tab[n % 32];
    if (-323 <= n && n <= 0)
        return pow10negtab32[-n / 32] / pow10tab[-n % 32];
    if (n > 0)
        return inf(1);
    return 0;
}


namespace
{

constexpr UInt64 reduce_threshold = UInt64{1} << 29;

constexpr UInt64 m_pi4[] = {
    0x0000000000000001,
    0x45f306dc9c882a53,
    0xf84eafa3ea69bb81,
    0xb6c52b3278872083,
    0xfca2c757bd778ac3,
    0x6e48dc74849ba5c0,
    0x0c925dd413a32439,
    0xfc3bd63962534e7d,
    0xd1046bea5d768909,
    0xd338e04d68befc82,
    0x7323ac7306a673e9,
    0x3908bf177bf25076,
    0x3ff12fffbc0b301f,
    0xde5e2316b414da3e,
    0xda6cfd9e4f96136e,
    0x9e8c7ecd3cbfd45a,
    0xea4f758fd7cbe2f6,
    0x7a0e73ef14a525d4,
    0xd7f6bf623f1aba10,
    0xac06608df8f6d757,
};

std::pair<UInt64, Float64> trigReduce(Float64 x)
{
    if (x < pi_div_4)
        return {0, x};
    UInt64 ix = float64bits(x);
    Int64 exp = static_cast<Int64>((ix >> shift) & mask) - bias - static_cast<Int64>(shift);
    ix &= ~(mask << shift);
    ix |= UInt64{1} << shift;
    UInt64 digit = static_cast<UInt64>(exp + 61) / 64;
    UInt64 bitshift = static_cast<UInt64>(exp + 61) % 64;
    UInt64 z0 = shl(m_pi4[digit], bitshift) | shr(m_pi4[digit + 1], 64 - bitshift);
    UInt64 z1 = shl(m_pi4[digit + 1], bitshift) | shr(m_pi4[digit + 2], 64 - bitshift);
    UInt64 z2 = shl(m_pi4[digit + 2], bitshift) | shr(m_pi4[digit + 3], 64 - bitshift);
    UInt64 z2hi = static_cast<UInt64>((static_cast<unsigned __int128>(z2) * ix) >> 64);
    unsigned __int128 z1prod = static_cast<unsigned __int128>(z1) * ix;
    UInt64 z1hi = static_cast<UInt64>(z1prod >> 64);
    auto z1lo = static_cast<UInt64>(z1prod);
    UInt64 z0lo = z0 * ix;
    UInt64 lo = z1lo + z2hi;
    UInt64 c = lo < z1lo ? 1 : 0;
    UInt64 hi = z0lo + z1hi + c;
    UInt64 j = hi >> 61;
    hi = hi << 3 | lo >> 61;
    auto lz = static_cast<UInt64>(std::countl_zero(hi));
    UInt64 e = static_cast<UInt64>(bias) - (lz + 1);
    hi = shl(hi, lz + 1) | shr(lo, 64 - (lz + 1));
    hi >>= 64 - shift;
    hi |= e << shift;
    Float64 z = float64frombits(hi);
    if ((j & 1) == 1)
    {
        j++;
        j &= 7;
        z--;
    }
    return {j, z * pi_div_4};
}

constexpr Float64 pi4a = 7.85398125648498535156e-1;
constexpr Float64 pi4b = 3.77489470793079817668e-8;
constexpr Float64 pi4c = 2.69515142907905952645e-15;

constexpr Float64 sin_coef[] = {
    1.58962301576546568060e-10,
    -2.50507477628578072866e-8,
    2.75573136213857245213e-6,
    -1.98412698295895385996e-4,
    8.33333333332211858878e-3,
    -1.66666666666666307295e-1,
};

constexpr Float64 cos_coef[] = {
    -1.13585365213876817300e-11,
    2.08757008419747316778e-9,
    -2.75573141792967388112e-7,
    2.48015872888517045348e-5,
    -1.38888888888730564116e-3,
    4.16666666666665929218e-2,
};

/// The reduction shared by `sin`, `cos` and `tan` for x below `reduce_threshold`.
std::pair<UInt64, Float64> reduceSmall(Float64 x, bool mod8)
{
    auto j = static_cast<UInt64>(x * four_div_pi);
    auto y = static_cast<Float64>(j);
    if ((j & 1) == 1)
    {
        j++;
        y++;
    }
    if (mod8)
        j &= 7;
    Float64 z = ((x - y * pi4a) - y * pi4b) - y * pi4c;
    return {j, z};
}

Float64 sinPoly(Float64 z, Float64 zz)
{
    return z + z * zz * ((((((sin_coef[0] * zz) + sin_coef[1]) * zz + sin_coef[2]) * zz + sin_coef[3]) * zz + sin_coef[4]) * zz + sin_coef[5]);
}

Float64 cosPoly(Float64 zz)
{
    return 1.0 - 0.5 * zz
        + zz * zz * ((((((cos_coef[0] * zz) + cos_coef[1]) * zz + cos_coef[2]) * zz + cos_coef[3]) * zz + cos_coef[4]) * zz + cos_coef[5]);
}

}


Float64 cos(Float64 x)
{
    if (isNaN(x) || isInf(x, 0))
        return nan();
    bool sign = false;
    x = std::fabs(x);
    UInt64 j;
    Float64 z;
    if (x >= reduce_threshold)
        std::tie(j, z) = trigReduce(x);
    else
        std::tie(j, z) = reduceSmall(x, true);
    if (j > 3)
    {
        j -= 4;
        sign = !sign;
    }
    if (j > 1)
        sign = !sign;
    Float64 zz = z * z;
    Float64 y = (j == 1 || j == 2) ? sinPoly(z, zz) : cosPoly(zz);
    if (sign)
        y = -y;
    return y;
}


Float64 sin(Float64 x)
{
    if (x == 0 || isNaN(x))
        return x;
    if (isInf(x, 0))
        return nan();
    bool sign = false;
    if (x < 0)
    {
        x = -x;
        sign = true;
    }
    UInt64 j;
    Float64 z;
    if (x >= reduce_threshold)
        std::tie(j, z) = trigReduce(x);
    else
        std::tie(j, z) = reduceSmall(x, true);
    if (j > 3)
    {
        sign = !sign;
        j -= 4;
    }
    Float64 zz = z * z;
    Float64 y = (j == 1 || j == 2) ? cosPoly(zz) : sinPoly(z, zz);
    if (sign)
        y = -y;
    return y;
}


Float64 tan(Float64 x)
{
    static constexpr Float64 tan_p[] = {
        -1.30936939181383777646e4,
        1.15351664838587416140e6,
        -1.79565251976484877988e7,
    };
    static constexpr Float64 tan_q[] = {
        1.00000000000000000000e0,
        1.36812963470692954678e4,
        -1.32089234440210967447e6,
        2.50083801823357915839e7,
        -5.38695755929454629881e7,
    };

    if (x == 0 || isNaN(x))
        return x;
    if (isInf(x, 0))
        return nan();
    bool sign = false;
    if (x < 0)
    {
        x = -x;
        sign = true;
    }
    UInt64 j;
    Float64 z;
    if (x >= reduce_threshold)
        std::tie(j, z) = trigReduce(x);
    else
        std::tie(j, z) = reduceSmall(x, false);
    Float64 zz = z * z;
    Float64 y;
    if (zz > 1e-14)
        y = z + z * (zz * (((tan_p[0] * zz) + tan_p[1]) * zz + tan_p[2]) / ((((zz + tan_q[1]) * zz + tan_q[2]) * zz + tan_q[3]) * zz + tan_q[4]));
    else
        y = z;
    if ((j & 2) == 2)
        y = -1 / y;
    if (sign)
        y = -y;
    return y;
}


namespace
{

Float64 xatan(Float64 x)
{
    constexpr Float64 p0 = -8.750608600031904122785e-01;
    constexpr Float64 p1 = -1.615753718733365076637e+01;
    constexpr Float64 p2 = -7.500855792314704667340e+01;
    constexpr Float64 p3 = -1.228866684490136173410e+02;
    constexpr Float64 p4 = -6.485021904942025371773e+01;
    constexpr Float64 q0 = +2.485846490142306297962e+01;
    constexpr Float64 q1 = +1.650270098316988542046e+02;
    constexpr Float64 q2 = +4.328810604912902668951e+02;
    constexpr Float64 q3 = +4.853903996359136964868e+02;
    constexpr Float64 q4 = +1.945506571482613964425e+02;
    Float64 z = x * x;
    z = z * ((((p0 * z + p1) * z + p2) * z + p3) * z + p4) / (((((z + q0) * z + q1) * z + q2) * z + q3) * z + q4);
    z = x * z + x;
    return z;
}

Float64 satan(Float64 x)
{
    constexpr Float64 morebits = 6.123233995736765886130e-17;
    constexpr Float64 tan3pio8 = 2.41421356237309504880;
    if (x <= 0.66)
        return xatan(x);
    if (x > tan3pio8)
        return pi_div_2 - xatan(1 / x) + morebits;
    return pi_div_4 + xatan((x - 1) / (x + 1)) + 0.5 * morebits;
}

}


Float64 atan(Float64 x)
{
    if (x == 0)
        return x;
    if (x > 0)
        return satan(x);
    return -satan(-x);
}


Float64 asin(Float64 x)
{
    if (x == 0)
        return x;
    bool sign = false;
    if (x < 0)
    {
        x = -x;
        sign = true;
    }
    if (x > 1)
        return nan();
    Float64 temp = std::sqrt(1 - x * x);
    if (x > 0.7)
        temp = pi_div_2 - satan(temp / x);
    else
        temp = satan(x / temp);
    if (sign)
        temp = -temp;
    return temp;
}


Float64 acos(Float64 x)
{
    return pi_div_2 - asin(x);
}


Float64 atan2(Float64 y, Float64 x)
{
    if (isNaN(y) || isNaN(x))
        return nan();
    if (y == 0)
    {
        if (x >= 0 && !signbit(x))
            return std::copysign(0.0, y);
        return std::copysign(pi, y);
    }
    if (x == 0)
        return std::copysign(pi_div_2, y);
    if (isInf(x, 0))
    {
        if (isInf(x, 1))
        {
            if (isInf(y, 0))
                return std::copysign(pi_div_4, y);
            return std::copysign(0.0, y);
        }
        if (isInf(y, 0))
            return std::copysign(three_pi_div_4, y);
        return std::copysign(pi, y);
    }
    if (isInf(y, 0))
        return std::copysign(pi_div_2, y);
    Float64 q = atan(y / x);
    if (x < 0)
    {
        if (q <= 0)
            return q + pi;
        return q - pi;
    }
    return q;
}


Float64 sinh(Float64 x, bool use_fma)
{
    constexpr Float64 p0 = -0.6307673640497716991184787251e+6;
    constexpr Float64 p1 = -0.8991272022039509355398013511e+5;
    constexpr Float64 p2 = -0.2894211355989563807284660366e+4;
    constexpr Float64 p3 = -0.2630563213397497062819489e+2;
    constexpr Float64 q0 = -0.6307673640497716991212077277e+6;
    constexpr Float64 q1 = 0.1521517378790019070696485176e+5;
    constexpr Float64 q2 = -0.173678953558233699533450911e+3;

    bool sign = false;
    if (x < 0)
    {
        x = -x;
        sign = true;
    }
    Float64 temp;
    if (x > 21)
        temp = exp(x, use_fma) * 0.5;
    else if (x > 0.5)
    {
        Float64 ex = exp(x, use_fma);
        temp = (ex - 1 / ex) * 0.5;
    }
    else
    {
        Float64 sq = x * x;
        temp = (((p3 * sq + p2) * sq + p1) * sq + p0) * x;
        temp = temp / (((sq + q2) * sq + q1) * sq + q0);
    }
    if (sign)
        temp = -temp;
    return temp;
}


Float64 cosh(Float64 x, bool use_fma)
{
    x = std::fabs(x);
    if (x > 21)
        return exp(x, use_fma) * 0.5;
    Float64 ex = exp(x, use_fma);
    return (ex + 1 / ex) * 0.5;
}


Float64 tanh(Float64 x, bool use_fma)
{
    static constexpr Float64 tanh_p[] = {
        -9.64399179425052238628e-1,
        -9.92877231001918586564e1,
        -1.61468768441708447952e3,
    };
    static constexpr Float64 tanh_q[] = {
        1.12811678491632931402e2,
        2.23548839060100448583e3,
        4.84406305325125486048e3,
    };
    constexpr Float64 maxlog = 8.8029691931113054295988e+01;

    Float64 z = std::fabs(x);
    if (z > 0.5 * maxlog)
    {
        if (x < 0)
            return -1;
        return 1;
    }
    if (z >= 0.625)
    {
        Float64 s = exp(2 * z, use_fma);
        z = 1 - 2 / (s + 1);
        if (x < 0)
            z = -z;
    }
    else
    {
        if (x == 0)
            return x;
        Float64 s = x * x;
        z = x + x * s * ((tanh_p[0] * s + tanh_p[1]) * s + tanh_p[2]) / (((s + tanh_q[0]) * s + tanh_q[1]) * s + tanh_q[2]);
    }
    return z;
}


Float64 asinh(Float64 x)
{
    constexpr Float64 near_zero = 1.0 / (1 << 28);
    constexpr Float64 large = 1 << 28;
    if (isNaN(x) || isInf(x, 0))
        return x;
    bool sign = false;
    if (x < 0)
    {
        x = -x;
        sign = true;
    }
    Float64 temp;
    if (x > large)
        temp = log(x) + ln2;
    else if (x > 2)
        temp = log(2 * x + 1 / (std::sqrt(x * x + 1) + x));
    else if (x < near_zero)
        temp = x;
    else
        temp = log1p(x + x * x / (1 + std::sqrt(1 + x * x)));
    if (sign)
        temp = -temp;
    return temp;
}


Float64 acosh(Float64 x)
{
    constexpr Float64 large = 1 << 28;
    if (x < 1 || isNaN(x))
        return nan();
    if (x == 1)
        return 0;
    if (x >= large)
        return log(x) + ln2;
    if (x > 2)
        return log(2 * x - 1 / (x + std::sqrt(x * x - 1)));
    Float64 t = x - 1;
    return log1p(t + std::sqrt(2 * t + t * t));
}


Float64 atanh(Float64 x)
{
    constexpr Float64 near_zero = 1.0 / (1 << 28);
    if (x < -1 || x > 1 || isNaN(x))
        return nan();
    if (x == 1)
        return inf(1);
    if (x == -1)
        return inf(-1);
    bool sign = false;
    if (x < 0)
    {
        x = -x;
        sign = true;
    }
    Float64 temp;
    if (x < near_zero)
        temp = x;
    else if (x < 0.5)
    {
        temp = x + x;
        temp = 0.5 * log1p(temp + temp * x / (1 - x));
    }
    else
        temp = 0.5 * log1p((x + x) / (1 - x));
    if (sign)
        temp = -temp;
    return temp;
}


Float64 mod(Float64 x, Float64 y)
{
    if (y == 0 || isInf(x, 0) || isNaN(x) || isNaN(y))
        return nan();
    y = std::fabs(y);

    auto [yfr, yexp] = frexp(y);
    Float64 r = x;
    if (x < 0)
        r = -x;

    while (r >= y)
    {
        auto [rfr, rexp] = frexp(r);
        if (rfr < yfr)
            rexp = rexp - 1;
        r = r - ldexp(y, rexp - yexp);
    }
    if (x < 0)
        r = -r;
    return r;
}


Float64 round(Float64 x)
{
    UInt64 bits = float64bits(x);
    UInt64 e = (bits >> shift) & mask;
    if (e < static_cast<UInt64>(bias))
    {
        bits &= sign_mask;
        if (e == static_cast<UInt64>(bias - 1))
            bits |= uvone;
    }
    else if (e < static_cast<UInt64>(bias) + shift)
    {
        constexpr UInt64 half = UInt64{1} << (shift - 1);
        e -= static_cast<UInt64>(bias);
        bits += half >> e;
        bits &= ~(frac_mask >> e);
    }
    return float64frombits(bits);
}


Float64 max(Float64 x, Float64 y)
{
    UInt64 bx = float64bits(x);
    UInt64 by = float64bits(y);
    if (bx == uvinf || by == uvinf)
        return float64frombits(uvinf);
    UInt64 ax = bx & ~sign_mask;
    UInt64 ay = by & ~sign_mask;
    if (ax > uvinf || ay > uvinf)
        return nan();
    if ((ax | ay) == 0)
        return bx == sign_mask ? y : x;
    /// `MAXSD`: the first operand if it is greater, otherwise the second.
    return x > y ? x : y;
}


Float64 min(Float64 x, Float64 y)
{
    constexpr UInt64 uvneginf = 0xFFF0000000000000;
    UInt64 bx = float64bits(x);
    UInt64 by = float64bits(y);
    if (bx == uvneginf || by == uvneginf)
        return float64frombits(uvneginf);
    UInt64 ax = bx & ~sign_mask;
    UInt64 ay = by & ~sign_mask;
    if (ax > uvinf || ay > uvinf)
        return nan();
    if ((ax | ay) == 0)
        return bx == sign_mask ? x : y;
    /// `MINSD`: the first operand if it is less, otherwise the second.
    return x < y ? x : y;
}

}
