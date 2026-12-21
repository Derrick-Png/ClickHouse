#!/usr/bin/env bash
# Builds the VictoriaMetrics reference (v1.148.0-cluster with the result-changing 1.148.x fixes), captures the reference
# data of the MetricsQL tests and regenerates the stateless tests from them. See README.md.
#
# Usage: capture_references.sh <work_dir>
#
# Needs Go and network access (to clone VictoriaMetrics). On an arm64 Mac the amd64 binaries run under Rosetta, which has
# no FMA instructions, as the tests expect (`metricsql_exp_with_fma = 0`); on an amd64 Linux host without FMA they run natively.
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
WORK=$(mkdir -p "$1" && cd "$1" && pwd)
VM="$WORK/vm-ref"
REFS="$WORK/refs"
RUN=""
if [ "$(uname -s)" = Darwin ] && [ "$(uname -m)" = arm64 ]; then
    RUN="arch -x86_64"
fi

if [ ! -d "$VM" ]; then
    git clone --depth 1 --branch v1.148.0-cluster https://github.com/VictoriaMetrics/VictoriaMetrics.git "$VM"
    git -C "$VM" apply "$HERE/vm-v1.148.0-cluster-fixes.patch"
fi

mkdir -p "$REFS" "$WORK/bin"
for b in vmstorage vminsert vmselect; do
    (cd "$VM" && GOARCH=amd64 GOAMD64=v1 CGO_ENABLED=0 GOTOOLCHAIN=local go build -o "$WORK/bin/$b" "./app/$b")
done

# The evaluator corpus: the actual results of `exec_test.go` and the other data-driven tests of `app/vmselect/promql`,
# from copies of the tests that dump them (build tag `dump`).
P="$VM/app/vmselect/promql"
python3 "$HERE/dump/gen_exec_dump.py" "$P/exec_test.go" "$P/exec_dump_test.go"
python3 "$HERE/dump/gen_rollup_dump.py" "$P/rollup_test.go" "$P/rollup_dump_test.go"
for b in transform aggr aggr_incremental eval; do
    python3 "$HERE/dump/gen_pure_dump.py" "$P/${b}_test.go" "$P/${b}_dump_test.go"
done
cp "$HERE/dump/zz_dump_helpers_test.go" "$P/"
(cd "$VM" && GOARCH=amd64 GOAMD64=v1 GOTOOLCHAIN=local go test -tags dump -c -o "$WORK/bin/promql_dump.test" ./app/vmselect/promql/)
rm -f "$REFS"/exec_success.jsonl "$REFS"/exec_error.jsonl "$REFS"/rollup_func.jsonl "$REFS"/rollup_do.jsonl "$REFS"/pure_*.jsonl
(cd "$P" && TZ=UTC DUMP_DIR="$REFS" DUMP_NOCACHE=0 $RUN "$WORK/bin/promql_dump.test" -test.run '^TestDump' > "$WORK/dump.log" 2>&1)
python3 "$HERE/dump/merge_exec_dump.py" "$REFS" "$REFS/exec_cases.jsonl"
python3 "$HERE/dump/merge_rollup_dump.py" "$REFS" "$REFS/rollup_cases.jsonl"
python3 "$HERE/dump/merge_pure_dump.py" "$REFS"

# The HTTP corpus: samples and requests, the responses of a vmselect cluster, and the samples as VictoriaMetrics stored them.
python3 "$HERE/http_corpus.py" "$REFS/exec_cases.jsonl" "$REFS/http_corpus.json"
python3 "$HERE/capture_http_references.py" "$WORK/bin" "$REFS/http_corpus.json" "$REFS/http_cases.jsonl" "$REFS/http_stored_series.json" \
    --run-prefix "$RUN"

python3 "$HERE/generate_stateless_tests.py" "$REFS" "$ROOT/tests/queries/0_stateless"
