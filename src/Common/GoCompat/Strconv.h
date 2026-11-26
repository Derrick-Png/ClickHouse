#pragma once

#include <base/types.h>

#include <optional>
#include <string_view>


/// Go's `strconv` number and string-literal conversions, with Go's exact results and layouts,
/// and the JSON-string and number writers of `github.com/valyala/quicktemplate`.
/// Ported from the Go standard library `strconv` and `internal/strconv` (BSD-3-Clause), Go 1.26,
/// and from quicktemplate `jsonstring.go` and `writer.go` (MIT) as vendored by VictoriaMetrics v1.148.0.
namespace DB::GoCompat
{

/// `strconv.ErrSyntax` and `strconv.ErrRange`.
enum class StrconvError : UInt8
{
    None,
    Syntax,
    Range,
};

struct ParseFloatResult
{
    Float64 value = 0;
    StrconvError error = StrconvError::None;
};

/// `strconv.ParseFloat(s, 64)`: decimal and hexadecimal floats with Go's syntax (signs, underscores between digits,
/// `inf`, `infinity`, `nan`). On `Syntax` the value is 0; on `Range` (overflow) it is ±Inf. Underflow gives ±0 without an error.
ParseFloatResult parseFloat(std::string_view s);

struct ParseIntResult
{
    Int64 value = 0;
    StrconvError error = StrconvError::None;
};

/// `strconv.ParseInt(s, base, 64)` for base 0 (with Go's `0b`, `0o`, `0x` and `0` prefixes and underscores) or 2..36.
/// On `Range` the value is clamped to the `Int64` range, as in Go.
ParseIntResult parseInt(std::string_view s, int base);

/// `strconv.Atoi(s)` (`int` is 64-bit).
ParseIntResult atoi(std::string_view s);

/// `(*strconv.NumError).Error()`, e.g. `strconv.ParseFloat: parsing "x": invalid syntax`.
String numErrorText(std::string_view func, std::string_view s, StrconvError error);

/// `strconv.Unquote(s)`: the value of a Go string literal in double quotes, single quotes or backquotes;
/// `std::nullopt` for `ErrSyntax`.
std::optional<String> unquote(std::string_view s);

/// `strconv.Quote(s)` and `strconv.AppendQuote(dst, s)`.
String quote(std::string_view s);
void appendQuote(String & dst, std::string_view s);

/// `strconv.AppendFloat(dst, f, fmt, prec, 64)` and `strconv.FormatFloat(f, fmt, prec, 64)` for `fmt` in `e`, `E`, `f`, `g`, `G`.
/// `prec` < 0 means the shortest representation which reads back as `f`.
void appendFloat(String & dst, Float64 f, char fmt, int prec);
String formatFloat(Float64 f, char fmt, int prec);

/// `strconv.AppendInt(dst, i, 10)` and `strconv.FormatInt(i, 10)`.
void appendInt(String & dst, Int64 i);
String formatInt(Int64 i);

/// quicktemplate `AppendJSONString(dst, s, add_quotes)`: escapes `"`, `\`, `<`, `'` and bytes below 0x20; other bytes,
/// including invalid UTF-8, are copied as is.
void appendJSONString(String & dst, std::string_view s, bool add_quotes);

/// quicktemplate `(*QWriter).F(f)`: whole numbers (by Go's `int(f)` conversion) as integers, the rest as
/// `AppendFloat(f, 'f', -1, 64)`.
void appendQuickTemplateFloat(String & dst, Float64 f);

}
