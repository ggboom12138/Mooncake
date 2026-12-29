// SPDX-License-Identifier: Apache-2.0
// Metrics publisher for the SSD state-aware disk scorer.
// 26 Prometheus definitions (6 scoring + 19 raw + 1 counter).
// Uses the existing ylt::metric plumbing from client_metric.h.

#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "disk_scorer/collector.h"

namespace mooncake {

// Per-disk scoring and raw sensor metrics.  Each gauge is labeled
// with path (mount root) and device (block device name).  The
// sub_score gauge additionally carries the metric label (one of
// the 15 sub-metric names), producing 15 time series per disk.
//
// All gauges use ylt::metric::gauge_t and are registered in the
// same metric registry as SsdMetric, exported through the
// client's existing /metrics endpoint.
//
// -1 means "reading cannot be obtained"; zero is a valid
// measurement.

struct RawMetrics;

class DiskScorerMetrics {
   public:
    DiskScorerMetrics() = default;

    // Initialize with per-disk labels (path, device pairs).
    void Init(const std::vector<std::string>& paths,
              const std::vector<std::string>& devices);

    // Publish the scoring results for one disk after a
    // collection/scoring cycle.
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
    void PublishRaw(size_t disk_index, const RawMetrics& raw);

    // Increment the probe failure counter for one disk.
    void IncrementProbeFailed(size_t disk_index);

    // Serialize all metrics (for testing).
    std::string Serialize() const;

   private:
    struct DiskLabels {
        std::string path;
        std::string device;
    };
    std::vector<DiskLabels> labels_;

    // Helper: set a gauge value or -1 when the reading is nullopt.
    static double Or(const std::optional<double>& v) {
        return v.value_or(-1.0);
    }
};

}  // namespace mooncake
