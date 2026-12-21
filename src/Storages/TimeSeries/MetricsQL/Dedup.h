#pragma once

/// Ported from VictoriaMetrics `lib/storage/dedup.go` (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0.

#include <base/types.h>

#include <vector>


namespace DB::MetricsQL
{

/// `DeduplicateSamples`: leaves the last sample in each `dedup_interval` of time (aligned to multiples of the interval);
/// of samples with the same timestamp it keeps the biggest value, and a staleness marker only if all of them are markers.
/// `timestamps` must be sorted. Does nothing if `dedup_interval <= 0`.
void deduplicateSamples(std::vector<Int64> & timestamps, std::vector<Float64> & values, Int64 dedup_interval);

}
