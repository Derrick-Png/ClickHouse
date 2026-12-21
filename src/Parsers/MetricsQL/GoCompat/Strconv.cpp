#include <Parsers/MetricsQL/GoCompat/Strconv.h>

#include <Parsers/MetricsQL/GoCompat/Convert.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>

#include <base/defines.h>

#include <fast_float/fast_float.h>

#include <bit>
#include <charconv>
#include <limits>


/// Ported from the Go standard library `strconv/quote.go`, `strconv/number.go`, `internal/strconv/atof.go`,
/// `internal/strconv/atoi.go` and `internal/strconv/ftoa.go` (BSD-3-Clause), Go 1.26, and from
/// `github.com/valyala/quicktemplate` `jsonstring.go` and `writer.go` (MIT).
/// The digits of floats come from `fast_float` and `std::to_chars`, which are correctly rounded as Go's own algorithms are;
/// the syntax checks and the layout of the output are Go's.

namespace DB::GoCompat
{

namespace
{

constexpr std::string_view lowerhex = "0123456789abcdef";

char lower(char c)
{
    return static_cast<char>(c | ('x' - 'X'));
}

/// `underscoreOK` from `internal/strconv/atoi.go`.
bool underscoreOK(std::string_view s)
{
    /// saw tracks the last character (class) we saw:
    /// ^ for beginning of number, 0 for a digit or base prefix, _ for an underscore, ! for none of the above.
    char saw = '^';
    size_t i = 0;

    if (!s.empty() && (s[0] == '-' || s[0] == '+'))
        s = s.substr(1);

    bool hex = false;
    if (s.size() >= 2 && s[0] == '0' && (lower(s[1]) == 'b' || lower(s[1]) == 'o' || lower(s[1]) == 'x'))
    {
        i = 2;
        saw = '0';
        hex = lower(s[1]) == 'x';
    }

    for (; i < s.size(); ++i)
    {
        if (('0' <= s[i] && s[i] <= '9') || (hex && 'a' <= lower(s[i]) && lower(s[i]) <= 'f'))
        {
            saw = '0';
            continue;
        }
        if (s[i] == '_')
        {
            if (saw != '0')
                return false;
            saw = '_';
            continue;
        }
        if (saw == '_')
            return false;
        saw = '!';
    }
    return saw != '_';
}

size_t commonPrefixLenIgnoreCase(std::string_view s, std::string_view prefix)
{
    size_t n = std::min(prefix.size(), s.size());
    for (size_t i = 0; i < n; ++i)
    {
        char c = s[i];
        if ('A' <= c && c <= 'Z')
            c += 'a' - 'A';
        if (c != prefix[i])
            return i;
    }
    return n;
}

/// `special` from `internal/strconv/atof.go`: `inf`, `infinity` (optionally signed) and `nan`.
bool special(std::string_view s, Float64 & f, size_t & n)
{
    if (s.empty())
        return false;
    int sign = 1;
    size_t nsign = 0;
    switch (s[0])
    {
        case '+':
        case '-':
            if (s[0] == '-')
                sign = -1;
            nsign = 1;
            s = s.substr(1);
            [[fallthrough]];
        case 'i':
        case 'I':
        {
            size_t k = commonPrefixLenIgnoreCase(s, "infinity");
            /// Anything longer than "inf" is ok, but if we don't have "infinity", only consume "inf".
            if (3 < k && k < 8)
                k = 3;
            if (k == 3 || k == 8)
            {
                f = sign > 0 ? std::numeric_limits<Float64>::infinity() : -std::numeric_limits<Float64>::infinity();
                n = nsign + k;
                return true;
            }
            break;
        }
        case 'n':
        case 'N':
            if (commonPrefixLenIgnoreCase(s, "nan") == 3)
            {
                f = std::bit_cast<Float64>(UInt64{0x7FF8000000000001});
                n = 3;
                return true;
            }
            break;
        default:
            break;
    }
    return false;
}

struct ReadFloatResult
{
    UInt64 mantissa = 0;
    int exp = 0;
    bool neg = false;
    bool trunc = false;
    bool hex = false;
    size_t i = 0;
    bool ok = false;
};

/// `readFloat` from `internal/strconv/atof.go`.
ReadFloatResult readFloat(std::string_view s)
{
    ReadFloatResult r;
    bool underscores = false;
    size_t & i = r.i;

    if (i >= s.size())
        return r;
    switch (s[i])
    {
        case '+':
            ++i;
            break;
        case '-':
            ++i;
            r.neg = true;
            break;
        default:
            break;
    }

    UInt64 base = 10;
    int max_mant_digits = 19; /// 10^19 fits in uint64
    char exp_char = 'e';
    if (i + 2 < s.size() && s[i] == '0' && lower(s[i + 1]) == 'x')
    {
        base = 16;
        max_mant_digits = 16; /// 16^16 fits in uint64
        i += 2;
        exp_char = 'p';
        r.hex = true;
    }
    bool sawdot = false;
    bool sawdigits = false;
    int nd = 0;
    int nd_mant = 0;
    int dp = 0;
    for (; i < s.size(); ++i)
    {
        char c = s[i];
        if (c == '_')
        {
            underscores = true;
            continue;
        }
        if (c == '.')
        {
            if (sawdot)
                break;
            sawdot = true;
            dp = nd;
            continue;
        }
        if ('0' <= c && c <= '9')
        {
            sawdigits = true;
            if (c == '0' && nd == 0)
            {
                /// ignore leading zeros
                --dp;
                continue;
            }
            ++nd;
            if (nd_mant < max_mant_digits)
            {
                r.mantissa *= base;
                r.mantissa += static_cast<UInt64>(c - '0');
                ++nd_mant;
            }
            else if (c != '0')
                r.trunc = true;
            continue;
        }
        if (base == 16 && 'a' <= lower(c) && lower(c) <= 'f')
        {
            sawdigits = true;
            ++nd;
            if (nd_mant < max_mant_digits)
            {
                r.mantissa *= 16;
                r.mantissa += static_cast<UInt64>(lower(c) - 'a' + 10);
                ++nd_mant;
            }
            else
                r.trunc = true;
            continue;
        }
        break;
    }
    if (!sawdigits)
        return r;
    if (!sawdot)
        dp = nd;

    if (base == 16)
    {
        dp *= 4;
        nd_mant *= 4;
    }

    if (i < s.size() && lower(s[i]) == exp_char)
    {
        ++i;
        if (i >= s.size())
            return r;
        int esign = 1;
        switch (s[i])
        {
            case '+':
                ++i;
                break;
            case '-':
                ++i;
                esign = -1;
                break;
            default:
                break;
        }
        if (i >= s.size() || s[i] < '0' || s[i] > '9')
            return r;
        int e = 0;
        for (; i < s.size() && (('0' <= s[i] && s[i] <= '9') || s[i] == '_'); ++i)
        {
            if (s[i] == '_')
            {
                underscores = true;
                continue;
            }
            if (e < 10000)
                e = e * 10 + (s[i] - '0');
        }
        dp += e * esign;
    }
    else if (base == 16)
    {
        /// Must have exponent.
        return r;
    }

    if (r.mantissa != 0)
        r.exp = dp - nd_mant;

    if (underscores && !underscoreOK(s.substr(0, i)))
        return r;

    r.ok = true;
    return r;
}

/// `atofHex` from `internal/strconv/atof.go` for `float64info`.
Float64 atofHex(UInt64 mantissa, int exp, bool neg, bool trunc, StrconvError & err)
{
    constexpr int mantbits = 52;
    constexpr int expbits = 11;
    constexpr int bias = -1023;
    constexpr int max_exp = (1 << expbits) + bias - 2;
    constexpr int min_exp = bias + 1;
    exp += mantbits; /// mantissa now implicitly divided by 2^mantbits.

    while (mantissa != 0 && mantissa >> (mantbits + 2) == 0)
    {
        mantissa <<= 1;
        --exp;
    }
    if (trunc)
        mantissa |= 1;
    while (mantissa >> (1 + mantbits + 2) != 0)
    {
        mantissa = mantissa >> 1 | (mantissa & 1);
        ++exp;
    }

    /// If exponent is too negative, denormalize in hopes of making it representable. (The -2 is for the rounding bits.)
    while (mantissa > 1 && exp < min_exp - 2)
    {
        mantissa = mantissa >> 1 | (mantissa & 1);
        ++exp;
    }

    /// Round using two bottom bits.
    UInt64 round = mantissa & 3;
    mantissa >>= 2;
    round |= mantissa & 1; /// round to even (round up if mantissa is odd)
    exp += 2;
    if (round == 3)
    {
        ++mantissa;
        if (mantissa == UInt64{1} << (1 + mantbits))
        {
            mantissa >>= 1;
            ++exp;
        }
    }

    if (mantissa >> mantbits == 0) /// Denormal or zero.
        exp = bias;
    if (exp > max_exp) /// infinity and range error
    {
        mantissa = UInt64{1} << mantbits;
        exp = max_exp + 1;
        err = StrconvError::Range;
    }

    UInt64 bits = mantissa & ((UInt64{1} << mantbits) - 1);
    bits |= static_cast<UInt64>((exp - bias) & ((1 << expbits) - 1)) << mantbits;
    if (neg)
        bits |= UInt64{1} << mantbits << expbits;
    return std::bit_cast<Float64>(bits);
}

/// `ParseUint` from `internal/strconv/atoi.go` with `bitSize` 64.
UInt64 parseUint(std::string_view s, int base, StrconvError & err)
{
    err = StrconvError::None;
    if (s.empty())
    {
        err = StrconvError::Syntax;
        return 0;
    }

    bool base0 = base == 0;
    std::string_view s0 = s;
    if (base == 0)
    {
        base = 10;
        if (s[0] == '0')
        {
            if (s.size() >= 3 && lower(s[1]) == 'b')
            {
                base = 2;
                s = s.substr(2);
            }
            else if (s.size() >= 3 && lower(s[1]) == 'o')
            {
                base = 8;
                s = s.substr(2);
            }
            else if (s.size() >= 3 && lower(s[1]) == 'x')
            {
                base = 16;
                s = s.substr(2);
            }
            else
            {
                base = 8;
                s = s.substr(1);
            }
        }
    }
    chassert(2 <= base && base <= 36);

    const UInt64 max_uint64 = std::numeric_limits<UInt64>::max();
    /// Cutoff is the smallest number such that cutoff*base > maxUint64.
    const UInt64 cutoff = max_uint64 / static_cast<UInt64>(base) + 1;
    const UInt64 max_val = max_uint64;

    bool underscores = false;
    UInt64 n = 0;
    for (char c : s)
    {
        UInt8 d;
        if (c == '_' && base0)
        {
            underscores = true;
            continue;
        }
        if ('0' <= c && c <= '9')
            d = static_cast<UInt8>(c - '0');
        else if ('a' <= lower(c) && lower(c) <= 'z')
            d = static_cast<UInt8>(lower(c) - 'a' + 10);
        else
        {
            err = StrconvError::Syntax;
            return 0;
        }

        if (d >= base)
        {
            err = StrconvError::Syntax;
            return 0;
        }

        if (n >= cutoff)
        {
            /// n*base overflows
            err = StrconvError::Range;
            return max_val;
        }
        n *= static_cast<UInt64>(base);

        /// Go also checks `n1 > maxVal`, which can't happen for `bitSize` 64.
        UInt64 n1 = n + d;
        if (n1 < n)
        {
            /// n+d overflows
            err = StrconvError::Range;
            return max_val;
        }
        n = n1;
    }

    if (underscores && !underscoreOK(s0))
    {
        err = StrconvError::Syntax;
        return 0;
    }
    return n;
}

bool validString(std::string_view s)
{
    while (!s.empty())
    {
        auto [r, width] = decodeRune(s);
        if (r == rune_error && width == 1)
            return false;
        s = s.substr(width);
    }
    return true;
}

bool unhex(char b, char32_t & v)
{
    if ('0' <= b && b <= '9')
        v = static_cast<char32_t>(b - '0');
    else if ('a' <= b && b <= 'f')
        v = static_cast<char32_t>(b - 'a' + 10);
    else if ('A' <= b && b <= 'F')
        v = static_cast<char32_t>(b - 'A' + 10);
    else
        return false;
    return true;
}

/// `UnquoteChar` from `strconv/quote.go`. Returns false for `ErrSyntax`.
bool unquoteChar(std::string_view & s, char quote, char32_t & value, bool & multibyte)
{
    multibyte = false;
    if (s.empty())
        return false;
    unsigned char c0 = static_cast<unsigned char>(s[0]);
    if (c0 == static_cast<unsigned char>(quote) && (quote == '\'' || quote == '"'))
        return false;
    if (c0 >= 0x80)
    {
        auto [r, size] = decodeRune(s);
        value = r;
        multibyte = true;
        s = s.substr(size);
        return true;
    }
    if (c0 != '\\')
    {
        value = c0;
        s = s.substr(1);
        return true;
    }

    /// hard case: c is backslash
    if (s.size() <= 1)
        return false;
    char c = s[1];
    s = s.substr(2);

    switch (c)
    {
        case 'a': value = '\a'; break;
        case 'b': value = '\b'; break;
        case 'f': value = '\f'; break;
        case 'n': value = '\n'; break;
        case 'r': value = '\r'; break;
        case 't': value = '\t'; break;
        case 'v': value = '\v'; break;
        case 'x':
        case 'u':
        case 'U':
        {
            size_t n = c == 'x' ? 2 : (c == 'u' ? 4 : 8);
            if (s.size() < n)
                return false;
            char32_t v = 0;
            for (size_t j = 0; j < n; ++j)
            {
                char32_t x;
                if (!unhex(s[j], x))
                    return false;
                v = v << 4 | x;
            }
            s = s.substr(n);
            if (c == 'x')
            {
                /// single-byte string, possibly not UTF-8
                value = v;
                break;
            }
            if (!validRune(v))
                return false;
            value = v;
            multibyte = true;
            break;
        }
        case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7':
        {
            char32_t v = static_cast<char32_t>(c - '0');
            if (s.size() < 2)
                return false;
            for (size_t j = 0; j < 2; ++j)
            {
                int x = s[j] - '0';
                if (x < 0 || x > 7)
                    return false;
                v = (v << 3) | static_cast<char32_t>(x);
            }
            s = s.substr(2);
            if (v > 255)
                return false;
            value = v;
            break;
        }
        case '\\':
            value = '\\';
            break;
        case '\'':
        case '"':
            if (c != quote)
                return false;
            value = static_cast<char32_t>(c);
            break;
        default:
            return false;
    }
    return true;
}

/// `appendEscapedRune` from `strconv/quote.go` with `ASCIIonly` and `graphicOnly` false.
void appendEscapedRune(String & buf, char32_t r, char quote)
{
    if (r == static_cast<char32_t>(quote) || r == '\\')
    {
        buf += '\\';
        buf += static_cast<char>(r);
        return;
    }
    if (isPrint(r))
    {
        appendRune(buf, r);
        return;
    }
    switch (r)
    {
        case '\a': buf += "\\a"; return;
        case '\b': buf += "\\b"; return;
        case '\f': buf += "\\f"; return;
        case '\n': buf += "\\n"; return;
        case '\r': buf += "\\r"; return;
        case '\t': buf += "\\t"; return;
        case '\v': buf += "\\v"; return;
        default: break;
    }
    if (r < ' ' || r == 0x7f)
    {
        buf += "\\x";
        buf += lowerhex[(r >> 4) & 0xF];
        buf += lowerhex[r & 0xF];
        return;
    }
    if (!validRune(r))
        r = 0xFFFD;
    if (r < 0x10000)
    {
        buf += "\\u";
        for (int s = 12; s >= 0; s -= 4)
            buf += lowerhex[(r >> s) & 0xF];
    }
    else
    {
        buf += "\\U";
        for (int s = 28; s >= 0; s -= 4)
            buf += lowerhex[(r >> s) & 0xF];
    }
}

/// `decimalSlice` of `internal/strconv`: the digits `d[0, nd)` of a number `0.d * 10^dp`.
struct Digits
{
    String d;
    int nd = 0;
    int dp = 0;
};

/// The digits of a finite `f` != 0: shortest (`sig_digits` < 0), as Go's Dragonbox gives, or rounded to `sig_digits`
/// significant digits with trailing zeros dropped, as Go's `fixedFtoa`/`bigFtoa` give.
void getDigits(Float64 f, int sig_digits, Digits & digs)
{
    String buf(sig_digits < 0 ? 64 : sig_digits + 32, '\0');
    std::to_chars_result res = sig_digits < 0
        ? std::to_chars(buf.data(), buf.data() + buf.size(), f, std::chars_format::scientific)
        : std::to_chars(buf.data(), buf.data() + buf.size(), f, std::chars_format::scientific, sig_digits - 1);
    chassert(res.ec == std::errc{});
    const char * p = buf.data();
    if (*p == '-')
        ++p;
    digs.d.clear();
    for (; p < res.ptr && *p != 'e'; ++p)
        if (*p != '.')
            digs.d += *p;
    while (!digs.d.empty() && digs.d.back() == '0')
        digs.d.pop_back();
    digs.nd = static_cast<int>(digs.d.size());
    int exp = 0;
    std::from_chars(p[1] == '+' ? p + 2 : p + 1, res.ptr, exp);
    digs.dp = exp + 1;
}

/// `fmtE` from `internal/strconv/ftoa.go`.
void fmtE(String & dst, bool neg, const Digits & d, int prec, char fmt)
{
    if (neg)
        dst += '-';

    char ch = d.nd != 0 ? d.d[0] : '0';
    dst += ch;

    if (prec > 0)
    {
        dst += '.';
        int i = 1;
        int m = std::min(d.nd, prec + 1);
        if (i < m)
        {
            dst.append(d.d, i, m - i);
            i = m;
        }
        for (; i <= prec; ++i)
            dst += '0';
    }

    dst += fmt;
    int exp = d.dp - 1;
    if (d.nd == 0) /// special case: 0 has exponent 0
        exp = 0;
    if (exp < 0)
    {
        ch = '-';
        exp = -exp;
    }
    else
        ch = '+';
    dst += ch;

    if (exp < 10)
    {
        dst += '0';
        dst += static_cast<char>(exp + '0');
    }
    else if (exp < 100)
    {
        dst += static_cast<char>(exp / 10 + '0');
        dst += static_cast<char>(exp % 10 + '0');
    }
    else
    {
        dst += static_cast<char>(exp / 100 + '0');
        dst += static_cast<char>(exp / 10 % 10 + '0');
        dst += static_cast<char>(exp % 10 + '0');
    }
}

/// `fmtF` from `internal/strconv/ftoa.go`.
void fmtF(String & dst, bool neg, const Digits & d, int prec)
{
    if (neg)
        dst += '-';

    if (d.dp > 0)
    {
        int m = std::min(d.nd, d.dp);
        dst.append(d.d, 0, m);
        for (; m < d.dp; ++m)
            dst += '0';
    }
    else
        dst += '0';

    if (prec > 0)
    {
        dst += '.';
        for (int i = 0; i < prec; ++i)
        {
            char ch = '0';
            int j = d.dp + i;
            if (0 <= j && j < d.nd)
                ch = d.d[j];
            dst += ch;
        }
    }
}

/// `formatDigits` from `internal/strconv/ftoa.go`.
void formatDigits(String & dst, bool shortest, bool neg, const Digits & digs, int prec, char fmt)
{
    switch (fmt)
    {
        case 'e':
        case 'E':
            fmtE(dst, neg, digs, prec, fmt);
            return;
        case 'f':
            fmtF(dst, neg, digs, prec);
            return;
        case 'g':
        case 'G':
        {
            /// trailing fractional zeros in 'e' form will be trimmed.
            int eprec = prec;
            if (eprec > digs.nd && digs.nd >= digs.dp)
                eprec = digs.nd;
            /// %e is used if the exponent from the conversion is less than -4 or greater than or equal to the precision.
            /// if precision was the shortest possible, use precision 6 for this decision.
            if (shortest)
                eprec = 6;
            int exp = digs.dp - 1;
            if (exp < -4 || exp >= eprec)
            {
                if (prec > digs.nd)
                    prec = digs.nd;
                fmtE(dst, neg, digs, prec - 1, static_cast<char>(fmt + 'e' - 'g'));
                return;
            }
            if (prec > digs.dp)
                prec = digs.nd;
            fmtF(dst, neg, digs, std::max(prec - digs.dp, 0));
            return;
        }
        default:
            dst += '%';
            dst += fmt;
    }
}

}


ParseFloatResult parseFloat(std::string_view s)
{
    Float64 special_value;
    size_t n;
    if (special(s, special_value, n))
    {
        if (n != s.size())
            return {0, StrconvError::Syntax};
        return {special_value, StrconvError::None};
    }

    ReadFloatResult r = readFloat(s);
    if (!r.ok || r.i != s.size())
        return {0, StrconvError::Syntax};

    if (r.hex)
    {
        StrconvError err = StrconvError::None;
        Float64 f = atofHex(r.mantissa, r.exp, r.neg, r.trunc, err);
        return {f, err};
    }

    /// The syntax is checked; `fast_float` gives the correctly rounded value, as Go's Eisel-Lemire and its exact fallback do.
    String digits;
    digits.reserve(s.size());
    for (char c : s.substr(s[0] == '+' || s[0] == '-' ? 1 : 0))
        if (c != '_')
            digits += c;
    Float64 f = 0;
    auto res = fast_float::from_chars(digits.data(), digits.data() + digits.size(), f);
    chassert(res.ptr == digits.data() + digits.size());
    StrconvError err = StrconvError::None;
    if (res.ec == std::errc::result_out_of_range && f != 0)
        err = StrconvError::Range;
    if (r.neg)
        f = -f;
    return {f, err};
}


ParseIntResult parseInt(std::string_view s, int base)
{
    if (s.empty())
        return {0, StrconvError::Syntax};

    bool neg = false;
    if (s[0] == '+')
        s = s.substr(1);
    else if (s[0] == '-')
    {
        s = s.substr(1);
        neg = true;
    }

    StrconvError err;
    UInt64 un = parseUint(s, base, err);
    if (err != StrconvError::None && err != StrconvError::Range)
        return {0, err};

    const UInt64 cutoff = UInt64{1} << 63;
    if (!neg && un >= cutoff)
        return {static_cast<Int64>(cutoff - 1), StrconvError::Range};
    if (neg && un > cutoff)
        return {std::numeric_limits<Int64>::min(), StrconvError::Range};
    Int64 res = static_cast<Int64>(un);
    if (neg)
        res = static_cast<Int64>(UInt64{0} - un);
    return {res, err};
}


ParseIntResult atoi(std::string_view s)
{
    if (!s.empty() && s.size() < 19)
    {
        /// Fast path for small integers that fit int type.
        std::string_view s0 = s;
        if (s[0] == '-' || s[0] == '+')
        {
            s = s.substr(1);
            if (s.empty())
                return {0, StrconvError::Syntax};
        }
        Int64 n = 0;
        for (char ch : s)
        {
            UInt8 d = static_cast<UInt8>(ch - '0');
            if (d > 9)
                return {0, StrconvError::Syntax};
            n = n * 10 + d;
        }
        if (s0[0] == '-')
            n = -n;
        return {n, StrconvError::None};
    }
    /// Slow path for invalid, big, or underscored integers.
    return parseInt(s, 10);
}


String numErrorText(std::string_view func, std::string_view s, StrconvError error)
{
    String res = "strconv.";
    res += func;
    res += ": parsing ";
    appendQuote(res, s);
    res += ": ";
    res += error == StrconvError::Range ? "value out of range" : "invalid syntax";
    return res;
}


std::optional<String> unquote(std::string_view in)
{
    if (in.size() < 2)
        return std::nullopt;
    char quote_char = in[0];
    size_t end_pos = in.find(quote_char, 1);
    if (end_pos == std::string_view::npos)
        return std::nullopt;
    size_t end = end_pos + 1; /// position after terminating quote; may be wrong if escape sequences are present

    switch (quote_char)
    {
        case '`':
        {
            /// `Unquote` rejects any data after the terminating quote.
            if (end != in.size())
                return std::nullopt;
            /// Carriage return characters ('\r') inside raw string literals are discarded from the raw string value.
            String out;
            for (size_t i = 1; i < end - 1; ++i)
                if (in[i] != '\r')
                    out += in[i];
            return out;
        }
        case '"':
        case '\'':
        {
            std::string_view literal = in.substr(0, end);
            /// Handle quoted strings without any escape sequences.
            if (literal.find('\\') == std::string_view::npos && literal.find('\n') == std::string_view::npos)
            {
                bool valid;
                std::string_view body = in.substr(1, end - 2);
                if (quote_char == '"')
                    valid = validString(body);
                else
                {
                    auto [r, n] = decodeRune(body);
                    valid = 1 + n + 1 == end && (r != rune_error || n != 1);
                }
                if (valid)
                {
                    if (end != in.size())
                        return std::nullopt;
                    return String(body);
                }
            }

            /// Handle quoted strings with escape sequences.
            String buf;
            std::string_view rest = in.substr(1);
            while (!rest.empty() && rest[0] != quote_char)
            {
                /// Process the next character, rejecting any unescaped newline characters which are invalid.
                bool is_newline = rest[0] == '\n';
                char32_t r;
                bool multibyte;
                if (!unquoteChar(rest, quote_char, r, multibyte) || is_newline)
                    return std::nullopt;

                if (r < 0x80 || !multibyte)
                    buf += static_cast<char>(r);
                else
                    appendRune(buf, r);

                /// Single quoted strings must be a single character.
                if (quote_char == '\'')
                    break;
            }

            /// Verify that the string ends with a terminating quote.
            if (!(!rest.empty() && rest[0] == quote_char))
                return std::nullopt;
            rest = rest.substr(1);
            if (!rest.empty())
                return std::nullopt;
            return buf;
        }
        default:
            return std::nullopt;
    }
}


void appendQuote(String & dst, std::string_view s)
{
    dst.reserve(dst.size() + s.size() + 2);
    dst += '"';
    while (!s.empty())
    {
        auto [r, width] = decodeRune(s);
        if (width == 1 && r == rune_error)
        {
            dst += "\\x";
            dst += lowerhex[static_cast<unsigned char>(s[0]) >> 4];
            dst += lowerhex[static_cast<unsigned char>(s[0]) & 0xF];
            s = s.substr(1);
            continue;
        }
        appendEscapedRune(dst, r, '"');
        s = s.substr(width);
    }
    dst += '"';
}


String quote(std::string_view s)
{
    String res;
    appendQuote(res, s);
    return res;
}


void appendFloat(String & dst, Float64 f, char fmt, int prec)
{
    UInt64 bits = std::bit_cast<UInt64>(f);
    bool neg = bits >> 63 != 0;
    UInt64 exp = (bits >> 52) & 0x7FF;
    UInt64 mant = bits & ((UInt64{1} << 52) - 1);

    if (exp == 0x7FF)
    {
        dst += mant != 0 ? "NaN" : (neg ? "-Inf" : "+Inf");
        return;
    }

    bool shortest = prec < 0;
    Digits digs;
    if (exp == 0 && mant == 0)
    {
        formatDigits(dst, shortest, neg, digs, prec, fmt);
        return;
    }

    if (shortest)
    {
        getDigits(f, -1, digs);
        switch (fmt)
        {
            case 'e':
            case 'E':
                prec = std::max(digs.nd - 1, 0);
                break;
            case 'f':
                prec = std::max(digs.nd - digs.dp, 0);
                break;
            case 'g':
            case 'G':
                prec = digs.nd;
                break;
            default:
                break;
        }
        formatDigits(dst, true, neg, digs, prec, fmt);
        return;
    }

    switch (fmt)
    {
        case 'e':
        case 'E':
        case 'f':
        {
            /// The exact value correctly rounded (ties to even) and laid out as Go's `fmtE` and `fmtF` do.
            String buf(static_cast<size_t>(prec) + 340, '\0');
            auto res = std::to_chars(
                buf.data(), buf.data() + buf.size(), f, fmt == 'f' ? std::chars_format::fixed : std::chars_format::scientific, prec);
            chassert(res.ec == std::errc{});
            size_t start = dst.size();
            dst.append(buf.data(), res.ptr);
            if (fmt == 'E')
                for (size_t i = start; i < dst.size(); ++i)
                    if (dst[i] == 'e')
                        dst[i] = 'E';
            return;
        }
        case 'g':
        case 'G':
            if (prec == 0)
                prec = 1;
            getDigits(f, prec, digs);
            formatDigits(dst, false, neg, digs, prec, fmt);
            return;
        default:
            dst += '%';
            dst += fmt;
    }
}


String formatFloat(Float64 f, char fmt, int prec)
{
    String res;
    appendFloat(res, f, fmt, prec);
    return res;
}


void appendInt(String & dst, Int64 i)
{
    char buf[24];
    auto res = std::to_chars(buf, buf + sizeof(buf), i);
    dst.append(buf, res.ptr);
}


String formatInt(Int64 i)
{
    String res;
    appendInt(res, i);
    return res;
}


void appendJSONString(String & dst, std::string_view s, bool add_quotes)
{
    if (add_quotes)
        dst += '"';
    for (char c : s)
    {
        switch (c)
        {
            case '\n': dst += "\\n"; break;
            case '\r': dst += "\\r"; break;
            case '\t': dst += "\\t"; break;
            case '\b': dst += "\\b"; break;
            case '\f': dst += "\\f"; break;
            case '"': dst += "\\\""; break;
            case '\\': dst += "\\\\"; break;
            case '<': dst += "\\u003c"; break;
            case '\'': dst += "\\u0027"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20)
                {
                    dst += "\\u00";
                    dst += lowerhex[static_cast<unsigned char>(c) >> 4];
                    dst += lowerhex[static_cast<unsigned char>(c) & 0xF];
                }
                else
                    dst += c;
        }
    }
    if (add_quotes)
        dst += '"';
}


void appendQuickTemplateFloat(String & dst, Float64 f)
{
    Int64 n = float64ToInt64(f);
    if (static_cast<Float64>(n) == f)
    {
        /// Fast path - just int.
        appendInt(dst, n);
        return;
    }
    appendFloat(dst, f, 'f', -1);
}

}
