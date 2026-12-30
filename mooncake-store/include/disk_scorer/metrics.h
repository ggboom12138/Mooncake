// SPDX-License-Identifier: Apache-2.0
// Metrics for the SSD state-aware disk scorer.  26 Prometheus
// definitions (6 scoring + 19 raw sensor gauges + 1 counter).
// Uses the same ylt::metric plumbing as SsdMetric (client_metric.h).
//
// Labels: every metric carries path (mount root) and device (block
// device name).  The sub_score gauge additionally carries metric
// (one of the 15 sub-metric names), producing 15 time series per
// disk.  The counter only appears after a failure.
//
// -1 means "reading cannot be obtained"; zero is a valid
// measurement.

#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include <ylt/metric.hpp>

#include "disk_scorer/collector.h"

namespace mooncake {

class DiskScorerMetrics {
   public:
    // Initialize with per-disk labels (path, device pairs).
    // Must be called before any Publish* method.
    void Init(const std::vector<std::string>& paths,
              const std::vector<std::string>& devices);

    // Publish the scoring results for one disk after a
    // collection/scoring cycle.  sub_scores maps sub-metric name
    // to its [0, 1] score (or nullopt for not measured).
    void PublishScoring(
        size_t disk_index,
        double smoothed_score,      // [0, 10000]
        double raw_score,           // [0, 10000] (unsmoothed)
        double coverage,            // [0, 1]
        bool is_unknown,            // coverage < 0.5
        double pick_weight,         // [0, 1] (after floor)
        const std::map<std::string, std::optional<double>>&
            sub_scores);

    // Publish the raw sensor readings for one disk.
    // Unreadable readings are set to -1 (never 0).
    void PublishRaw(size_t disk_index, const RawMetrics& raw);

    // Increment the probe failure counter for one disk.
    void IncrementProbeFailed(size_t disk_index);

    // Serialize all metrics to a string (for the /metrics endpoint).
    void Serialize(std::string& out) const;

   private:
    bool initialized_ = false;

    struct PerDiskMetrics {
        // --- Scoring gauges (6) ---
        ylt::metric::gauge_t score;
        ylt::metric::gauge_t unknown;
        ylt::metric::gauge_t coverage;
        ylt::metric::gauge_t route_weight;
        ylt::metric::gauge_t pick_weight;
        ylt::metric::basic_dynamic_gauge<double, 2> sub_score;

        // --- Raw sensor gauges (19) ---
        ylt::metric::gauge_t raw_temp_c;
        ylt::metric::gauge_t raw_spare_pct;
        ylt::metric::gauge_t raw_pct_used;
        ylt::metric::gauge_t sys_chassis_temp_c;
        ylt::metric::gauge_t sys_cpu_temp_c;
        ylt::metric::gauge_t raw_cap_ratio;
        ylt::metric::gauge_t raw_aqu_sz;
        ylt::metric::gauge_t raw_write_latency_ms;
        ylt::metric::gauge_t raw_util_pct;
        ylt::metric::gauge_t probe_w_bw_mbps;
        ylt::metric::gauge_t probe_r_bw_mbps;
        ylt::metric::gauge_t probe_w_iops;
        ylt::metric::gauge_t probe_r_iops;
        ylt::metric::gauge_t probe_w_lat_ms;
        ylt::metric::gauge_t probe_r_lat_ms;
        ylt::metric::gauge_t probe_age_seconds;
        ylt::metric::gauge_t allocated_gb;
        ylt::metric::gauge_t total_cache_gb;
        ylt::metric::gauge_t used_gb;

        // --- Counter (1) ---
        ylt::metric::counter_t probe_failed_total;

        PerDiskMetrics(const std::string& path,
                       const std::string& device);
    };

    std::vector<std::unique_ptr<PerDiskMetrics>> per_disk_;

    static double Or(const std::optional<double>& v) {
        return v.value_or(-1.0);
    }
};

}  // namespace mooncake
