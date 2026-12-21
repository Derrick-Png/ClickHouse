#pragma once

#include <base/types.h>

#include <array>


/// Go's `math/rand` (v1) generator: `rand.New(rand.NewSource(seed))`, bit for bit.
/// Ported from the Go standard library `math/rand/{rng,rand,normal,exp}.go` (BSD-3-Clause), Go 1.26.
namespace DB::GoCompat
{

class Rand
{
public:
    /// `rand.New(rand.NewSource(seed))`.
    explicit Rand(Int64 seed);

    Int64 int63();
    UInt32 uint32();
    UInt64 uint64();
    Int32 int31();
    /// A number in [0, 1).
    Float64 float64();
    /// `NormFloat64` and `ExpFloat64` call `math.Exp` and `math.Log`; `use_fma` is passed to `exp`.
    Float64 normFloat64(bool use_fma);
    Float64 expFloat64(bool use_fma);

private:
    static constexpr int rng_len = 607;
    static constexpr int rng_tap = 273;

    int tap = 0;
    int feed = 0;
    std::array<Int64, rng_len> vec{};
};

}
