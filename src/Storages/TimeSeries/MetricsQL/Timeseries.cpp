/// Ported from VictoriaMetrics `lib/storage/metric_name.go` and `app/vmselect/promql/timeseries.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster.

#include <Storages/TimeSeries/MetricsQL/Timeseries.h>
#include <Storages/TimeSeries/MetricsQL/Common.h>

#include <Parsers/MetricsQL/GoCompat/Sort.h>
#include <Parsers/MetricsQL/GoCompat/Strconv.h>

#include <algorithm>
#include <unordered_map>


namespace DB::MetricsQL
{

namespace
{

constexpr std::string_view metric_group_tag_key = "__name__";

bool hasTag(const std::vector<String> & tags, std::string_view key)
{
    return std::find(tags.begin(), tags.end(), key) != tags.end();
}

/// `commonTagKeys` from `lib/storage/metric_name.go`: job-like tags go first, then instance-like tags.
/// The values must not change: they define the order of tags in storage.
const std::unordered_map<std::string_view, std::string_view> & commonTagKeys()
{
    static const auto map = []
    {
        std::vector<std::pair<std::string_view, std::string_view>> lower_case = {
            {"namespace", std::string_view("\x00\x00\x00", 3)},
            {"ns", std::string_view("\x00\x00\x01", 3)},
            {"datacenter", std::string_view("\x00\x00\x08", 3)},
            {"dc", std::string_view("\x00\x00\x09", 3)},
            {"environment", std::string_view("\x00\x00\x0c", 3)},
            {"env", std::string_view("\x00\x00\x0d", 3)},
            {"cluster", std::string_view("\x00\x00\x10", 3)},
            {"service", std::string_view("\x00\x00\x18", 3)},
            {"job", std::string_view("\x00\x00\x20", 3)},
            {"model", std::string_view("\x00\x00\x28", 3)},
            {"type", std::string_view("\x00\x00\x30", 3)},
            {"sensor_type", std::string_view("\x00\x00\x38", 3)},
            {"SensorType", std::string_view("\x00\x00\x38", 3)},
            {"db", std::string_view("\x00\x00\x40", 3)},
            {"instance", std::string_view("\x00\x01\x00", 3)},
            {"host", std::string_view("\x00\x01\x08", 3)},
            {"server", std::string_view("\x00\x01\x10", 3)},
            {"pod", std::string_view("\x00\x01\x18", 3)},
            {"node", std::string_view("\x00\x01\x20", 3)},
            {"device", std::string_view("\x00\x01\x28", 3)},
            {"tenant", std::string_view("\x00\x01\x30", 3)},
            {"client", std::string_view("\x00\x01\x38", 3)},
            {"name", std::string_view("\x00\x01\x40", 3)},
            {"measurement", std::string_view("\x00\x01\x48", 3)},
        };
        /// Go adds an upper-case variant of each key: `strings.ToUpper(k[:1]) + k[1:]` (all keys are ASCII).
        static std::vector<String> upper_case_storage;
        upper_case_storage.reserve(lower_case.size());
        for (const auto & [key, value] : lower_case)
        {
            String upper{key};
            if (upper[0] >= 'a' && upper[0] <= 'z')
                upper[0] = static_cast<char>(upper[0] - 'a' + 'A');
            upper_case_storage.push_back(std::move(upper));
        }
        std::unordered_map<std::string_view, std::string_view> res;
        for (size_t i = 0; i < lower_case.size(); ++i)
        {
            res[lower_case[i].first] = lower_case[i].second;
            res[upper_case_storage[i]] = lower_case[i].second;
        }
        return res;
    }();
    return map;
}

std::string_view normalizeTagKey(std::string_view key)
{
    const auto & map = commonTagKeys();
    auto it = map.find(key);
    if (it == map.end())
        return key;
    return it->second;
}

void appendSizedString(String & dst, std::string_view s)
{
    UInt64 size = s.size();
    dst.append(reinterpret_cast<const char *>(&size), sizeof(size));
    dst.append(s);
}

}


void MetricName::reset()
{
    metric_group.clear();
    tags.clear();
}

void MetricName::addTag(std::string_view key, std::string_view value)
{
    if (key == metric_group_tag_key)
    {
        metric_group.append(value);
        return;
    }
    tags.push_back(Tag{String{key}, String{value}});
}

void MetricName::removeTagsOn(const std::vector<String> & on_tags)
{
    if (!hasTag(on_tags, metric_group_tag_key))
        resetMetricGroup();
    std::vector<Tag> old_tags = std::move(tags);
    tags.clear();
    if (on_tags.empty())
        return;
    for (auto & tag : old_tags)
    {
        if (hasTag(on_tags, tag.key))
            addTag(tag.key, tag.value);
    }
}

void MetricName::removeTag(std::string_view key)
{
    if (key == metric_group_tag_key)
    {
        resetMetricGroup();
        return;
    }
    std::erase_if(tags, [&](const Tag & tag) { return tag.key == key; });
}

void MetricName::removeTagsIgnoring(const std::vector<String> & ignoring_tags)
{
    if (ignoring_tags.empty())
        return;
    if (hasTag(ignoring_tags, metric_group_tag_key))
        resetMetricGroup();
    std::vector<Tag> old_tags = std::move(tags);
    tags.clear();
    for (auto & tag : old_tags)
    {
        if (!hasTag(ignoring_tags, tag.key))
            addTag(tag.key, tag.value);
    }
}

const String * MetricName::getTagValue(std::string_view key) const
{
    if (key == metric_group_tag_key)
        return &metric_group;
    for (const auto & tag : tags)
    {
        if (tag.key == key)
            return &tag.value;
    }
    return nullptr;
}

std::string_view MetricName::getTagValueOrEmpty(std::string_view key) const
{
    const String * value = getTagValue(key);
    return value ? std::string_view{*value} : std::string_view{};
}

void MetricName::setTag(std::string_view key, std::string_view value)
{
    for (auto & tag : tags)
    {
        if (tag.key == key)
        {
            tag.value = String{value};
            return;
        }
    }
    addTag(key, value);
}

void MetricName::setTags(
    const std::vector<String> & add_tags, std::string_view prefix, const std::vector<String> & skip_tags, const MetricName & src)
{
    if (add_tags.size() == 1 && add_tags[0] == "*")
    {
        /// `setAllTags`: copy all the tags except `skip_tags`. The source is copied first, since `src` may be `*this`.
        std::vector<Tag> src_tags = src.tags;
        for (const auto & tag : src_tags)
        {
            if (hasTag(skip_tags, tag.key))
                continue;
            setTag(String{prefix} + tag.key, tag.value);
        }
        return;
    }
    for (const auto & tag_name : add_tags)
    {
        if (hasTag(skip_tags, tag_name))
            continue;
        if (tag_name == metric_group_tag_key)
        {
            metric_group = src.metric_group;
            continue;
        }
        const Tag * src_tag = nullptr;
        for (const auto & t : src.tags)
        {
            if (t.key == tag_name)
            {
                src_tag = &t;
                break;
            }
        }
        if (!src_tag)
        {
            removeTag(tag_name);
            continue;
        }
        String value = src_tag->value;
        setTag(String{prefix} + tag_name, value);
    }
}

void MetricName::sortTagsCanonical()
{
    if (tags.empty())
        return;

    struct CanonicalTag
    {
        String key;
        Tag tag;
    };
    std::vector<CanonicalTag> cts;
    cts.reserve(tags.size());
    for (const auto & tag : tags)
        cts.push_back(CanonicalTag{String{normalizeTagKey(tag.key)}, tag});

    /// Go uses `sort.Stable`, which keeps the order of tags with duplicate keys.
    GoCompat::sortSliceStable(cts.begin(), cts.end(), [](const CanonicalTag & a, const CanonicalTag & b) { return a.key < b.key; });

    size_t j = 0;
    const String * prev_key = nullptr;
    for (auto & ct : cts)
    {
        if (j > 0 && prev_key && ct.tag.key == *prev_key)
        {
            /// Overwrite the previous tag with duplicate key.
            --j;
        }
        else
        {
            prev_key = &ct.tag.key;
        }
        tags[j] = ct.tag;
        ++j;
    }
    tags.resize(j);
}

void MetricName::sortTagsByKey()
{
    auto less = [](const Tag & a, const Tag & b) { return a.key < b.key; };
    if (!GoCompat::isSorted(tags.begin(), tags.end(), less))
        GoCompat::sortSlice(tags.begin(), tags.end(), less);
}

String MetricName::toString() const
{
    MetricName copy = *this;
    copy.sortTagsCanonical();
    String res = copy.metric_group;
    res += '{';
    for (size_t i = 0; i < copy.tags.size(); ++i)
    {
        if (i > 0)
            res += ',';
        res += copy.tags[i].key;
        res += '=';
        GoCompat::appendQuote(res, copy.tags[i].value);
    }
    res += '}';
    return res;
}

String MetricName::toStringSortedByKey()
{
    String res = metric_group;
    sortTagsByKey();
    res += '{';
    for (size_t i = 0; i < tags.size(); ++i)
    {
        res += tags[i].key;
        res += '=';
        GoCompat::appendQuote(res, tags[i].value);
        if (i + 1 < tags.size())
            res += ", ";
    }
    res += '}';
    return res;
}

void MetricName::appendKey(String & dst) const
{
    appendSizedString(dst, metric_group);
    for (const auto & tag : tags)
    {
        appendSizedString(dst, tag.key);
        appendSizedString(dst, tag.value);
    }
}

String MetricName::key() const
{
    String res;
    appendKey(res);
    return res;
}

bool metricNameLess(const MetricName & a, const MetricName & b)
{
    if (a.metric_group != b.metric_group)
        return a.metric_group < b.metric_group;
    const auto & ats = a.tags;
    const auto & bts = b.tags;
    for (size_t i = 0; i < ats.size(); ++i)
    {
        if (i >= bts.size())
            return false;
        if (ats[i].key != bts[i].key)
            return ats[i].key < bts[i].key;
        if (ats[i].value != bts[i].value)
            return ats[i].value < bts[i].value;
    }
    return ats.size() < bts.size();
}

TimeseriesPtr copyTimeseriesShallowTimestamps(const Timeseries & src)
{
    auto ts = std::make_shared<Timeseries>();
    ts->metric_name = src.metric_name;
    ts->values = src.values;
    ts->timestamps = src.timestamps;
    return ts;
}

TimeseriesPtr copyTimeseriesMetricNames(const Timeseries & src)
{
    return copyTimeseriesShallowTimestamps(src);
}

TimestampsPtr makeTimestamps(Int64 start, Int64 end, Int64 step)
{
    auto timestamps = std::make_shared<Timestamps>();
    size_t points = static_cast<size_t>(1 + (end - start) / step);
    timestamps->resize(points);
    for (auto & t : *timestamps)
    {
        t = start;
        start += step;
    }
    return timestamps;
}

String marshalMetricNameSorted(MetricName & mn)
{
    mn.sortTagsByKey();
    return mn.key();
}

String marshalMetricTagsSorted(MetricName & mn)
{
    mn.sortTagsByKey();
    String res;
    for (const auto & tag : mn.tags)
    {
        appendSizedString(res, tag.key);
        appendSizedString(res, tag.value);
    }
    return res;
}

String stringMetricName(MetricName & mn)
{
    return mn.toStringSortedByKey();
}

String stringMetricTags(MetricName & mn)
{
    String res = mn.toStringSortedByKey();
    return res.substr(mn.metric_group.size());
}

}
