#pragma once

#include <base/types.h>

#include <bit>


/// Go's numeric conversions as the Go compiler emits them on amd64 (Go 1.26, `cmd/compile`, BSD-3-Clause; see `LICENSE`).
/// C++ leaves float-to-integer conversions of NaN and out-of-range values undefined; Go on amd64 gives the results of the
/// SSE instructions it uses (`CVTTSD2SQ`), reproduced here.
namespace DB::GoCompat
{

namespace detail
{
    /// `CVTTSD2SQ`: truncation towards zero; NaN and values out of the `Int64` range give `0x8000000000000000`.
    inline Int64 cvttsd2sq(Float64 f)
    {
        if (f >= -9223372036854775808.0 && f < 9223372036854775808.0)
            return static_cast<Int64>(f);
        return std::bit_cast<Int64>(UInt64{0x8000000000000000});
    }

    /// `CVTTSD2SL`: truncation towards zero; NaN and values out of the `Int32` range give `0x80000000`.
    inline Int32 cvttsd2sl(Float64 f)
    {
        if (f > -2147483649.0 && f < 2147483648.0)
            return static_cast<Int32>(f);
        return std::bit_cast<Int32>(UInt32{0x80000000});
    }
}

/// `int64(f)` and `int(f)`.
inline Int64 float64ToInt64(Float64 f) { return detail::cvttsd2sq(f); }
/// `int32(f)`.
inline Int32 float64ToInt32(Float64 f) { return detail::cvttsd2sl(f); }
/// `int16(f)` and `int8(f)`: `CVTTSD2SL`, then the low bits.
inline Int16 float64ToInt16(Float64 f) { return static_cast<Int16>(detail::cvttsd2sl(f)); }
inline Int8 float64ToInt8(Float64 f) { return static_cast<Int8>(detail::cvttsd2sl(f)); }

/// `uint64(f)` and `uint(f)`: Go emits `y = CVTTSD2SQ(f); z = CVTTSD2SQ(f - 2^63); y | (z & (y >> 63))`.
inline UInt64 float64ToUInt64(Float64 f)
{
    Int64 y = detail::cvttsd2sq(f);
    Int64 z = detail::cvttsd2sq(f - 9223372036854775808.0);
    return static_cast<UInt64>(y) | (static_cast<UInt64>(z) & static_cast<UInt64>(y >> 63));
}
/// `uint32(f)`: `CVTTSD2SQ`, then the low 32 bits.
inline UInt32 float64ToUInt32(Float64 f) { return static_cast<UInt32>(detail::cvttsd2sq(f)); }
/// `uint16(f)` and `uint8(f)`: `CVTTSD2SL`, then the low bits.
inline UInt16 float64ToUInt16(Float64 f) { return static_cast<UInt16>(detail::cvttsd2sl(f)); }
inline UInt8 float64ToUInt8(Float64 f) { return static_cast<UInt8>(detail::cvttsd2sl(f)); }

/// `float64(i)` and `float64(u)`: correctly rounded, as in C++.
inline Float64 int64ToFloat64(Int64 i) { return static_cast<Float64>(i); }
inline Float64 uint64ToFloat64(UInt64 u) { return static_cast<Float64>(u); }

}
