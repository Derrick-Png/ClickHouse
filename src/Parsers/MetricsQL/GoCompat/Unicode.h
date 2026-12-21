#pragma once

#include <base/types.h>

#include <string_view>
#include <utility>


/// Go's `strings` case functions, `unicode` predicates and `unicode/utf8` decoding, with Go's Unicode tables.
/// Ported from the Go standard library `strings`, `unicode` and `unicode/utf8` (BSD-3-Clause), Go 1.26.
namespace DB::GoCompat
{

/// `utf8.RuneError`.
constexpr char32_t rune_error = 0xFFFD;

/// `utf8.DecodeRuneInString(s)`: the rune and its width; `(rune_error, 1)` for invalid UTF-8, `(rune_error, 0)` for empty input.
std::pair<char32_t, size_t> decodeRune(std::string_view s);
/// `utf8.AppendRune(dst, r)`: invalid runes (surrogates, above `0x10FFFF`) are appended as `rune_error`.
void appendRune(String & dst, char32_t r);
/// `utf8.ValidRune(r)`.
bool validRune(char32_t r);

/// `unicode.ToLower(r)` and `unicode.ToUpper(r)`.
char32_t toLowerRune(char32_t r);
char32_t toUpperRune(char32_t r);
/// `unicode.SimpleFold(r)`.
char32_t simpleFold(char32_t r);
/// `unicode.IsLetter(r)` and `unicode.IsPrint(r)`.
bool isLetter(char32_t r);
bool isPrint(char32_t r);

/// `strings.ToLower(s)` and `strings.ToUpper(s)`: invalid UTF-8 bytes become `"�"` when any byte of `s` changes,
/// as in Go's `strings.Map`.
String toLower(std::string_view s);
String toUpper(std::string_view s);
/// `strings.EqualFold(s, t)`.
bool equalFold(std::string_view s, std::string_view t);

}
