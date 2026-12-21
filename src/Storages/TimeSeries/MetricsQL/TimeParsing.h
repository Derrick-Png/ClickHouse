#pragma once

/// Ported from VictoriaMetrics `lib/timeutil` and `lib/httputil` (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics
/// at v1.148.0-cluster with the time parsing fixes #11278 and #11335, and the layouts of Go's `time.Parse` they use
/// (BSD-3-Clause), Go 1.26; Go's license is in `src/Parsers/MetricsQL/GoCompat/LICENSE`.
///
/// VictoriaMetrics reads a time without an offset in the local zone of the `vmselect` host, with the offset the zone has at
/// the current time (`timeutil.GetLocalTimezoneOffsetNsecs`), not at the parsed date. So the functions take that offset:
/// `local_tz_offset` is the offset of the zone at the current time in seconds east of UTC, e.g.
/// `DateLUT::instance(zone).timezoneOffset(now / 1000)`. All errors are `BAD_ARGUMENTS` with VictoriaMetrics' message
/// (the HTTP API answers them with status 400).

#include <base/types.h>

#include <optional>
#include <string_view>


namespace DB::MetricsQL
{

/// `timeutil.ParseTimeAt`: the time in `s` in nanoseconds; `now` is the current time in nanoseconds.
Int64 parseTimeAt(std::string_view s, Int64 now, Int64 local_tz_offset);

/// `timeutil.ParseTimeMsec`: as `parseTimeAt`, rounded to milliseconds.
Int64 parseTimeMsec(std::string_view s, Int64 now, Int64 local_tz_offset);

/// `timeutil.TryParseUnixTimestamp`: a Unix timestamp in seconds, milliseconds, microseconds or nanoseconds
/// (detected by magnitude), in nanoseconds.
std::optional<Int64> tryParseUnixTimestamp(std::string_view s);

/// `timeutil.ParseDuration`: a Prometheus duration such as `1h30m`, in nanoseconds (`time.Duration`).
Int64 parseDuration(std::string_view s);

/// The `httputil` getters. `value` is `r.FormValue(arg_key)`: empty when the parameter is missing.

/// `httputil.GetTime`: milliseconds; `default_ms` rounded down to seconds when `value` is empty. `now` in nanoseconds.
Int64 getTime(std::string_view arg_key, std::string_view value, Int64 default_ms, Int64 now, Int64 local_tz_offset);

/// `httputil.GetDuration`: milliseconds; `default_value` when `value` is empty or `undefined`.
Int64 getDuration(std::string_view arg_key, std::string_view value, Int64 default_value);

/// `httputil.GetBool`
bool getBool(std::string_view value);

/// `httputil.GetInt`: 0 when `value` is empty.
Int64 getInt(std::string_view arg_key, std::string_view value);

}
