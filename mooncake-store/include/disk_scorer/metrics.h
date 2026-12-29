// SPDX-License-Identifier: Apache-2.0
// Metrics for the SSD state-aware disk scorer.  26 Prometheus
// definitions (6 scoring + 19 raw gauges + 1 counter).  Uses the
// existing ylt::metric plumbing from client_metric.h.

#pragma once

#include <string>
#include <vector>

namespace mooncake {

// Per-disk scoring and raw sensor metrics, exported through the
// same ylt metric registry as SsdMetric.  Each gauge is labeled
// with the disk path and device name.
struct DiskScorerMetrics {
    DiskScorerMetrics(const std::vector<std::string>& paths,
                       const std::vector<std::string>& devices);

    // Scoring gauges (6)
    // score: smoothed [0, 10000]
    // unknown: 1 = coverage < 0.5, 0 = normal
    // coverage: [0, 1]
    // route_weight: raw (unsmoothed) score [0, 10000]
    // pick_weight: selection weight after floor [0, 1]
    // sub_score: per-sub-metric [0, 1]; -1 = not measured (15 series
    //   per disk via the metric label)

    // Raw sensor gauges (19)
    // Each reports -1 when the reading cannot be obtained.

    // Counter (1)
    // probe_failed_total: incremented on probe failure only

    void PublishDisk(int index, const std::string& path,
                     const std::string& device, double score,
                     double coverage, bool unknown, double route_weight,
                     double pick_weight,
                     const std::vector<std::optional<double>>& sub_scores);

    void PublishRaw(int index, const std::string& path,
                     const std::string& device,
                     const struct RawMetrics& raw);

    void IncrementProbeFailed(const std::string& path,
                              const std::string& device);
};

}  // namespace mooncake
