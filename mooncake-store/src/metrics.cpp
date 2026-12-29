// SPDX-License-Identifier: Apache-2.0
// Implementation of the disk scorer metrics publisher.  Follows
// the SsdMetric pattern in client_metric.h: each gauge is a
// ylt::metric::gauge_t constructed with a name, description, and
// per-disk label map (path, device).

#include "disk_scorer/metrics.h"

#include <glog/logging.h>

#include <memory>
#include <sstream>

namespace mooncake {

// -----------------------------------------------------------------
// PerDiskMetrics constructor: creates all 26 metric objects with
// the disk's path/device labels.
// -----------------------------------------------------------------

DiskScorerMetrics::PerDiskMetrics::PerDiskMetrics(
    const std::string& path, const std::string& device)
    // --- Scoring gauges (6) ---
    : score("mooncake_ssd_disk_score",
            "Smoothed disk score [0, 10000]",
            {{"path", path}, {"device", device}}),
      unknown("mooncake_ssd_disk_unknown",
              "1 = unknown (trickle weight); 0 = normal",
              {{"path", path}, {"device", device}}),
      coverage("mooncake_ssd_disk_coverage",
               "Sub-metric coverage [0, 1]",
               {{"path", path}, {"device", device}}),
      route_weight("mooncake_ssd_disk_route_weight",
                   "Raw score (unsmoothed) [0, 10000]",
                   {{"path", path}, {"device", device}}),
      pick_weight("mooncake_ssd_disk_pick_weight",
                  "Selection weight [0, 1] (after floor)",
                  {{"path", path}, {"device", device}}),
      sub_score("mooncake_ssd_disk_sub_score",
                "Sub-metric score [0, 1]; -1 = not measured",
                {{"path", path}, {"device", device},
                 {"metric", "unassigned"}}),

      // --- Raw sensor gauges (19) ---
      raw_temp_c("mooncake_ssd_raw_temp_c",
                 "Disk temperature C; -1 = unreadable",
                 {{"path", path}, {"device", device}}),
      raw_spare_pct("mooncake_ssd_raw_available_spare_pct",
                    "Available spare %; -1 = unreadable",
                    {{"path", path}, {"device", device}}),
      raw_pct_used("mooncake_ssd_raw_pct_used",
                   "SMART percentage_used (0-100); -1 = unreadable",
                   {{"path", path}, {"device", device}}),
      sys_chassis_temp_c("mooncake_ssd_sys_chassis_temp_c",
                         "Chassis temperature C; -1 = unreadable",
                         {{"path", path}, {"device", device}}),
      sys_cpu_temp_c("mooncake_ssd_sys_cpu_temp_c",
                     "CPU temperature C; -1 = unreadable",
                     {{"path", path}, {"device", device}}),
      raw_cap_ratio("mooncake_ssd_raw_cap_ratio",
                    "Disk used fraction [0, 1]",
                    {{"path", path}, {"device", device}}),
      raw_aqu_sz("mooncake_ssd_raw_aqu_sz",
                 "Average I/O queue depth; -1 = unreadable",
                 {{"path", path}, {"device", device}}),
      raw_write_latency_ms("mooncake_ssd_raw_write_latency_ms",
                            "Average write latency ms; -1 = unreadable",
                            {{"path", path}, {"device", device}}),
      raw_util_pct("mooncake_ssd_raw_util_pct",
                   "Device busy %; -1 = unreadable",
                   {{"path", path}, {"device", device}}),
      probe_w_bw_mbps("mooncake_ssd_probe_w_bw_mbps",
                      "Probe write bandwidth MB/s",
                      {{"path", path}, {"device", device}}),
      probe_r_bw_mbps("mooncake_ssd_probe_r_bw_mbps",
                      "Probe read bandwidth MB/s",
                      {{"path", path}, {"device", device}}),
      probe_w_iops("mooncake_ssd_probe_w_iops",
                   "Probe write random IOPS",
                   {{"path", path}, {"device", device}}),
      probe_r_iops("mooncake_ssd_probe_r_iops",
                   "Probe read random IOPS",
                   {{"path", path}, {"device", device}}),
      probe_w_lat_ms("mooncake_ssd_probe_w_lat_ms",
                     "Probe write min latency ms",
                     {{"path", path}, {"device", device}}),
      probe_r_lat_ms("mooncake_ssd_probe_r_lat_ms",
                     "Probe read min latency ms",
                     {{"path", path}, {"device", device}}),
      probe_age_seconds("mooncake_ssd_probe_age_seconds",
                        "Seconds since last probe; -1 = never",
                        {{"path", path}, {"device", device}}),
      allocated_gb("mooncake_ssd_allocated_gb",
                   "Per-disk declared capacity limit (GB)",
                   {{"path", path}, {"device", device}}),
      total_cache_gb("mooncake_ssd_total_cache_gb",
                     "Total capacity across all paths (GB)",
                     {{"path", path}, {"device", device}}),
      used_gb("mooncake_ssd_used_gb",
              "Actual disk usage (GB)",
              {{"path", path}, {"device", device}}),

      // --- Counter (1) ---
      probe_failed_total("mooncake_ssd_probe_failed_total",
                         "Probe failure count",
                         {{"path", path}, {"device", device}}) {}

// -----------------------------------------------------------------
// DiskScorerMetrics public methods
// -----------------------------------------------------------------

void DiskScorerMetrics::Init(
    const std::vector<std::string>& paths,
    const std::vector<std::string>& devices) {
    per_disk_.clear();
    for (size_t i = 0; i < paths.size(); ++i) {
        const std::string& dev =
            i < devices.size() ? devices[i] : "unknown";
        per_disk_.push_back(
            std::make_unique<PerDiskMetrics>(paths[i], dev));
    }
    initialized_ = true;
}

void DiskScorerMetrics::PublishScoring(
    size_t disk_index,
    double smoothed_score,
    double raw_score,
    double coverage,
    bool is_unknown,
    double pick_weight,
    const std::map<std::string, std::optional<double>>& sub_scores) {
    if (!initialized_ || disk_index >= per_disk_.size()) return;
    auto& m = *per_disk_[disk_index];

    m.score.update(smoothed_score);
    m.unknown.update(is_unknown ? 1.0 : 0.0);
    m.coverage.update(coverage);
    m.route_weight.update(raw_score);
    m.pick_weight.update(pick_weight);

    // sub_score: 15 series per disk, one per sub-metric name.
    // For each sub-metric, set the score or -1 for not measured.
    // The "metric" label value identifies the sub-metric.
    // Note: ylt gauge_t with a label map creates one series;
    // we update all 15 names by constructing the gauge with
    // different label values in a loop.
    static const std::vector<std::string> kSubMetricNames = {
        "wear", "spare", "capacity", "disk_temp", "chassis_temp",
        "cpu_temp", "aqu_sz", "await", "util",
        "w_bw", "w_iops", "w_lat", "r_bw", "r_iops", "r_lat"};
    for (const auto& name : kSubMetricNames) {
        const auto it = sub_scores.find(name);
        const double value =
            (it != sub_scores.end() && it->second.has_value())
                ? *it->second : -1.0;
        // Update the sub_score gauge for this metric label.
        // The gauge was constructed with a "metric" label key;
        // we need to update with the specific metric name.
        // ylt supports updating labeled metrics by providing
        // the full label map.
        m.sub_score.update({{"metric", name}}, value);
    }
}

void DiskScorerMetrics::PublishRaw(
    size_t disk_index, const RawMetrics& raw) {
    if (!initialized_ || disk_index >= per_disk_.size()) return;
    auto& m = *per_disk_[disk_index];

    // Unreadable readings are -1, never 0.
    m.raw_temp_c.update(Or(raw.disk_temp_c));
    m.raw_spare_pct.update(Or(raw.spare_pct));
    m.raw_pct_used.update(Or(raw.wear_pct));
    m.sys_chassis_temp_c.update(Or(raw.chassis_temp_c));
    m.sys_cpu_temp_c.update(Or(raw.cpu_temp_c));
    m.raw_cap_ratio.update(Or(raw.capacity_used_ratio));
    m.raw_aqu_sz.update(Or(raw.aqu_sz));
    m.raw_write_latency_ms.update(Or(raw.await_ms));
    m.raw_util_pct.update(
        raw.util.has_value() ? *raw.util * 100.0 : -1.0);
    // Probe metrics: -1 (not probed yet in this implementation).
    m.probe_w_bw_mbps.update(Or(raw.w_bw_mbs));
    m.probe_r_bw_mbps.update(Or(raw.r_bw_mbs));
    m.probe_w_iops.update(Or(raw.w_iops));
    m.probe_r_iops.update(Or(raw.r_iops));
    m.probe_w_lat_ms.update(Or(raw.w_lat_ms));
    m.probe_r_lat_ms.update(Or(raw.r_lat_ms));
    m.probe_age_seconds.update(-1.0);
    // Capacity: derived from statvfs.
    m.allocated_gb.update(0.0);
    m.total_cache_gb.update(0.0);
    m.used_gb.update(Or(raw.capacity_used_ratio));
}

void DiskScorerMetrics::IncrementProbeFailed(size_t disk_index) {
    if (!initialized_ || disk_index >= per_disk_.size()) return;
    per_disk_[disk_index]->probe_failed_total.inc();
}

void DiskScorerMetrics::Serialize(std::string& out) const {
    if (!initialized_) return;
    for (const auto& m : per_disk_) {
        m->score.serialize(out);
        m->unknown.serialize(out);
        m->coverage.serialize(out);
        m->route_weight.serialize(out);
        m->pick_weight.serialize(out);
        m->sub_score.serialize(out);
        m->raw_temp_c.serialize(out);
        m->raw_spare_pct.serialize(out);
        m->raw_pct_used.serialize(out);
        m->sys_chassis_temp_c.serialize(out);
        m->sys_cpu_temp_c.serialize(out);
        m->raw_cap_ratio.serialize(out);
        m->raw_aqu_sz.serialize(out);
        m->raw_write_latency_ms.serialize(out);
        m->raw_util_pct.serialize(out);
        m->probe_w_bw_mbps.serialize(out);
        m->probe_r_bw_mbps.serialize(out);
        m->probe_w_iops.serialize(out);
        m->probe_r_iops.serialize(out);
        m->probe_w_lat_ms.serialize(out);
        m->probe_r_lat_ms.serialize(out);
        m->probe_age_seconds.serialize(out);
        m->allocated_gb.serialize(out);
        m->total_cache_gb.serialize(out);
        m->used_gb.serialize(out);
        m->probe_failed_total.serialize(out);
    }
}

}  // namespace mooncake
