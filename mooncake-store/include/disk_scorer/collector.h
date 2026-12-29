// SPDX-License-Identifier: Apache-2.0
// Raw metric collector for SSD state-aware disk placement.  Reads
// SMART data via smartctl, I/O rates from sysfs (two-sample
// deltas), capacity from statvfs, and temperatures from hwmon.
// A metric that cannot be read is reported as nullopt — the
// aggregation drops it from both the numerator and the denominator.

#pragma once

#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace mooncake {

// Raw metric values for one disk, as read from the system.
// Each field maps to exactly one scoring sub-metric input.
struct RawMetrics {
    // lifespan
    std::optional<double> wear_pct;    // SMART percentage_used (0-100)
    std::optional<double> spare_pct;   // SMART available_spare (0-100)

    // health
    std::optional<double> capacity_used_ratio;  // statvfs [0, 1]
    std::optional<double> disk_temp_c;           // smartctl or hwmon
    std::optional<double> chassis_temp_c;        // hwmon "ambient"
    std::optional<double> cpu_temp_c;             // hwmon "package id 0"

    // load (from sysfs /sys/block/<dev>/stat deltas)
    std::optional<double> aqu_sz;    // avg in-flight I/Os
    std::optional<double> await_ms;  // avg I/O latency ms
    std::optional<double> util;      // busy fraction [0, 1]

    // perf (from sysfs deltas)
    std::optional<double> w_bw_mbs;   // write MB/s
    std::optional<double> w_iops;     // write IOPS
    std::optional<double> w_lat_ms;  // avg write latency ms
    std::optional<double> r_bw_mbs;   // read MB/s
    std::optional<double> r_iops;     // read IOPS
    std::optional<double> r_lat_ms;  // avg read latency ms
};

// Device discovery: mount point -> block device short name (e.g.
// "sda"), or nullopt.  Uses /sys/dev/block/<major>:<minor> which
// handles LVM and device-mapper by following symlinks.
std::optional<std::string> FindBlockDevice(
    const std::string& mount_path);

class MetricCollector {
   public:
    explicit MetricCollector(const std::string& mount_path);

    // Gather one round of raw metrics for this disk.
    // enable_temp=false: temperature metrics return nullopt.
    RawMetrics Collect(bool enable_temp = true);

    // Read the sysfs block stats for a device (exposed for the
    // router's I/O rate computation).
    static std::optional<std::map<std::string, int64_t>>
    ReadBlockStat(const std::string& device);

   private:
    // SMART via smartctl subprocess (JSON output).
    // Returns wear, spare, and NVMe temperature.
    // Lesson from LMCache: parse the JSON regardless of the
    // smartctl bitmask exit code (bit 2 is a benign warning); only
    // a JSON parse failure means no data.
    struct SmartData {
        std::optional<double> wear_pct;
        std::optional<double> spare_pct;
        std::optional<double> nvme_temp_c;
    };
    SmartData ReadSmart();

    // I/O rates from two consecutive /sys/block/<dev>/stat reads.
    // First call returns nullopt for all rate metrics.
    RawMetrics ReadIoRates();

    // statvfs: f_bavail (not f_bfree — matching df).
    std::optional<double> ReadCapacity();

    // hwmon sensor scan.
    static std::optional<double> ReadHwmonTemp(const std::string& label);

    std::string mount_path_;
    std::string device_;

    // Previous sysfs snapshot for delta computation.
    std::optional<std::map<std::string, int64_t>> prev_stats_;
    std::optional<std::chrono::steady_clock::time_point> prev_time_;
};

}  // namespace mooncake
