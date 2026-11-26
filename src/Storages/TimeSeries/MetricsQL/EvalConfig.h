#pragma once

/// Ported from VictoriaMetrics `app/vmselect/promql/eval.go` (`EvalConfig`) and the `vmselect` command-line flags
/// the evaluator reads (Apache-2.0), github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster.

#include <Storages/TimeSeries/MetricsQL/Timeseries.h>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>


namespace DB::MetricsQL
{

struct LabelFilter;

/// The `vmselect` command-line flags that change query results. VictoriaMetrics reads them from globals;
/// here they come from the `metricsql_*` settings. The defaults are VictoriaMetrics' defaults.
struct EvalSettings
{
    /// `-search.minStalenessInterval`, milliseconds.
    Int64 min_staleness_interval = 0;
    /// `-search.maxStalenessInterval`, milliseconds.
    Int64 max_staleness_interval = 0;
    /// `-search.maxLookback`, milliseconds.
    Int64 max_lookback = 0;
    /// `-search.setLookbackToStep`
    bool set_lookback_to_step = false;
    /// `-search.latencyOffset`, milliseconds.
    Int64 latency_offset = 30'000;
    /// `-search.maxStepForPointsAdjustment`, milliseconds.
    Int64 max_step_for_points_adjustment = 60'000;
    /// `-search.disableCache`: VictoriaMetrics then neither aligns start/end nor sorts tags of cacheable results.
    bool disable_cache = false;
    /// `-search.noStaleMarkers`
    bool no_stale_markers = false;
    /// `-search.treatDotsAsIsInRegexps`
    bool treat_dots_as_is_in_regexps = false;
    /// `-search.disableImplicitConversion`
    bool disable_implicit_conversion = false;
    /// `-search.maxPointsPerTimeseries`
    Int64 max_points_per_series = 30'000;
    /// `-search.maxPointsSubqueryPerTimeseries`
    Int64 max_points_subquery_per_series = 100'000;
    /// `-search.maxUniqueTimeseries` (0: no limit set in `vmselect`)
    Int64 max_unique_timeseries = 0;
    /// `-search.maxBinaryOpPushdownLabelValues`
    Int64 max_binary_op_pushdown_label_values = 100;
    /// `-search.maxSamplesPerQuery`
    Int64 max_samples_per_query = 1'000'000'000;
    /// `-search.maxSamplesPerSeries`
    Int64 max_samples_per_series = 30'000'000;
    /// `-search.maxSeriesPerAggrFunc`
    Int64 max_series_per_aggr_func = 1'000'000;
    /// `-search.maxResponseSeries` (0: no limit)
    Int64 max_response_series = 0;
    /// `-search.maxQueryLen`, bytes (0: no limit)
    Int64 max_query_len = 16384;
    /// `-dedup.minScrapeInterval`, milliseconds (0: no deduplication).
    Int64 dedup_min_scrape_interval = 0;
    /// Whether Go's `math.Exp` takes its FMA path (amd64 CPUs with AVX and FMA).
    bool exp_with_fma = true;
    /// The time zone of the `vmselect` host (`time.Local`), an IANA name; empty means UTC.
    String timezone;
};

/// A search for series: `storage.SearchQuery` in VictoriaMetrics.
struct SearchQuery
{
    /// The filters of a selector, one list per `or` branch (`me.LabelFilterss` joined with the enforced filters).
    std::vector<std::vector<LabelFilter>> label_filterss;
    /// The time range of the samples, inclusive, milliseconds.
    Int64 min_timestamp = 0;
    Int64 max_timestamp = 0;
    /// The limit on the number of matching series (`MaxSeries`), 0 means no limit.
    Int64 max_series = 0;
};

/// A series read from storage: `netstorage.Result`. The tags are in storage order (see `MetricName::sortTagsCanonical`),
/// the samples are sorted by timestamp and deduplicated.
struct FetchedSeries
{
    MetricName metric_name;
    std::vector<Float64> values;
    std::vector<Int64> timestamps;
};

/// Reads series from storage. The evaluator calls it for every selector it evaluates, the way `vmselect` calls
/// `netstorage.ProcessSearchQuery`. The returned series must be in a fixed order (the evaluator keeps it).
class ISeriesFetcher
{
public:
    virtual ~ISeriesFetcher() = default;
    virtual std::vector<FetchedSeries> fetch(const SearchQuery & query) = 0;
};

using SeriesFetcherPtr = std::shared_ptr<ISeriesFetcher>;

/// `QueryStats`: shared by all the copies of an `EvalConfig` made while evaluating one query.
struct QueryStats
{
    std::atomic<Int64> series_fetched = 0;
    std::atomic<Int64> memory_usage = 0;

    void addSeriesFetched(Int64 n) { series_fetched += n; }
};

/// `EvalConfig` from `eval.go`, without the fields of the cluster's multi-tenant and partial-response paths
/// (tenant 0 never needs them) and of the rollup result cache, which is not ported.
struct EvalConfig
{
    Int64 start = 0;
    Int64 end = 0;
    Int64 step = 0;

    /// The maximum number of time series which can be scanned by the query; 0 means no limit.
    Int64 max_series = 0;

    /// The limit on the number of points which can be generated per each returned time series.
    Int64 max_points_per_series = 0;

    /// Whether the response must not be cached. The cache isn't ported, but this changes the results:
    /// see `mayCache`.
    bool no_cache = false;

    /// Whether repeated cacheable binary op subexpressions can be optimized.
    bool optimize_repeated_binary_op_subexprs = false;

    /// Analog of `-query.lookback-delta` from Prometheus.
    Int64 lookback_delta = 0;

    /// How many decimal digits after the point to leave in the response; 100 means no rounding.
    int round_digits = 100;

    /// Additional label filters to use in the query (`extra_label`, `extra_filters`).
    std::vector<std::vector<LabelFilter>> enforced_tag_filterss;

    std::shared_ptr<const EvalSettings> settings;
    SeriesFetcherPtr fetcher;
    std::shared_ptr<QueryStats> query_stats;

    /// Called regularly during evaluation; throws if the query was cancelled. May be empty.
    std::function<void()> check_cancelled;

    /// `copyEvalConfig`: everything except the cached shared timestamps.
    std::shared_ptr<EvalConfig> copy() const;

    /// `validate`
    void validate() const;

    /// `MayCache`
    bool mayCache() const;

    /// `getSharedTimestamps`: computed once per config.
    TimestampsPtr getSharedTimestamps() const;

private:
    mutable TimestampsPtr shared_timestamps;
};

using EvalConfigPtr = std::shared_ptr<EvalConfig>;

}
