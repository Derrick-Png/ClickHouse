# MetricsQL reference data

The stateless MetricsQL tests (`tests/queries/0_stateless/*_metricsql_*`) compare ClickHouse with VictoriaMetrics. Their
expected outputs are not written by hand: they are the actual responses of VictoriaMetrics, captured by the scripts here.

The reference is VictoriaMetrics `v1.148.0-cluster` with the result-changing changes of the 1.148.x patch releases applied
(`vm-v1.148.0-cluster-fixes.patch`), since the 1.148.x patch releases have no public source tags of their own:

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

## Regenerating the tests

```bash
utils/metricsql-reference/capture_references.sh /path/to/work/dir
```

It clones and patches VictoriaMetrics, builds `vmstorage`, `vminsert` and `vmselect`, and:

1. dumps the actual results of VictoriaMetrics' own evaluator tests (`exec_test.go` and the other data-driven tests of
   `app/vmselect/promql`) with the scripts in `dump/`, which make copies of the tests that write the results instead of
   comparing them (build tag `dump`);
2. writes the HTTP corpus (`http_corpus.py`: samples, `vmselect` flags and requests), starts a VictoriaMetrics cluster, loads
   the samples through Prometheus remote write and records every response (`capture_http_references.py`);
3. generates the stateless tests (`generate_stateless_tests.py`).

The `vmselect` flags of the corpus must match the profile of the `metricsql` test user (`tests/config/users.d/metricsql.xml`).
