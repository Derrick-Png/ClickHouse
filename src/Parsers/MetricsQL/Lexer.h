#pragma once

#include <base/types.h>

#include <deque>
#include <string_view>
#include <vector>


/// The MetricsQL lexer and the scanning functions it shares with the parser.
/// Ported from VictoriaMetrics `metricsql` v0.87.6 `lexer.go` (Apache-2.0), github.com/VictoriaMetrics/metricsql.
namespace DB::MetricsQL
{

/// `lexer`: splits a query into tokens. Tokens are views into the query (or into strings the lexer owns), so the query
/// must outlive the lexer. An empty token means the end of the query.
class Lexer
{
public:
    explicit Lexer(std::string_view s);

    /// The current token.
    std::string_view token;

    /// `Context`: the current token followed by the rest of the query, for error messages.
    String context() const;

    /// `PushBack`: makes `curr_token` the current token and puts `s_head` back in front of the unscanned text.
    void pushBack(std::string_view curr_token, std::string_view s_head);

    /// `Next`: moves to the next token. Throws `SYNTAX_ERROR` if the text cannot be split into tokens; the error is
    /// sticky, so every later call throws it again, as in Go.
    void next();
    /// `Next` for callers that ignore its error, as `parseSingleExpr` does: returns false instead of throwing.
    bool tryNext();

    /// `Prev`: moves back to the previous token.
    void prev();

private:
    std::vector<std::string_view> prev_tokens;
    std::vector<std::string_view> next_tokens;
    std::string_view s_tail;
    String err;
    /// Strings made by `pushBack` when the parts aren't adjacent in the query.
    std::deque<String> owned;

    /// Scans the next token into `tok`; false with the error in `error` if the text can't be split into tokens.
    bool scan(std::string_view & tok, String & error);
};

/// `isEOF`.
inline bool isEOF(std::string_view s) { return s.empty(); }

bool isSpaceChar(char ch);
bool isDecimalChar(char ch);
bool isIdentPrefix(std::string_view s);
bool isStringPrefix(std::string_view s);
bool isPositiveNumberPrefix(std::string_view s);
bool isPositiveDuration(std::string_view s);
bool isSpecialIntegerPrefix(std::string_view s);
bool isInfOrNaN(std::string_view s);
bool isOffset(std::string_view s);

/// `scanIdent`: the identifier at the start of `s`, with its escape sequences; `isIdentPrefix(s)` must be true.
std::string_view scanIdent(std::string_view s);
/// `scanString`: the string literal at the start of `s`, quotes included. Throws `SYNTAX_ERROR` if it isn't closed.
std::string_view scanString(std::string_view s);
/// `scanPositiveNumber`: the number at the start of `s`. Throws `SYNTAX_ERROR` if it is malformed.
std::string_view scanPositiveNumber(std::string_view s);

/// The `try` variants return false and set `err` to Go's error message instead of throwing.
bool tryScanString(std::string_view s, std::string_view & res, String & err);
bool tryScanPositiveNumber(std::string_view s, std::string_view & res, String & err);
bool tryParsePositiveNumber(std::string_view s, Float64 & res, String & err);
bool tryDurationValue(std::string_view s, Int64 step, Int64 & res, String & err);
/// `scanNumMultiplier`: the length of a `k`, `Ki`, `KiB`, `kb`, ... suffix at the start of `s`, or 0.
size_t scanNumMultiplier(std::string_view s);
/// `scanDuration`: the length of the duration at the start of `s`, or -1.
int scanDuration(std::string_view s);
/// `scanBinaryOpPrefix`: the length of the longest binary operator at the start of `s`, or 0.
size_t scanBinaryOpPrefix(std::string_view s);
/// `scanTagFilterOpPrefix`: the length of `=`, `!=`, `=~` or `!~` at the start of `s`, or -1.
int scanTagFilterOpPrefix(std::string_view s);

/// `parsePositiveNumber`: the value of a number token (with Go's integer prefixes and the `k`, `Mi`, `GB`, ... suffixes).
/// Throws `SYNTAX_ERROR` with Go's `strconv` message on failure.
Float64 parsePositiveNumber(std::string_view s);

/// `DurationValue`: the duration in `s` in milliseconds; `i` units are `step`. Combined durations such as `2h-5m` are allowed;
/// the result may be negative and is clamped to the `Int64` range. Throws `SYNTAX_ERROR`.
Int64 durationValue(std::string_view s, Int64 step);
/// `PositiveDurationValue`: as `durationValue`, but throws `SYNTAX_ERROR` for a negative duration.
Int64 positiveDurationValue(std::string_view s, Int64 step);

/// `unescapeIdent`: the identifier with its escape sequences decoded.
String unescapeIdent(std::string_view s);
/// `hasEscapedChars`: whether `s` has chars which an identifier needs to escape.
bool hasEscapedChars(std::string_view s);
/// `appendEscapedIdent`: `s` as an identifier, escaping chars which can't appear in it.
void appendEscapedIdent(String & dst, std::string_view s);
/// `appendQuotedIdent`: `s` in double quotes, escaping `"` and `\`.
void appendQuotedIdent(String & dst, std::string_view s);
/// `ifEscapedCharsAppendQuotedIdent`.
void ifEscapedCharsAppendQuotedIdent(String & dst, std::string_view s);

}
