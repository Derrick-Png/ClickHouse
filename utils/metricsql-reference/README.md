# MetricsQL reference data

The stateless MetricsQL tests (`tests/queries/0_stateless/*_metricsql_*`) compare ClickHouse with VictoriaMetrics. Their
expected outputs are not written by hand: they are the actual responses of VictoriaMetrics, captured by the scripts here.

## Pinned versions

The evaluator is a line-by-line port, so each C++ file follows one or more Go files of these versions:

| Source | Version | Ported into |
| --- | --- | --- |
| VictoriaMetrics | `v1.148.0-cluster` with the result-changing 1.148.x changes below | `src/Storages/TimeSeries/MetricsQL` |
| `github.com/VictoriaMetrics/metricsql` | v0.87.6 | `src/Parsers/MetricsQL` |
| Go standard library | 1.26 (VictoriaMetrics 1.148.9 is built with Go 1.26.10) | `src/Parsers/MetricsQL/GoCompat` |

The 1.148.x patch releases have no public source tags of their own, so the reference is `v1.148.0-cluster` with their
result-changing changes applied (`vm-v1.148.0-cluster-fixes.patch`):

| Change | What it changes |
| --- | --- |
| [#11100](https://github.com/VictoriaMetrics/VictoriaMetrics/pull/11100) | comparison operators (1.148.1) |
| [#11278](https://github.com/VictoriaMetrics/VictoriaMetrics/pull/11278), [#11335](https://github.com/VictoriaMetrics/VictoriaMetrics/pull/11335) | time parsing |
| [#11348](https://github.com/VictoriaMetrics/VictoriaMetrics/pull/11348) | 400 instead of 422 for bad parameters (1.148.2) |
| [#11423](https://github.com/VictoriaMetrics/VictoriaMetrics/pull/11423) | `sort_by_label_numeric` with long numbers (1.148.3) |
| [#11561](https://github.com/VictoriaMetrics/VictoriaMetrics/pull/11561) | negative `limit_offset` arguments (1.148.5) |
| [#11630](https://github.com/VictoriaMetrics/VictoriaMetrics/pull/11630) | empty `extra_label` and `extra_filters` are ignored (1.148.5) |
| [#11823](https://github.com/VictoriaMetrics/VictoriaMetrics/pull/11823) | `running_avg` and `range_avg` with NaN gaps (1.148.9) |
| [#11862](https://github.com/VictoriaMetrics/VictoriaMetrics/pull/11862) | the points limit of subqueries |
| `metricsql` v0.87.3 → v0.87.6 | `group_left`/`group_right` optimizer ([metricsql#78](https://github.com/VictoriaMetrics/metricsql/pull/78)), leading zeroes ([metricsql#83](https://github.com/VictoriaMetrics/metricsql/pull/83)) |

The binaries are built for amd64 (`GOAMD64=v1`, as VictoriaMetrics releases are) and run on a CPU without FMA instructions,
so Go's `math.Exp` takes its non-FMA path; the tests set `metricsql_exp_with_fma = 0` accordingly.

## Which Go file each C++ file follows

Each header names its sources in its first comment. In short:

| C++ | Go |
| --- | --- |
| `Parsers/MetricsQL/{Lexer, Parser, AST, Optimizer, Utils, BinaryOpFuncs}` | `metricsql`: `lexer.go`, `parser.go`, `optimizer.go`, `utils.go`, `regexp_cache.go`, `binaryop/funcs.go` |
| `Parsers/MetricsQL/FunctionNames` | the function tables of `metricsql`'s `rollup.go`, `transform.go`, `aggr.go`, `binary_op.go` |
| `Parsers/MetricsQL/GoCompat/*` | Go's `math` (incl. `exp_amd64.s`, `log_amd64.s`), `strconv`, `sort`, `unicode`, `math/rand`; quicktemplate |
| `Storages/TimeSeries/MetricsQL/{Eval, EvalConfig}` | `app/vmselect/promql/eval.go` |
| `Storages/TimeSeries/MetricsQL/{Exec, BinaryOp, Rollup, Aggr, AggrIncremental, Transform}` | `app/vmselect/promql/{exec, binary_op, rollup, aggr, aggr_incremental, transform}.go` |
| `Storages/TimeSeries/MetricsQL/Timeseries` | `lib/storage/metric_name.go`, `app/vmselect/promql/timeseries.go` |
| `Storages/TimeSeries/MetricsQL/Decimal` | `lib/decimal/decimal.go`, `lib/fastnum/fastnum.go` |
| `Storages/TimeSeries/MetricsQL/QueryRunner` | `app/vmselect/prometheus/prometheus.go` (`QueryHandler`, `queryRangeHandler`) |

## Following a new VictoriaMetrics release

Upgrade when users need a change, not on every release: the feature is experimental.

1. Diff the Go files of the table above between the pinned versions and the new ones (VictoriaMetrics and `metricsql`).
2. Port the changes that alter results into the matching C++ files, keeping Go's structure and order of operations, and
   update the versions in the file headers and here. A change in Go's own `math`, `strconv`, `sort` or `unicode` goes
   into `GoCompat`, whose generators are in `gocompat/` (below).
3. Regenerate the references and the tests (next section), and check that the only differences are the intended ones.

## Regenerating the tests

```bash
utils/metricsql-reference/capture_references.sh /path/to/work/dir
```

It clones and patches VictoriaMetrics, builds `vmstorage`, `vminsert` and `vmselect`, and:

1. dumps the actual results of VictoriaMetrics' own evaluator tests (`exec_test.go` and the other data-driven tests of
   `app/vmselect/promql`) with the scripts in `dump/`, which make copies of the tests that write the results instead of
   comparing them (build tag `dump`);
2. writes the HTTP corpus (`http_corpus.py`: samples, `vmselect` flags and requests), starts a VictoriaMetrics cluster,
   loads the samples through Prometheus remote write, records every response, and exports the samples as VictoriaMetrics
   stored them (`capture_http_references.py`);
3. generates the stateless tests (`generate_stateless_tests.py`).

The tests insert the stored samples into ClickHouse, as samples archived from VictoriaMetrics would be: VictoriaMetrics
stores values as decimals and deduplicates samples when it stores them, so the stored samples, not the corpus, are what
it computes on. To keep ClickHouse's own deduplication tested, the generator adds a decoy sample just before every
fifth stored one, which `-dedup.minScrapeInterval` must remove.

The `vmselect` flags of the corpus must match the settings of the tests (`clickhouse_settings` in `http_corpus.py`).

The evaluator came in stages, one family of functions at a time, and each stage has its own tests: a case belongs to
the stage of the latest family its query calls (core, window functions, aggregate functions, transform functions).

## `GoCompat`

`gocompat/` holds the Go programs that `src/Parsers/MetricsQL/GoCompat` depends on, run with Go 1.26:

- `unigen` writes the Unicode tables of `Unicode.cpp` from Go's `unicode` package:
  `cd gocompat && go run ./unigen tables.inc`, then replace the tables in `Unicode.cpp` with `tables.inc`.
- `vecgen` prints the digests that `GoCompat/tests/gtest_gocompat.cpp` checks. Go's pure-Go math fuses multiply-adds on
  arm64, so run it with amd64 semantics: `GOARCH=amd64 go build -o vecgen_amd64 ./vecgen && arch -x86_64 ./vecgen_amd64`
  (macOS, Rosetta), and replace the generated block of the test with its output.
