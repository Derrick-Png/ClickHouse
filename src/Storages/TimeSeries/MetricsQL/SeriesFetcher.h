#pragma once

#include <Interpreters/Context_fwd.h>
#include <Interpreters/StorageID.h>
#include <Storages/TimeSeries/MetricsQL/EvalConfig.h>


namespace DB::MetricsQL
{

/// Reads the series of a MetricsQL selector from a `TimeSeries` table, the way `vmselect` gets them from `vmstorage`:
/// it runs `timeSeriesSelector` once per `or` branch of the filters, drops NaN values other than staleness markers
/// (VictoriaMetrics doesn't store them), deduplicates the samples by `-dedup.minScrapeInterval`, puts the tags in
/// VictoriaMetrics' storage order and checks the series and samples limits. The values are used as stored: samples archived
/// from VictoriaMetrics already hold the decimal-rounded values it stores.
/// The series are returned sorted by name, so the results don't depend on the order of rows in the table.
class SeriesFetcher final : public ISeriesFetcher
{
public:
    SeriesFetcher(ContextPtr context_, StorageID time_series_storage_id_, std::shared_ptr<const EvalSettings> settings_);

    std::vector<FetchedSeries> fetch(const SearchQuery & query) override;

private:
    ContextPtr context;
    StorageID time_series_storage_id;
    std::shared_ptr<const EvalSettings> settings;
};

}
