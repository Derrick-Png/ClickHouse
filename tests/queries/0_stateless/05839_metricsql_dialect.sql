-- Tags: no-fasttest
-- The `metricsql` dialect and the table functions: the gate, recovery with `SET`, named arguments, and errors.

SET enable_time_series_table = 1;
DROP TABLE IF EXISTS ts;
CREATE TABLE ts ENGINE = TimeSeries;

-- The gate: the table functions are rejected while `enable_metricsql_dialect` is off.
SET enable_metricsql_dialect = 0;
SELECT * FROM metricsqlQuery(ts, '1', fromUnixTimestamp64Milli(1000000)); -- { serverError SUPPORT_IS_DISABLED }

-- `SET` is still parsed as SQL in the `metricsql` dialect while the gate is off, so a session can switch the gate on,
-- or the dialect back.
SET metricsql_table = 'ts';
SET dialect = 'metricsql';
SET enable_metricsql_dialect = 1;
SET metricsql_evaluation_time = 1000;
SET metricsql_exp_with_fma = 0;

-- A constant: one series without labels.
1 + 1;
-- `WITH` templates are expanded, and a metric named `set` keeps its meaning (the table is empty).
WITH (x = 2) x * 3;
set;

SET dialect = 'clickhouse';

-- The table functions return a row per point for `metricsqlQuery` and a row per series for `metricsqlQueryRange`.
SELECT tags, toUnixTimestamp64Milli(timestamp), value FROM metricsqlQuery(ts, '2 ^ 0.5', fromUnixTimestamp64Milli(1000000));
SELECT tags, arrayMap(s -> (toUnixTimestamp64Milli(s.1), s.2), samples)
FROM metricsqlQueryRange(ts, '1 / 3', fromUnixTimestamp64Milli(1000000), fromUnixTimestamp64Milli(2000000), toIntervalMillisecond(200000));

-- Named arguments are the request parameters of `/api/v1/query` and `/api/v1/query_range`.
SELECT value FROM metricsqlQuery(ts, '1 / 3', fromUnixTimestamp64Milli(1000000), round_digits = 3);
SELECT arrayMap(s -> s.2, samples)
FROM metricsqlQueryRange(ts, '2 / 3', fromUnixTimestamp64Milli(1000000), fromUnixTimestamp64Milli(2000000), toIntervalMillisecond(200000), round_digits = 2, nocache = 1);
SELECT * FROM metricsqlQuery(ts, '1', fromUnixTimestamp64Milli(1000000), foo = 1); -- { serverError BAD_ARGUMENTS }
-- `step` is positional in `metricsqlQueryRange`.
SELECT * FROM metricsqlQueryRange(ts, '1', fromUnixTimestamp64Milli(1000000), fromUnixTimestamp64Milli(2000000), toIntervalMillisecond(200000), step = 1); -- { serverError BAD_ARGUMENTS }

-- `max_query_size` limits the length of a MetricsQL query, as `-search.maxQueryLen` does; here a short SQL query builds a long one.
SELECT count() FROM metricsqlQuery(ts, repeat('1 + ', 100) || '1', fromUnixTimestamp64Milli(1000000)) SETTINGS max_query_size = 300; -- { serverError BAD_ARGUMENTS }
SELECT count() FROM metricsqlQuery(ts, repeat('1 + ', 50) || '1', fromUnixTimestamp64Milli(1000000)) SETTINGS max_query_size = 300;

-- Errors.
SELECT * FROM metricsqlQuery(ts, 'sum(', fromUnixTimestamp64Milli(1000000)); -- { serverError SYNTAX_ERROR }
SELECT * FROM metricsqlQuery(ts, 'foo{bar=~"("}', fromUnixTimestamp64Milli(1000000)); -- { serverError SYNTAX_ERROR }
SELECT * FROM metricsqlQueryRange(ts, '1', fromUnixTimestamp64Milli(1000000), fromUnixTimestamp64Milli(2000000), 0); -- { serverError BAD_ARGUMENTS }
SELECT * FROM metricsqlQuery(ts); -- { serverError NUMBER_OF_ARGUMENTS_DOESNT_MATCH }

DROP TABLE ts;
