/// Ported from VictoriaMetrics `metricsql` v0.87.6 `lexer.go` (Apache-2.0), github.com/VictoriaMetrics/metricsql.

#include <Parsers/MetricsQL/Lexer.h>

#include <Common/Exception.h>
#include <Parsers/MetricsQL/GoCompat/Convert.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>
#include <Parsers/MetricsQL/GoCompat/Unicode.h>
#include <Parsers/MetricsQL/FunctionNames.h>

#include <limits>


namespace DB
{

namespace ErrorCodes
{
    extern const int SYNTAX_ERROR;
}

namespace MetricsQL
{

using GoCompat::quote;
using GoCompat::rune_error;
using GoCompat::toLower;

namespace
{

bool hasPrefix(std::string_view s, std::string_view prefix)
{
    return s.starts_with(prefix);
}

bool hasSuffix(std::string_view s, std::string_view suffix)
{
    return s.ends_with(suffix);
}

bool isDecimalCharOrUnderscore(char ch)
{
    return isDecimalChar(ch) || ch == '_';
}

bool isHexChar(char ch)
{
    return isDecimalChar(ch) || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

bool isFirstIdentChar(char32_t r)
{
    if (GoCompat::isLetter(r))
        return true;
    return r == '_' || r == ':';
}

bool isIdentChar(char32_t r)
{
    if (isFirstIdentChar(r))
        return true;
    return (r < 256 && isDecimalChar(static_cast<char>(r))) || r == '.';
}

int fromHex(char ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    if (ch >= 'a' && ch <= 'f')
        return (ch - 'a') + 10;
    if (ch >= 'A' && ch <= 'F')
        return (ch - 'A') + 10;
    return -1;
}

/// `toHex`: Go's byte arithmetic, which wraps for `n` >= 16.
char toHex(UInt8 n)
{
    if (n < 10)
        return static_cast<char>('0' + n);
    return static_cast<char>(static_cast<UInt8>('a' + (n - 10)));
}

/// `decodeEscapeSequence`: the rune of the escape sequence at the start of `s` (after the backslash) and its length,
/// or `rune_error` and 0.
std::pair<char32_t, size_t> decodeEscapeSequence(std::string_view s)
{
    if (hasPrefix(s, "x") || hasPrefix(s, "X"))
    {
        if (s.size() >= 3)
        {
            int h1 = fromHex(s[1]);
            int h2 = fromHex(s[2]);
            if (h1 >= 0 && h2 >= 0)
                return {static_cast<char32_t>((h1 << 4) | h2), 3};
        }
        return {rune_error, 0};
    }
    if (hasPrefix(s, "u") || hasPrefix(s, "U"))
    {
        if (s.size() >= 5)
        {
            int h1 = fromHex(s[1]);
            int h2 = fromHex(s[2]);
            int h3 = fromHex(s[3]);
            int h4 = fromHex(s[4]);
            if (h1 >= 0 && h2 >= 0 && h3 >= 0 && h4 >= 0)
                return {static_cast<char32_t>((h1 << 12) | (h2 << 8) | (h3 << 4) | h4), 5};
        }
        return {rune_error, 0};
    }
    auto [r, size] = GoCompat::decodeRune(s);
    if (GoCompat::isPrint(r))
        return {r, size};
    /// Improperly escaped non-printable char
    return {rune_error, 0};
}

void appendEscapeSequence(String & dst, char32_t r)
{
    dst += '\\';
    if (GoCompat::isPrint(r))
    {
        GoCompat::appendRune(dst, r);
        return;
    }
    /// hex-encode non-printable chars
    if (r < 256)
    {
        dst += 'x';
        dst += toHex(static_cast<UInt8>(r >> 4));
        dst += toHex(static_cast<UInt8>(r & 0xf));
        return;
    }
    dst += 'u';
    dst += toHex(static_cast<UInt8>(r >> 12));
    dst += toHex(static_cast<UInt8>((r >> 8) & 0xf));
    dst += toHex(static_cast<UInt8>(r >> 4));
    dst += toHex(static_cast<UInt8>(r & 0xf));
}

/// `scanSpecialIntegerPrefix`: the length of a `0`, `0o`, `0b` or `0x` prefix and whether it is hexadecimal.
std::pair<size_t, bool> scanSpecialIntegerPrefix(std::string_view s)
{
    if (s.empty() || s[0] != '0')
        return {0, false};
    String rest = toLower(s.substr(1));
    if (rest.empty())
        return {0, false};
    if (isDecimalChar(rest[0]))
        return {1, false}; /// octal number: 0123
    if (rest[0] == 'x')
        return {2, true}; /// 0x
    if (rest[0] == 'o' || rest[0] == 'b')
        return {2, false}; /// 0o or 0b prefix
    return {0, false};
}

int scanSingleDuration(std::string_view s, bool can_be_negative)
{
    if (s.empty())
        return -1;
    size_t i = 0;
    if (s[0] == '-' && can_be_negative)
        ++i;
    if (s.substr(i) == "$__interval")
        return static_cast<int>(i + std::string_view("$__interval").size());
    while (i < s.size() && isDecimalChar(s[i]))
        ++i;
    if (i == 0 || i == s.size())
        return -1;
    if (s[i] == '.')
    {
        ++i;
        while (i < s.size() && isDecimalChar(s[i]))
            ++i;
        if (i == s.size())
            return -1;
    }
    /// `unicode.ToLower(rune(s[i]))` of a byte: only ASCII letters change, and none of the others maps to ASCII.
    auto ascii_lower = [](char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 'a' - 'A') : c; };
    switch (ascii_lower(s[i]))
    {
        case 'm':
            if (i + 1 < s.size())
            {
                switch (ascii_lower(s[i + 1]))
                {
                    case 's':
                        /// duration in ms
                        return static_cast<int>(i + 2);
                    case 'i':
                    case 'b':
                        /// This is not a duration, but Mi or MB suffix. See `parsePositiveNumber`.
                        return -1;
                    default:
                        break;
                }
            }
            /// Allow small m for duration in minutes. Big M means 1e6.
            if (s[i] == 'm')
                return static_cast<int>(i + 1);
            return -1;
        case 's':
        case 'h':
        case 'd':
        case 'w':
        case 'y':
        case 'i':
            return static_cast<int>(i + 1);
        default:
            return -1;
    }
}

bool tryParseSingleDuration(std::string_view s_orig, Int64 step, Float64 & res, String & err)
{
    if (s_orig == "$__interval")
    {
        res = static_cast<Float64>(step);
        return true;
    }

    String s = toLower(s_orig);
    std::string_view num_part = std::string_view(s).substr(0, s.size() - 1);
    /// Strip trailing m if the duration is in ms
    if (hasSuffix(num_part, "m"))
        num_part.remove_suffix(1);
    auto parsed = GoCompat::parseFloat(num_part);
    if (parsed.error != GoCompat::StrconvError::None)
    {
        err = "cannot parse duration " + quote(s) + ": " + GoCompat::numErrorText("ParseFloat", num_part, parsed.error);
        return false;
    }
    Float64 mp;
    std::string_view suffix = std::string_view(s).substr(num_part.size());
    if (suffix == "ms")
        mp = 1;
    else if (suffix == "s")
        mp = 1000;
    else if (suffix == "m")
        mp = 60 * 1000;
    else if (suffix == "h")
        mp = 60 * 60 * 1000;
    else if (suffix == "d")
        mp = 24 * 60 * 60 * 1000;
    else if (suffix == "w")
        mp = 7 * 24 * 60 * 60 * 1000;
    else if (suffix == "y")
        mp = 365.0 * 24 * 60 * 60 * 1000;
    else if (suffix == "i")
        mp = static_cast<Float64>(step);
    else
    {
        err = "invalid duration suffix in " + quote(s);
        return false;
    }
    res = mp * parsed.value;
    return true;
}

}


Lexer::Lexer(std::string_view s) : s_tail(s)
{
}

String Lexer::context() const
{
    String res(token);
    res += s_tail;
    return res;
}

void Lexer::pushBack(std::string_view curr_token, std::string_view s_head)
{
    token = curr_token;
    if (s_head.data() + s_head.size() == s_tail.data())
    {
        s_tail = std::string_view(s_head.data(), s_head.size() + s_tail.size());
        return;
    }
    String & joined = owned.emplace_back(s_head);
    joined += s_tail;
    s_tail = joined;
}

bool Lexer::tryNext()
{
    if (!err.empty())
        return false;
    prev_tokens.push_back(token);
    if (!next_tokens.empty())
    {
        token = next_tokens.back();
        next_tokens.pop_back();
        return true;
    }
    std::string_view tok;
    if (!scan(tok, err))
        return false;
    token = tok;
    return true;
}

void Lexer::next()
{
    if (!tryNext())
        throw Exception(ErrorCodes::SYNTAX_ERROR, "{}", err);
}

void Lexer::prev()
{
    next_tokens.push_back(token);
    token = prev_tokens.back();
    prev_tokens.pop_back();
}

bool Lexer::scan(std::string_view & tok, String & error)
{
    std::string_view s;
    while (true)
    {
        /// Skip whitespace
        s = s_tail;
        size_t i = 0;
        while (i < s.size() && isSpaceChar(s[i]))
            ++i;
        s = s.substr(i);
        s_tail = s;

        if (s.empty())
        {
            tok = {};
            return true;
        }

        if (s[0] != '#')
            break;
        /// Skip comment till the end of string
        s = s.substr(1);
        size_t n = s.find('\n');
        if (n == std::string_view::npos)
        {
            tok = {};
            return true;
        }
        s_tail = s.substr(n + 1);
    }

    switch (s[0])
    {
        case '{': case '}': case '[': case ']': case '(': case ')': case ',': case '@':
            tok = s.substr(0, 1);
            break;
        default:
            if (isIdentPrefix(s))
                tok = scanIdent(s);
            else if (isStringPrefix(s))
            {
                if (!tryScanString(s, tok, error))
                    return false;
            }
            else if (size_t n = scanBinaryOpPrefix(s); n > 0)
                tok = s.substr(0, n);
            else if (int m = scanTagFilterOpPrefix(s); m > 0)
                tok = s.substr(0, m);
            else if (int d = scanDuration(s); d > 0)
                tok = s.substr(0, d);
            else if (isPositiveNumberPrefix(s))
            {
                if (!tryScanPositiveNumber(s, tok, error))
                    return false;
            }
            else if (hasPrefix(s, "$__interval"))
            {
                s_tail = s.substr(std::string_view("$__interval").size());
                tok = "$__interval";
                return true;
            }
            else if (hasPrefix(s, "$__rate_interval"))
            {
                s_tail = s.substr(std::string_view("$__rate_interval").size());
                tok = "$__interval";
                return true;
            }
            else
            {
                error = "cannot recognize " + quote(s);
                return false;
            }
    }
    s_tail = s.substr(tok.size());
    return true;
}


bool isSpaceChar(char ch)
{
    switch (ch)
    {
        case ' ': case '\t': case '\n': case '\v': case '\f': case '\r':
            return true;
        default:
            return false;
    }
}

bool isDecimalChar(char ch)
{
    return ch >= '0' && ch <= '9';
}

bool isIdentPrefix(std::string_view s)
{
    if (s.empty())
        return false;
    auto [r, size] = GoCompat::decodeRune(s);
    if (r == '\\')
    {
        auto [er, n] = decodeEscapeSequence(s.substr(size));
        return er != rune_error;
    }
    return isFirstIdentChar(r);
}

bool isStringPrefix(std::string_view s)
{
    if (s.empty())
        return false;
    /// See https://prometheus.io/docs/prometheus/latest/querying/basics/#string-literals
    return s[0] == '"' || s[0] == '\'' || s[0] == '`';
}

bool isPositiveNumberPrefix(std::string_view s)
{
    if (s.empty())
        return false;
    if (isDecimalChar(s[0]))
        return true;
    /// Check for .234 numbers
    if (s[0] != '.' || s.size() < 2)
        return false;
    return isDecimalChar(s[1]);
}

bool isPositiveDuration(std::string_view s)
{
    if (s == "$__interval")
        return true;
    int n = scanDuration(s);
    return n >= 0 && static_cast<size_t>(n) == s.size();
}

bool isSpecialIntegerPrefix(std::string_view s)
{
    return scanSpecialIntegerPrefix(s).first > 0;
}

bool isInfOrNaN(std::string_view s)
{
    if (s.size() != 3)
        return false;
    String l = toLower(s);
    return l == "inf" || l == "nan";
}

bool isOffset(std::string_view s)
{
    return toLower(s) == "offset";
}

std::string_view scanIdent(std::string_view s)
{
    size_t i = 0;
    while (i < s.size())
    {
        auto [r, size] = GoCompat::decodeRune(s.substr(i));
        if ((i == 0 && isFirstIdentChar(r)) || (i > 0 && isIdentChar(r)))
        {
            i += size;
            continue;
        }
        if (r != '\\')
            break;
        i += size;
        auto [er, n] = decodeEscapeSequence(s.substr(i));
        if (er == rune_error)
        {
            /// Invalid escape sequence
            i -= size;
            break;
        }
        i += n;
    }
    chassert(i > 0);
    return s.substr(0, i);
}

bool tryScanString(std::string_view s, std::string_view & res, String & err)
{
    if (s.size() < 2)
    {
        err = "cannot find end of string in " + quote(s);
        return false;
    }

    char quote_char = s[0];
    size_t i = 1;
    while (true)
    {
        size_t n = s.substr(i).find(quote_char);
        if (n == std::string_view::npos)
        {
            err = String("cannot find closing quote ") + quote_char + " for the string " + quote(s);
            return false;
        }
        i += n;
        size_t bs = 0;
        while (bs < i && s[i - bs - 1] == '\\')
            ++bs;
        if (bs % 2 == 0)
        {
            res = s.substr(0, i + 1);
            return true;
        }
        ++i;
    }
}

std::string_view scanString(std::string_view s)
{
    std::string_view res;
    String err;
    if (!tryScanString(s, res, err))
        throw Exception(ErrorCodes::SYNTAX_ERROR, "{}", err);
    return res;
}

bool tryScanPositiveNumber(std::string_view s, std::string_view & res, String & err)
{
    /// Scan integer part. It may be empty if fractional part exists.
    size_t i = 0;
    auto [skip_chars, is_hex] = scanSpecialIntegerPrefix(s);
    i += skip_chars;
    if (is_hex)
    {
        /// Scan integer hex number
        while (i < s.size() && isHexChar(s[i]))
            ++i;
        res = s.substr(0, i);
        return true;
    }
    while (i < s.size() && isDecimalCharOrUnderscore(s[i]))
        ++i;

    if (i == s.size())
    {
        if (i == 0)
        {
            err = "number cannot be empty";
            return false;
        }
        res = s;
        return true;
    }
    if (size_t s_len = scanNumMultiplier(s.substr(i)); s_len > 0)
    {
        res = s.substr(0, i + s_len);
        return true;
    }
    if (s[i] != '.' && s[i] != 'e' && s[i] != 'E')
    {
        if (i == 0)
        {
            err = "missing positive number";
            return false;
        }
        res = s.substr(0, i);
        return true;
    }

    if (s[i] == '.')
    {
        /// Scan fractional part. It cannot be empty.
        ++i;
        size_t j = i;
        while (j < s.size() && isDecimalCharOrUnderscore(s[j]))
            ++j;
        i = j;
        if (i == s.size())
        {
            res = s;
            return true;
        }
    }
    if (size_t s_len = scanNumMultiplier(s.substr(i)); s_len > 0)
    {
        res = s.substr(0, i + s_len);
        return true;
    }

    if (s[i] != 'e' && s[i] != 'E')
    {
        res = s.substr(0, i);
        return true;
    }
    ++i;

    /// Scan exponent part.
    if (i == s.size())
    {
        err = "missing exponent part in " + quote(s);
        return false;
    }
    if (s[i] == '-' || s[i] == '+')
        ++i;
    size_t j = i;
    while (j < s.size() && isDecimalChar(s[j]))
        ++j;
    if (j == i)
    {
        err = "missing exponent part in " + quote(s);
        return false;
    }
    res = s.substr(0, j);
    return true;
}

std::string_view scanPositiveNumber(std::string_view s)
{
    std::string_view res;
    String err;
    if (!tryScanPositiveNumber(s, res, err))
        throw Exception(ErrorCodes::SYNTAX_ERROR, "{}", err);
    return res;
}

size_t scanNumMultiplier(std::string_view s_orig)
{
    if (s_orig.size() > 3)
        s_orig = s_orig.substr(0, 3);
    String s = toLower(s_orig);
    for (std::string_view prefix : {"kib", "ki", "kb", "k", "mib", "mi", "mb", "m", "gib", "gi", "gb", "g", "tib", "ti", "tb", "t"})
        if (hasPrefix(s, prefix))
            return prefix.size();
    return 0;
}

int scanDuration(std::string_view s)
{
    /// The first part must be non-negative
    int n = scanSingleDuration(s, false);
    if (n <= 0)
        return -1;
    s = s.substr(n);
    int i = n;
    while (true)
    {
        /// Other parts may be negative
        int m = scanSingleDuration(s, true);
        if (m <= 0)
            return i;
        s = s.substr(m);
        i += m;
    }
}

size_t scanBinaryOpPrefix(std::string_view s)
{
    size_t n = 0;
    for (std::string_view op : binaryOps())
    {
        if (s.size() < op.size())
            continue;
        if (toLower(s.substr(0, op.size())) == op && op.size() > n)
            n = op.size();
    }
    return n;
}

int scanTagFilterOpPrefix(std::string_view s)
{
    if (s.size() >= 2)
    {
        std::string_view p = s.substr(0, 2);
        if (p == "=~" || p == "!~" || p == "!=")
            return 2;
    }
    if (!s.empty() && s[0] == '=')
        return 1;
    return -1;
}

bool tryParsePositiveNumber(std::string_view s_orig, Float64 & res, String & err)
{
    if (isSpecialIntegerPrefix(s_orig))
    {
        auto n = GoCompat::parseInt(s_orig, 0);
        if (n.error == GoCompat::StrconvError::None)
        {
            res = static_cast<Float64>(n.value);
            return true;
        }
        /// Fall back to float parser for Prometheus compatibility.
        /// See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/11621
        auto f = GoCompat::parseFloat(s_orig);
        if (f.error != GoCompat::StrconvError::None)
        {
            err = GoCompat::numErrorText("ParseFloat", s_orig, f.error);
            return false;
        }
        res = f.value;
        return true;
    }
    String lowered = toLower(s_orig);
    std::string_view s = lowered;
    Float64 m = 1;
    struct Suffix
    {
        std::string_view suffix;
        Float64 multiplier;
    };
    static constexpr Suffix suffixes[] = {
        {"kib", 1024},
        {"ki", 1024},
        {"kb", 1000},
        {"k", 1000},
        {"mib", 1024 * 1024},
        {"mi", 1024 * 1024},
        {"mb", 1000 * 1000},
        {"m", 1000 * 1000},
        {"gib", 1024.0 * 1024 * 1024},
        {"gi", 1024.0 * 1024 * 1024},
        {"gb", 1000.0 * 1000 * 1000},
        {"g", 1000.0 * 1000 * 1000},
        {"tib", 1024.0 * 1024 * 1024 * 1024},
        {"ti", 1024.0 * 1024 * 1024 * 1024},
        {"tb", 1000.0 * 1000 * 1000 * 1000},
        {"t", 1000.0 * 1000 * 1000 * 1000},
    };
    for (const auto & suffix : suffixes)
    {
        if (hasSuffix(s, suffix.suffix))
        {
            s.remove_suffix(suffix.suffix.size());
            m = suffix.multiplier;
            break;
        }
    }
    auto v = GoCompat::parseFloat(s);
    if (v.error != GoCompat::StrconvError::None)
    {
        err = GoCompat::numErrorText("ParseFloat", s, v.error);
        return false;
    }
    res = v.value * m;
    return true;
}

Float64 parsePositiveNumber(std::string_view s)
{
    Float64 res;
    String err;
    if (!tryParsePositiveNumber(s, res, err))
        throw Exception(ErrorCodes::SYNTAX_ERROR, "{}", err);
    return res;
}

bool tryDurationValue(std::string_view s, Int64 step, Int64 & res, String & err)
{
    if (s.empty())
    {
        err = "duration cannot be empty";
        return false;
    }
    char last_char = s.back();
    if ((last_char >= '0' && last_char <= '9') || last_char == '.')
    {
        /// Try parsing floating-point duration
        auto d = GoCompat::parseFloat(s);
        if (d.error == GoCompat::StrconvError::None)
        {
            /// Convert the duration to milliseconds.
            res = GoCompat::float64ToInt64(d.value * 1000);
            return true;
        }
    }
    bool is_minus = false;
    Float64 d = 0;
    while (!s.empty())
    {
        int n = scanSingleDuration(s, true);
        if (n <= 0)
        {
            err = "cannot parse duration " + quote(s);
            return false;
        }
        std::string_view ds = s.substr(0, n);
        s = s.substr(n);
        Float64 d_local;
        if (!tryParseSingleDuration(ds, step, d_local, err))
            return false;
        if (is_minus && d_local > 0)
            d_local = -d_local;
        d += d_local;
        if (d_local < 0)
            is_minus = true;
    }
    if (d > static_cast<Float64>(std::numeric_limits<Int64>::max()))
    {
        /// Truncate too big durations. See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/8447
        res = std::numeric_limits<Int64>::max();
        return true;
    }
    if (d < static_cast<Float64>(std::numeric_limits<Int64>::min()))
    {
        /// Truncate too small durations. See https://github.com/VictoriaMetrics/VictoriaMetrics/issues/8447
        res = std::numeric_limits<Int64>::min();
        return true;
    }
    res = GoCompat::float64ToInt64(d);
    return true;
}

Int64 durationValue(std::string_view s, Int64 step)
{
    Int64 res;
    String err;
    if (!tryDurationValue(s, step, res, err))
        throw Exception(ErrorCodes::SYNTAX_ERROR, "{}", err);
    return res;
}

Int64 positiveDurationValue(std::string_view s, Int64 step)
{
    Int64 d = durationValue(s, step);
    if (d < 0)
        throw Exception(ErrorCodes::SYNTAX_ERROR, "duration cannot be negative; got {}", quote(s));
    return d;
}

String unescapeIdent(std::string_view s)
{
    size_t n = s.find('\\');
    if (n == std::string_view::npos)
        return String(s);
    String dst;
    dst.reserve(s.size());
    while (true)
    {
        dst += s.substr(0, n);
        s = s.substr(n + 1);
        auto [r, size] = decodeEscapeSequence(s);
        if (r == rune_error)
        {
            /// Cannot decode escape sequence. Put it in the output as is
            dst += '\\';
        }
        else
        {
            GoCompat::appendRune(dst, r);
            s = s.substr(size);
        }
        n = s.find('\\');
        if (n == std::string_view::npos)
        {
            dst += s;
            return dst;
        }
    }
}

bool hasEscapedChars(std::string_view s)
{
    size_t i = 0;
    while (i < s.size())
    {
        auto [r, size] = GoCompat::decodeRune(s.substr(i));
        if ((i == 0 && !isFirstIdentChar(r)) || (i > 0 && !isIdentChar(r)))
            return true;
        i += size;
    }
    return false;
}

void appendQuotedIdent(String & dst, std::string_view s)
{
    dst += '"';
    for (size_t i = 0; i < s.size();)
    {
        auto [r, size] = GoCompat::decodeRune(s.substr(i));
        if (r == '"' || r == '\\')
            dst += '\\';
        GoCompat::appendRune(dst, r);
        i += size;
    }
    dst += '"';
}

void appendEscapedIdent(String & dst, std::string_view s)
{
    size_t i = 0;
    while (i < s.size())
    {
        auto [r, size] = GoCompat::decodeRune(s.substr(i));
        if ((i == 0 && isFirstIdentChar(r)) || (i > 0 && isIdentChar(r)))
            GoCompat::appendRune(dst, r);
        else
            appendEscapeSequence(dst, r);
        i += size;
    }
}

void ifEscapedCharsAppendQuotedIdent(String & dst, std::string_view s)
{
    if (hasEscapedChars(s))
        appendQuotedIdent(dst, s);
    else
        appendEscapedIdent(dst, s);
}

}

}
