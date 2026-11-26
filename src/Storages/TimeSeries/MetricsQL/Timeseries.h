#pragma once

/// Ported from VictoriaMetrics `lib/storage/metric_name.go` and `app/vmselect/promql/timeseries.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster.

#include <base/types.h>

#include <memory>
#include <string_view>
#include <vector>


namespace DB::MetricsQL
{

/// A label of a series: `Tag` in VictoriaMetrics.
struct Tag
{
    String key;
    String value;

    bool operator==(const Tag &) const = default;
};

/// The name of a series: the metric name (`__name__`, `MetricGroup` in VictoriaMetrics) and the other labels.
/// The cluster version also holds `AccountID` and `ProjectID`; they are always 0 here (tenant 0), so they are left out.
struct MetricName
{
    String metric_group;
    std::vector<Tag> tags;

    void reset();
    void resetMetricGroup() { metric_group.clear(); }

    /// `AddTag`: appends a tag, or appends `value` to `metric_group` if `key` is `__name__`.
    void addTag(std::string_view key, std::string_view value);

    /// `RemoveTagsOn`: removes all the tags not in `on_tags`; resets `metric_group` unless `on_tags` has `__name__`.
    void removeTagsOn(const std::vector<String> & on_tags);
    /// `RemoveTag`
    void removeTag(std::string_view key);
    /// `RemoveTagsIgnoring`
    void removeTagsIgnoring(const std::vector<String> & ignoring_tags);

    /// `GetTagValue`: `metric_group` for `__name__`; nullptr if there is no such tag (Go returns a nil slice,
    /// which callers can't tell from an empty value, so callers that only read the value can use `getTagValueOrEmpty`).
    const String * getTagValue(std::string_view key) const;
    std::string_view getTagValueOrEmpty(std::string_view key) const;

    /// `SetTags`
    void setTags(const std::vector<String> & add_tags, std::string_view prefix, const std::vector<String> & skip_tags, const MetricName & src);
    /// `SetTagBytes`
    void setTag(std::string_view key, std::string_view value);

    /// `sortTags` from `lib/storage`: the canonical order of tags in storage. Tags are sorted stably by a key in which
    /// common job-like and instance-like names (`job`, `instance`, ...) come first; for duplicate keys the last value wins.
    /// This is the order in which `vmselect` receives the tags of a series from `vmstorage`.
    void sortTagsCanonical();

    /// `sortMetricTags` from `app/vmselect/promql`: sorts tags by key if they are not sorted yet (Go's `sort.Sort`).
    void sortTagsByKey();

    /// `MetricName.String`: `metric_group{k1="v1",k2="v2"}` with canonically sorted tags.
    String toString() const;

    /// `stringMetricName` from `app/vmselect/promql`: `metric_group{k1="v1", k2="v2"}` with tags sorted by key.
    /// Sorts the tags of `this` as a side effect, as the Go code does.
    String toStringSortedByKey();

    /// A byte string identifying the metric name (the metric group and the tags in their current order), for use as a map key.
    /// It plays the role of `MetricName.Marshal` in Go code, which only uses the result for comparisons.
    void appendKey(String & dst) const;
    String key() const;

    bool operator==(const MetricName &) const = default;
};

/// `metricNameLess` from `exec.go`: compares metric groups, then the tags pairwise in their current order.
bool metricNameLess(const MetricName & a, const MetricName & b);

using Timestamps = std::vector<Int64>;
using TimestampsPtr = std::shared_ptr<const Timestamps>;

/// `timeseries` from `app/vmselect/promql`. In Go many series share one timestamps slice; here they share `TimestampsPtr`.
/// Go holds series by pointer (`[]*timeseries`) and functions modify them in place, so they are held by `TimeseriesPtr`.
struct Timeseries
{
    MetricName metric_name;
    std::vector<Float64> values;
    TimestampsPtr timestamps;

    const Timestamps & getTimestamps() const { return *timestamps; }
    size_t size() const { return values.size(); }
};

using TimeseriesPtr = std::shared_ptr<Timeseries>;
using TimeseriesList = std::vector<TimeseriesPtr>;

/// `CopyFromShallowTimestamps`: a new series with a copy of the name and values of `src`, sharing its timestamps.
TimeseriesPtr copyTimeseriesShallowTimestamps(const Timeseries & src);
/// `CopyFromMetricNames`: in Go this shares the values too; here the values are copied.
TimeseriesPtr copyTimeseriesMetricNames(const Timeseries & src);

/// The timestamps start, start + step, ..., end (`getTimestamps` from `eval.go`, without its limit checks).
TimestampsPtr makeTimestamps(Int64 start, Int64 end, Int64 step);

}
