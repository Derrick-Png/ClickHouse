#pragma once

/// Ported from VictoriaMetrics `app/vmselect/promql/binary_op.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.1 comparison fix (#11100).
///
/// The declarations shared with the other files of the evaluator are in `Common.h`.

#include <Storages/TimeSeries/MetricsQL/Common.h>


namespace DB::MetricsQL
{

/// `getBinaryOpFunc` for a given `math.Exp` path: `^` reaches Go's `math.Exp` through `math.Pow` for fractional
/// exponents, so the result depends on whether the `vmselect` CPU has FMA (`EvalSettings::exp_with_fma`).
/// The evaluator must call this overload; the one in `Common.h` is the FMA path.
const BinaryOpFunc * getBinaryOpFunc(std::string_view op, bool use_fma);

}
