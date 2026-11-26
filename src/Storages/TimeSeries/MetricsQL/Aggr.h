#pragma once

/// Ported from VictoriaMetrics `app/vmselect/promql/aggr.go` (Apache-2.0),
/// github.com/VictoriaMetrics/VictoriaMetrics at v1.148.0-cluster + the 1.148.x fixes.
///
/// The declarations shared with the other files of the evaluator are in `Common.h`.

#include <Storages/TimeSeries/MetricsQL/Common.h>

#include <unordered_map>
#include <utility>
#include <vector>


namespace DB::MetricsQL
{

/// A `map[string]V` iterated in insertion order. VictoriaMetrics iterates Go maps, whose order is random, in several
/// places where the order of the result depends on it; the port uses insertion order there, so its order is fixed.
template <typename V>
class InsertionOrderedMap
{
public:
    /// `m[key]` for reading: nullptr if `key` is absent.
    V * find(const String & key)
    {
        auto it = index.find(key);
        return it == index.end() ? nullptr : &entries[it->second].second;
    }

    /// `m[key]` for writing: inserts a default value at the end if `key` is absent.
    V & operator[](const String & key)
    {
        auto [it, inserted] = index.emplace(key, entries.size());
        if (inserted)
            entries.emplace_back(key, V{});
        return entries[it->second].second;
    }

    bool contains(const String & key) const { return index.contains(key); }
    size_t size() const { return entries.size(); }
    bool empty() const { return entries.empty(); }
    void clear()
    {
        entries.clear();
        index.clear();
    }

    auto begin() { return entries.begin(); }
    auto end() { return entries.end(); }

private:
    std::vector<std::pair<String, V>> entries;
    std::unordered_map<String, size_t> index;
};

}
