#pragma once

#include <base/find_symbols.h>


namespace DB
{

/// Returns the position of the `;` ending the PromQL (or MetricsQL, which has the same comment and string rules) statement in [begin, end), or `end`.
/// The raw text is scanned with the PromQL lexical rules (see `PromQLLexer.g4`), because the SQL lexer
/// does not know that `#` starts a comment unless a space follows it, so a `;` in `up #keep ; x`
/// would read as the statement end. A `;` inside a string literal doesn't end the statement either.
/// As in `PromQLLexer.g4`, a comment ends at `\r` or `\n`, and a string in quotes or double quotes
/// cannot contain `\n`, so it ends there too.
class PromQLStatementEndFinder
{
public:
    explicit PromQLStatementEndFinder(const char * begin) : pos(begin) {}

    /// Resumes where the previous call stopped, so each byte is read once. `end` must not decrease.
    const char * find(const char * end)
    {
        while (pos < end)
        {
            if (open == '#')
            {
                pos = find_first_symbols<'\r', '\n'>(pos, end);
                if (pos < end)
                    open = 0;
            }
            else if (open)
            {
                /// Backquoted strings are raw, the others have backslash escapes and cannot contain a line feed.
                if (*pos == '\\' && open != '`')
                {
                    /// The escaped char is past `end`, so it is read on the next call.
                    if (pos + 1 == end)
                        return end;
                    /// A backslash before a line feed is not an escape, so the line feed ends the string.
                    if (pos[1] != '\n')
                        ++pos;
                }
                else if (*pos == open || (*pos == '\n' && open != '`'))
                    open = 0;
                ++pos;
            }
            else
            {
                if (*pos == ';')
                    return pos;
                if (*pos == '#' || *pos == '"' || *pos == '\'' || *pos == '`')
                    open = *pos;
                ++pos;
            }
        }
        return end;
    }

private:
    const char * pos;
    /// `#` inside a comment, the opening quote inside a string, 0 otherwise.
    char open = 0;
};

}
