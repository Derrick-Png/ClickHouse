#!/usr/bin/env python3
"""Writes the HTTP test corpus of the MetricsQL tests: samples, `vmselect` flags and requests.

`capture_http_references.py` sends the requests to VictoriaMetrics, `generate_stateless_tests.py` turns the captured
responses into stateless tests that send the same requests to ClickHouse over the same samples.

Usage: http_corpus.py <exec_cases.jsonl> <out.json>
"""

import json
import math
import sys


T0 = 1767225600000  # 2026-01-01T00:00:00Z: far enough in the past that the latency offset and the newest points never apply.
MINUTE = 60 * 1000
STALE_NAN = "7ff0000000000002"


def series(labels, samples):
    return {"labels": labels, "samples": samples}


def counter(start, end, step, increment, resets=(), gaps=()):
    """Samples of a counter on [start, end) every `step` ms; it restarts from 0 at each of `resets`, has no samples in `gaps`."""
    samples = []
    value = 0.0
    t = start
    i = 0
    while t < end:
        if any(t >= a and t < b for a, b in gaps):
            t += step
            continue
        if any(t == r for r in resets):
            value = 0.0
        value = round(value + increment(i), 6)
        samples.append([t, value])
        t += step
        i += 1
    return samples


def make_series():
    s = []
    two_hours = T0 + 120 * MINUTE
    # Counters scraped every 15s; one with a reset and a gap.
    s.append(series({"__name__": "http_requests_total", "job": "api", "instance": "host1:9100", "code": "200"},
                    counter(T0, two_hours, 15000, lambda i: 3 + i % 7, resets=[T0 + 50 * MINUTE], gaps=[(T0 + 70 * MINUTE, T0 + 75 * MINUTE)])))
    s.append(series({"__name__": "http_requests_total", "job": "api", "instance": "host1:9100", "code": "500"},
                    counter(T0, two_hours, 15000, lambda i: 1 if i % 5 == 0 else 0)))
    # A counter scraped every 5s (deduplicated to 15s), with a staleness marker and duplicate timestamps.
    fast = counter(T0, two_hours, 5000, lambda i: 2 + i % 3)
    fast = [p for p in fast if not (T0 + 90 * MINUTE <= p[0] < T0 + 95 * MINUTE)]
    fast.append([T0 + 90 * MINUTE + 1000, STALE_NAN])
    fast.append([T0 + 30 * MINUTE, 999.0])  # A duplicate of an existing timestamp: deduplication keeps the bigger value.
    fast.sort(key=lambda p: p[0])
    s.append(series({"__name__": "http_requests_total", "job": "api", "instance": "host2:9100", "code": "200"}, fast))
    # A counter with fractional increments, every 30s.
    s.append(series({"__name__": "http_requests_total", "job": "web", "instance": "host3:9100", "code": "200", "env": "prod"},
                    counter(T0, two_hours, 30000, lambda i: 0.25 * (1 + i % 4))))
    # Gauges with fractional values of similar magnitude.
    for host, base in (("host1:9100", 1.5e9), ("host2:9100", 2.25e9), ("host3:9100", 7.75e8)):
        s.append(series({"__name__": "node_memory_free_bytes", "job": "node", "instance": host},
                        [[T0 + i * 15000, base + ((i * 7919) % 1000) * 4096.5] for i in range(480)]))
    for host, base in (("host1:9100", 0.1), ("host2:9100", 0.3)):
        s.append(series({"__name__": "node_load1", "job": "node", "instance": host},
                        [[T0 + i * 15000, round(base + ((i * 37) % 100) / 100.0, 2)] for i in range(480)]))
    # CPU counters by mode and cpu.
    for cpu in ("0", "1"):
        for k, mode in enumerate(("idle", "user", "system")):
            s.append(series({"__name__": "node_cpu_seconds_total", "job": "node", "instance": "host1:9100", "cpu": cpu, "mode": mode},
                            counter(T0, two_hours, 15000, lambda i, k=k: round(0.5 + k * 3.25 + (i % 11) * 0.125, 3))))
    # A classic histogram.
    for le, share in (("0.1", 0.5), ("0.5", 0.8), ("1", 0.95), ("+Inf", 1.0)):
        s.append(series({"__name__": "http_request_duration_seconds_bucket", "job": "api", "instance": "host1:9100", "le": le},
                        counter(T0, two_hours, 15000, lambda i, share=share: math.floor((10 + i % 9) * share))))
    # Irregular sample times, a few milliseconds apart and minutes apart, as in VictoriaMetrics' rollup tests.
    irregular = [5, 15, 24, 36, 49, 60, 78, 80, 97, 115, 120, 130]
    values = [123, 34, 44, 21, 54, 34, 99, 12, 44, 32, 34, 34]
    s.append(series({"__name__": "irregular", "job": "test"},
                    [[T0 + 60 * MINUTE + t * 1000, float(v)] for t, v in zip(irregular, values)]))
    return s


# Window functions and the calls that test them. `m` is replaced by a selector.
ROLLUP_FUNCTIONS = {
    "absent_over_time": ["absent_over_time(m[5m])"],
    "aggr_over_time": ['aggr_over_time(("min_over_time", "max_over_time", "rate"), m[5m])'],
    "ascent_over_time": None, "avg_over_time": None, "changes": None, "changes_prometheus": None,
    "count_eq_over_time": ["count_eq_over_time(m[5m], 10)"], "count_gt_over_time": ["count_gt_over_time(m[5m], 10)"],
    "count_le_over_time": ["count_le_over_time(m[5m], 10)"], "count_ne_over_time": ["count_ne_over_time(m[5m], 10)"],
    "count_over_time": None, "count_values_over_time": ['count_values_over_time("v", m[5m])'],
    "decreases_over_time": None, "default_rollup": None, "delta": None, "delta_prometheus": None, "deriv": None,
    "deriv_fast": None, "descent_over_time": None, "distinct_over_time": None, "duration_over_time": ["duration_over_time(m[5m], 1m)"],
    "first_over_time": None, "geomean_over_time": None, "histogram_over_time": None,
    "hoeffding_bound_lower": ["hoeffding_bound_lower(0.9, m[5m])"], "hoeffding_bound_upper": ["hoeffding_bound_upper(0.9, m[5m])"],
    "holt_winters": ["holt_winters(m[5m], 0.5, 0.5)"], "idelta": None, "ideriv": None, "increase": None,
    "increase_prometheus": None, "increase_pure": None, "increases_over_time": None, "integrate": None, "irate": None,
    "lag": None, "last_over_time": None, "lifetime": None, "mad_over_time": None, "max_over_time": None,
    "median_over_time": None, "min_over_time": None, "mode_over_time": None, "outlier_iqr_over_time": None,
    "predict_linear": ["predict_linear(m[5m], 600)"], "present_over_time": None,
    "quantile_over_time": ["quantile_over_time(0.9, m[5m])"], "quantiles_over_time": ['quantiles_over_time("phi", 0.5, 0.99, m[5m])'],
    "range_over_time": None, "rate": None, "rate_prometheus": None, "rate_over_sum": None, "resets": None,
    "rollup": ["rollup(m[5m])", 'rollup(m[5m], "max")'], "rollup_candlestick": None, "rollup_delta": None, "rollup_deriv": None,
    "rollup_increase": None, "rollup_rate": None, "rollup_scrape_interval": None, "scrape_interval": None,
    "share_gt_over_time": ["share_gt_over_time(m[5m], 10)"], "share_le_over_time": ["share_le_over_time(m[5m], 10)"],
    "share_eq_over_time": ["share_eq_over_time(m[5m], 10)"], "stale_samples_over_time": None, "stddev_over_time": None,
    "stdvar_over_time": None, "sum_eq_over_time": ["sum_eq_over_time(m[5m], 10)"], "sum_gt_over_time": ["sum_gt_over_time(m[5m], 10)"],
    "sum_le_over_time": ["sum_le_over_time(m[5m], 10)"], "sum_over_time": None, "sum2_over_time": None,
    "tfirst_over_time": None, "timestamp": None, "timestamp_with_name": None, "tlast_change_over_time": None,
    "tlast_over_time": None, "tmax_over_time": None, "tmin_over_time": None, "zscore_over_time": None,
}

SELECTORS = [
    'http_requests_total{job="api"}',
    "node_load1",
    "irregular",
]

DATA_QUERIES = [
    # Bare selectors and selector syntax.
    "http_requests_total",
    'http_requests_total{job=~"a.*", code!="500"}',
    '{__name__=~"node_(load1|memory_free_bytes)"}',
    '{job="web" or instance="host2:9100"}',
    "http_requests_total offset 10m",
    "http_requests_total @ 1767229200",
    # Implicit windows and subqueries.
    "rate(http_requests_total)",
    "rate(http_requests_total[5m:1m])",
    "max_over_time(rate(http_requests_total[5m])[30m:])",
    "rate(label_replace(http_requests_total, \"host\", \"$1\", \"instance\", \"([^:]+):.*\")[5m])",
    # Aggregations, with incremental aggregation over window functions.
    # Sums of three or more non-integer series depend on the order VictoriaMetrics adds them in, which varies, so they are rounded.
    "round(sum(rate(http_requests_total[5m])), 0.000000001)",
    "round(sum(rate(http_requests_total[5m])) by (job), 0.000000001)",
    "avg(rate(node_cpu_seconds_total[5m])) by (mode)",
    "max(node_memory_free_bytes) without (instance)",
    "min(node_load1)",
    "count(http_requests_total) by (code)",
    "quantile(0.9, rate(http_requests_total[5m]))",
    "topk(2, rate(http_requests_total[5m]))",
    "bottomk(1, node_load1)",
    "sum(increase(http_requests_total[1h])) by (job)",
    "count_values(\"v\", round(node_load1, 0.5))",
    # `stddev` keeps a running mean, so even with two series its last digit depends on their order.
    "round(stddev(node_load1), 0.000000001)",
    "round(stdvar(node_load1), 0.000000001)",
    "round(stdvar(rate(http_requests_total[5m])) by (job), 0.000000001)",
    "group(http_requests_total) by (job)",
    # `limit N` keeps the first N groups in the order of the series, which is VictoriaMetrics' storage order, so N covers all groups.
    "round(sum(rate(http_requests_total[5m])) by (job), 0.000000001) limit 2",
    # Histograms.
    "histogram_quantile(0.9, sum(rate(http_request_duration_seconds_bucket[5m])) by (le))",
    "histogram_quantile(0.5, rate(http_request_duration_seconds_bucket[5m]))",
    # Binary operators: filter pushdown, vector matching, set operators.
    "round(rate(http_requests_total[5m]) / on(job) group_left sum(rate(http_requests_total[5m])) by (job), 0.000000001)",
    "sum(rate(http_requests_total{code=\"500\"}[5m])) by (instance) / sum(rate(http_requests_total[5m])) by (instance)",
    "node_load1 > 0.5",
    "node_load1 > bool 0.5",
    "0.5 < node_load1",
    "node_load1 == 0.75",
    "http_requests_total{code=\"500\"} or http_requests_total{job=\"web\"}",
    "node_load1 and node_memory_free_bytes",
    "node_load1 unless on(instance) node_load1{instance=\"host1:9100\"}",
    "node_load1 default 0",
    "node_memory_free_bytes / 1024 / 1024",
    "-node_load1 + 1",
    "clamp_min(rate(http_requests_total[5m]), 0.5) keep_metric_names",
    "rate(http_requests_total[5m]) keep_metric_names",
    "label_replace(rate(http_requests_total[5m]), \"host\", \"$1\", \"instance\", \"([^:]+):.*\")",
    "label_join(node_load1, \"x\", \"-\", \"job\", \"instance\")",
    "sort_desc(node_load1)",
    "sort_by_label(http_requests_total, \"instance\", \"code\")",
    "abs(delta(node_load1[10m]))",
    "tan(node_load1)",
    "running_sum(node_load1)",
    "range_avg(node_load1)",
    "absent(nonexistent_metric)",
    "absent(node_load1)",
    "union(node_load1, node_memory_free_bytes)",
    "WITH (r = rate(http_requests_total[5m])) round(r / sum(r), 0.000000001)",
]


def requests_for_exec_corpus(exec_cases):
    out = []
    for case in exec_cases:
        params = {"query": case["query"], "start": f"{case['start'] // 1000}.0", "end": f"{case['end'] // 1000}.0",
                  "step": f"{case['step'] // 1000}", "nocache": "1"}
        if "error" in case:
            # Must-fail queries of exec_test.go use a 100ms step over 1s..2s.
            params = {"query": case["query"], "start": f"{case['start'] / 1000}", "end": f"{case['end'] / 1000}",
                      "step": f"{case['step']}ms", "nocache": "1"}
        out.append({"name": case["name"], "path": "query_range", "params": params})
    return out


def requests_for_data():
    out = []
    start = (T0 + 30 * MINUTE) // 1000
    end = (T0 + 110 * MINUTE) // 1000
    instant = (T0 + 61 * MINUTE + 30000) // 1000
    queries = list(DATA_QUERIES)
    for name, calls in ROLLUP_FUNCTIONS.items():
        for selector in SELECTORS:
            for call in calls or [name + "(m[5m])"]:
                queries.append(call.replace("m[5m]", selector + "[5m]"))
    for query in queries:
        out.append({"name": "range: " + query, "path": "query_range",
                    "params": {"query": query, "start": str(start), "end": str(end), "step": "300", "nocache": "1"}})
        # 61 points: without `nocache`, start and end are aligned to the step and the results go through the cache path.
        # The stateless tests check these through `metricsqlQueryRange`, and a few of them over HTTP.
        out.append({"name": "range cacheable: " + query, "path": "query_range",
                    "params": {"query": query, "start": str(start + 7), "end": str(start + 3607), "step": "60"}})
        out.append({"name": "instant: " + query, "path": "query",
                    "params": {"query": query, "time": str(instant), "nocache": "1"}})
    # Whole-query special cases of /api/v1/query.
    out.append({"name": "raw samples", "path": "query", "params": {"query": "irregular[2m]", "time": str(instant + 90)}})
    out.append({"name": "raw samples with offset", "path": "query",
                "params": {"query": 'http_requests_total{instance="host2:9100"}[1m] offset 30m', "time": str(instant)}})
    out.append({"name": "instant expr[window]", "path": "query",
                "params": {"query": "rate(http_requests_total[5m])[10m:1m]", "time": str(instant), "nocache": "1"}})
    # Parameters.
    out.append({"name": "step 10s", "path": "query_range",
                "params": {"query": "rate(http_requests_total[1m])", "start": str(start), "end": str(start + 600), "step": "10s", "nocache": "1"}})
    out.append({"name": "time formats", "path": "query_range",
                "params": {"query": "node_load1", "start": "2026-01-01T00:30:00Z", "end": "2026-01-01T01:30:00.000+00:00", "step": "5m"}})
    out.append({"name": "extra_label", "path": "query_range",
                "params": {"query": "sum(rate(http_requests_total[5m])) by (instance)", "start": str(start), "end": str(end),
                           "step": "60", "extra_label": "job=api", "nocache": "1"}})
    out.append({"name": "extra_filters", "path": "query_range",
                "params": {"query": "http_requests_total", "start": str(start), "end": str(end), "step": "300",
                           "extra_filters[]": '{code="200",instance=~"host[12].*"}', "nocache": "1"}})
    out.append({"name": "round_digits", "path": "query_range",
                "params": {"query": "rate(http_requests_total[5m])", "start": str(start), "end": str(end), "step": "300",
                           "round_digits": "2", "nocache": "1"}})
    out.append({"name": "max_lookback", "path": "query",
                "params": {"query": "irregular", "time": str(instant + 600), "max_lookback": "1m", "nocache": "1"}})
    # The 1.148.x fixes of time parsing (#11278, #11335): `time()` shows how `time` was read.
    for t in ("1.784144612388E9", "1.784144612388e9", "1.5000000005e9", "1.23456789e9", "1.23e1", "1.234e0", "12345678901234.5123",
              "12", "12.", "12.999999999000000000", "0.1234567890123456789123", "8223372.0", "1700000000", "1700000000.0",
              "1234567890123456789.0e0", "1.123456789x", "2026-01-01T01:00:00+02:00", "2026-01-01", "2026-01"):
        out.append({"name": "time " + t, "path": "query", "params": {"query": "time()", "time": t, "nocache": "1"}})
    # Empty `extra_label` and `extra_filters` are ignored (#11618).
    out.append({"name": "empty extra_label", "path": "query",
                "params": {"query": "sum(node_load1)", "time": str(instant), "extra_label": "", "extra_filters[]": "", "nocache": "1"}})
    out.append({"name": "missing query", "path": "query_range", "params": {"start": str(start)}})
    out.append({"name": "syntax error", "path": "query", "params": {"query": "sum(", "time": str(instant)}})
    return out


def main():
    exec_cases = [json.loads(line) for line in open(sys.argv[1], encoding="utf-8")]
    corpus = {
        "vmselect_flags": ["-dedup.minScrapeInterval=15s", "-search.minStalenessInterval=5m", "-search.queryStats.lastQueriesCount=0"],
        "vmstorage_flags": ["-dedup.minScrapeInterval=15s"],
        "clickhouse_settings": {"metricsql_dedup_min_scrape_interval_ms": 15000, "metricsql_min_staleness_interval_ms": 300000},
        "series": make_series(),
        "requests": requests_for_exec_corpus(exec_cases) + requests_for_data(),
    }
    with open(sys.argv[2], "w", encoding="utf-8") as f:
        json.dump(corpus, f, ensure_ascii=False)


if __name__ == "__main__":
    main()
