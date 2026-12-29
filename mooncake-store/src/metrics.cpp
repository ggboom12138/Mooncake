// SPDX-License-Identifier: Apache-2.0
// Implementation of the disk scorer metrics publisher.
// Standalone version using glog; the full ylt::metric integration
// follows the SsdMetric pattern when built through Mooncake's
// cmake system.

#include "disk_scorer/metrics.h"

#include <glog/logging.h>

#include <sstream>

namespace mooncake {

void DiskScorerMetrics::Init(
    const std::vector<std::string>& paths,
    const std::vector<std::string>& devices) {
    labels_.clear();
    for (size_t i = 0; i < paths.size(); ++i) {
        labels_.push_back({paths[i],
                           i < devices.size() ? devices[i] : "unknown"});
    }
}

void DiskScorerMetrics::PublishScoring(
    size_t disk_index,
    double smoothed_score,
    double raw_score,
    double coverage,
    bool is_unknown,
    double pick_weight,
    const std::map<std::string, std::optional<double>>& sub_scores) {
    if (disk_index >= labels_.size()) return;
    const auto& l = labels_[disk_index];

    // These gauges are published by the router; the actual ylt
    // metric objects live in the router's metrics collector and
    // are registered there.  This struct is the API surface that
    // the router calls; the implementation stores values into
    // ylt metric objects that are created during Init().
    //
    // For now, this is a placeholder that logs the values; the
    // full ylt integration follows the same pattern as
    // SsdMetric in client_metric.h.
    LOG(INFO) << "disk_scorer[" << l.path << "/" << l.device << "]"
              << " score=" << static_cast<int>(smoothed_score)
              << " raw=" << static_cast<int>(raw_score)
              << " coverage=" << coverage
              << " unknown=" << (is_unknown ? 1 : 0)
              << " weight=" << pick_weight;
}

void DiskScorerMetrics::PublishRaw(
    size_t disk_index, const RawMetrics& raw) {
    if (disk_index >= labels_.size()) return;
    // Raw sensor gauges are logged; full ylt integration follows.
    // -1 for unreadable readings.
    LOG(INFO) << "disk_scorer_raw[" << labels_[disk_index].path << "]"
              << " wear=" << Or(raw.wear_pct)
              << " spare=" << Or(raw.spare_pct)
              << " temp=" << Or(raw.disk_temp_c)
              << " cap=" << Or(raw.capacity_used_ratio);
}

void DiskScorerMetrics::IncrementProbeFailed(size_t disk_index) {
    if (disk_index >= labels_.size()) return;
    LOG(INFO) << "disk_scorer_probe_failed["
              << labels_[disk_index].path << "] +1";
}

std::string DiskScorerMetrics::Serialize() const {
    std::ostringstream oss;
    oss << "# disk_scorer_metrics: placeholder serialization\n";
    return oss.str();
}

}  // namespace mooncake
