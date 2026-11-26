#pragma once

#include <Storages/StorageWithCommonVirtualColumns.h>


namespace DB
{

/// Represents a storage for the table functions `metricsqlQuery` and `metricsqlQueryRange`,
/// which evaluate a MetricsQL query over a TimeSeries table the way VictoriaMetrics `vmselect` does.
class StorageMetricsQLQuery : public StorageWithCommonVirtualColumns
{
public:
    struct Configuration
    {
        StorageID time_series_storage_id = StorageID::createEmpty();
        String query;
        bool over_range = false;
        /// Milliseconds.
        Int64 time = 0;
        Int64 start = 0;
        Int64 end = 0;
        Int64 step = 0;
    };

    static Configuration getConfiguration(ASTs & args, const ContextPtr & context, bool over_range);

    /// The columns: `tags`, `timestamp`, `value` for `metricsqlQuery` (a row per sample); `tags`, `samples` for `metricsqlQueryRange`.
    static ColumnsDescription getColumns(bool over_range);

    StorageMetricsQLQuery(const StorageID & table_id_, const ColumnsDescription & columns_, const Configuration & config_);

    std::string getName() const override { return "MetricsQLQuery"; }

    static VirtualColumnsDescription createVirtuals();

    bool parallelizeOutputAfterReading(ContextPtr) const override { return false; }

    using StorageWithCommonVirtualColumns::read;

    Pipe read(
        const Names & column_names,
        const StorageSnapshotPtr & storage_snapshot,
        SelectQueryInfo & query_info,
        ContextPtr context,
        QueryProcessingStage::Enum processed_stage,
        size_t max_block_size,
        size_t num_streams) override;

private:
    Configuration config;
};

}
