// SPDX-License-Identifier: Apache-2.0
// Implementation of the raw metric collector.  See collector.h.

#include "disk_scorer/collector.h"

#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <glog/logging.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>

namespace mooncake {

// -----------------------------------------------------------------
// Device discovery
// -----------------------------------------------------------------

// Lesson from LMCache bug 20/21/22: use /sys/dev/block (handles
// LVM and device-mapper), and pass /dev/<name> to smartctl.
// LVM volumes resolve through /sys/block/dm-N/slaves/ to the
// underlying physical device (e.g. dm-0 -> sda3 -> sda).
std::optional<std::string> FindBlockDevice(
    const std::string& mount_path) {
    struct stat st;
    if (stat(mount_path.c_str(), &st) != 0) return std::nullopt;

    const std::string sysfs_path =
        "/sys/dev/block/" +
        std::to_string(major(st.st_dev)) + ":" +
        std::to_string(minor(st.st_dev));

    // Follow the symlink chain.
    char resolved[PATH_MAX];
    if (realpath(sysfs_path.c_str(), resolved) == nullptr) {
        return std::nullopt;
    }

    // Extract the short device name from the resolved path.
    std::string path(resolved);
    const size_t pos = path.rfind('/');
    if (pos == std::string::npos) return std::nullopt;
    std::string name = path.substr(pos + 1);

    // Follow device-mapper slaves to the physical device.
    // Example: mount on dm-0, slaves contains "sda3" -> sda.
    // Nested LVM (dm on dm) follows the chain until a non-dm
    // device is found.
    int dm_depth = 0;
    while (name.find("dm-") == 0 && dm_depth < 8) {
        const std::string slaves_dir =
            "/sys/block/" + name + "/slaves";
        DIR* dir = opendir(slaves_dir.c_str());
        if (!dir) break;  // no slaves — use the dm name as-is
        struct dirent* entry;
        std::string first_slave;
        while ((entry = readdir(dir)) != nullptr) {
            if (entry->d_name[0] == '.') continue;
            first_slave = entry->d_name;
            break;
        }
        closedir(dir);
        if (first_slave.empty()) break;
        name = first_slave;
        ++dm_depth;
    }

    // Strip partition suffix to get the parent disk.
    // dm-N names are kept whole (the "N" is part of the device
    // name, not a partition number).
    if (name.find("dm-") != 0) {
        if (name.find("nvme") == 0) {
            // nvme0n1p3 -> nvme0n1 (strip at the last 'p' that is
            // followed by only digits).
            const size_t p = name.rfind('p');
            if (p != std::string::npos && p > 4) {
                bool all_digits = true;
                for (size_t i = p + 1; i < name.size(); ++i) {
                    if (!isdigit(name[i])) { all_digits = false; break; }
                }
                if (all_digits) name = name.substr(0, p);
            }
        } else if (isalpha(name[0]) && name.size() > 1) {
            // sda3 -> sda, sdb1 -> sdb (strip trailing digits, but
            // only if the remaining part ends in a letter — "sd"
            // followed by "a" then "3" gives "sda", not "sd").
            const size_t last_alpha =
                name.find_last_not_of("0123456789");
            if (last_alpha != std::string::npos &&
                last_alpha + 1 < name.size() &&
                isalpha(name[last_alpha])) {
                name = name.substr(0, last_alpha + 1);
            }
        }
    }

    return name;
}

// -----------------------------------------------------------------
// Collector
// -----------------------------------------------------------------

MetricCollector::MetricCollector(const std::string& mount_path)
    : mount_path_(mount_path) {
    const auto dev = FindBlockDevice(mount_path);
    if (dev.has_value()) {
        device_ = *dev;
    }
}

RawMetrics MetricCollector::Collect(bool enable_temp) {
    RawMetrics raw;
    if (device_.empty()) return raw;  // all nullopt

    // SMART: wear, spare, NVMe temperature.
    const SmartData smart = ReadSmart();
    raw.wear_pct = smart.wear_pct;
    raw.spare_pct = smart.spare_pct;

    // I/O rates from sysfs deltas.
    const RawMetrics io = ReadIoRates();
    raw.aqu_sz = io.aqu_sz;
    raw.await_ms = io.await_ms;
    raw.util = io.util;
    raw.w_bw_mbs = io.w_bw_mbs;
    raw.w_iops = io.w_iops;
    raw.w_lat_ms = io.w_lat_ms;
    raw.r_bw_mbs = io.r_bw_mbs;
    raw.r_iops = io.r_iops;
    raw.r_lat_ms = io.r_lat_ms;

    // Capacity from statvfs.
    raw.capacity_used_ratio = ReadCapacity();

    // Temperatures.
    if (enable_temp) {
        raw.disk_temp_c = smart.nvme_temp_c;
        if (!raw.disk_temp_c.has_value()) {
            // Fallback: hwmon for SATA drives.
            raw.disk_temp_c = ReadHwmonTemp("nvme");
        }
        raw.chassis_temp_c = ReadHwmonTemp("ambient");
        raw.cpu_temp_c = ReadHwmonTemp("package id 0");
    }

    return raw;
}

// -----------------------------------------------------------------
// SMART via smartctl
// -----------------------------------------------------------------

MetricCollector::SmartData MetricCollector::ReadSmart() {
    SmartData result;
    if (device_.empty()) return result;

    // Lesson from LMCache bug 21: pass /dev/<name>, not the
    // sysfs short name.
    const std::string device_path = "/dev/" + device_;

    // Run smartctl with JSON output.
    // Lesson from LMCache bug 5: parse the JSON regardless of the
    // exit code; smartctl's bitmask includes benign warnings.
    std::string json_output;
    {
        const std::string cmd =
            "smartctl -A --json " + device_path + " 2>/dev/null";
        FILE* pipe = popen(cmd.c_str(), "r");
        if (!pipe) return result;
        char buffer[4096];
        while (fgets(buffer, sizeof(buffer), pipe) != nullptr) {
            json_output += buffer;
        }
        pclose(pipe);
    }

    if (json_output.empty()) return result;

    // Parse the JSON manually (key-value extraction).
    // We only need a few specific keys from the NVMe health log.
    // Lesson from LMCache bug 1: the key is "percentage_used"
    // (not "percent_used").
    // Lesson from LMCache bug 2: the temperature key is
    // "temperature" in the NVMe health log.

    // Extract "percentage_used": <number>
    {
        const size_t pos = json_output.find("\"percentage_used\"");
        if (pos != std::string::npos) {
            const size_t colon = json_output.find(':', pos);
            if (colon != std::string::npos) {
                const size_t start = json_output.find_first_not_of(
                    " \t\n\r", colon + 1);
                if (start != std::string::npos) {
                    result.wear_pct = std::atof(
                        json_output.substr(start, 32).c_str());
                }
            }
        }
    }

    // Extract "available_spare": <number>
    {
        const size_t pos = json_output.find("\"available_spare\"");
        if (pos != std::string::npos) {
            const size_t colon = json_output.find(':', pos);
            if (colon != std::string::npos) {
                const size_t start = json_output.find_first_not_of(
                    " \t\n\r", colon + 1);
                if (start != std::string::npos) {
                    result.spare_pct = std::atof(
                        json_output.substr(start, 32).c_str());
                }
            }
        }
    }

    // Extract "temperature": <number> (NVMe health log)
    {
        const size_t pos = json_output.find("\"temperature\"");
        if (pos != std::string::npos) {
            const size_t colon = json_output.find(':', pos);
            if (colon != std::string::npos) {
                const size_t start = json_output.find_first_not_of(
                    " \t\n\r", colon + 1);
                if (start != std::string::npos) {
                    result.nvme_temp_c = std::atof(
                        json_output.substr(start, 32).c_str());
                }
            }
        }
    }

    return result;
}

// -----------------------------------------------------------------
// I/O rates from sysfs
// -----------------------------------------------------------------

std::optional<std::map<std::string, int64_t>>
MetricCollector::ReadBlockStat(const std::string& device) {
    const std::string path = "/sys/block/" + device + "/stat";
    std::ifstream file(path);
    if (!file.is_open()) return std::nullopt;

    // /sys/block/<dev>/stat fields:
    // 0: read_ios, 1: read_merged, 2: read_sectors, 3: read_ms,
    // 4: write_ios, 5: write_merged, 6: write_sectors, 7: write_ms,
    // 8: in_flight, 9: io_ms, 10: weighted_ms
    std::map<std::string, int64_t> stats;
    std::string keys[] = {"read_ios",   "read_merged",  "read_sectors",
                          "read_ms",    "write_ios",    "write_merged",
                          "write_sectors", "write_ms",  "in_flight",
                          "io_ms",      "weighted_ms"};
    int64_t values[11];
    for (int i = 0; i < 11; ++i) {
        if (!(file >> values[i])) return std::nullopt;
    }
    for (int i = 0; i < 11; ++i) {
        stats[keys[i]] = values[i];
    }
    return stats;
}

RawMetrics MetricCollector::ReadIoRates() {
    RawMetrics raw;
    if (device_.empty()) return raw;

    const auto stats = ReadBlockStat(device_);
    if (!stats.has_value()) return raw;

    const auto now = std::chrono::steady_clock::now();

    if (!prev_stats_.has_value() || !prev_time_.has_value()) {
        // First call: no deltas yet, all rate metrics nullopt.
        prev_stats_ = stats;
        prev_time_ = now;
        return raw;
    }

    const double elapsed =
        std::chrono::duration<double>(now - *prev_time_).count();
    prev_stats_ = stats;
    prev_time_ = now;
    if (elapsed <= 0.0) return raw;

    // Compute deltas.
    const int64_t d_read_ios =
        stats->at("read_ios") - prev_stats_->at("read_ios");
    const int64_t d_read_sectors =
        stats->at("read_sectors") - prev_stats_->at("read_sectors");
    const int64_t d_read_ms =
        stats->at("read_ms") - prev_stats_->at("read_ms");
    const int64_t d_write_ios =
        stats->at("write_ios") - prev_stats_->at("write_ios");
    const int64_t d_write_sectors =
        stats->at("write_sectors") - prev_stats_->at("write_sectors");
    const int64_t d_write_ms =
        stats->at("write_ms") - prev_stats_->at("write_ms");
    const int64_t d_io_ms =
        stats->at("io_ms") - prev_stats_->at("io_ms");
    const int64_t d_weighted_ms =
        stats->at("weighted_ms") - prev_stats_->at("weighted_ms");

    // Bandwidth (MB/s).  512 bytes per sector.
    raw.r_bw_mbs = static_cast<double>(d_read_sectors) * 512.0 /
        elapsed / (1024.0 * 1024.0);
    raw.w_bw_mbs = static_cast<double>(d_write_sectors) * 512.0 /
        elapsed / (1024.0 * 1024.0);

    // IOPS.
    raw.r_iops = static_cast<double>(d_read_ios) / elapsed;
    raw.w_iops = static_cast<double>(d_write_ios) / elapsed;

    // Per-I/O latency (ms).
    if (d_read_ios > 0) {
        raw.r_lat_ms = static_cast<double>(d_read_ms) /
            static_cast<double>(d_read_ios);
    }
    if (d_write_ios > 0) {
        raw.w_lat_ms = static_cast<double>(d_write_ms) /
            static_cast<double>(d_write_ios);
    }

    // Average I/O latency (await).
    const int64_t total_ios = d_read_ios + d_write_ios;
    if (total_ios > 0) {
        raw.await_ms = static_cast<double>(d_io_ms) /
            static_cast<double>(total_ios);
    }

    // Utilization: fraction of wall time the device was busy.
    raw.util = std::min(
        static_cast<double>(d_io_ms) / (elapsed * 1000.0), 1.0);

    // Average queue depth: weighted_ms / elapsed_ms.
    raw.aqu_sz = static_cast<double>(d_weighted_ms) / 1000.0 / elapsed;

    return raw;
}

// -----------------------------------------------------------------
// Capacity from statvfs
// -----------------------------------------------------------------

std::optional<double> MetricCollector::ReadCapacity() {
    struct statvfs vfs;
    if (statvfs(mount_path_.c_str(), &vfs) != 0) return std::nullopt;

    const double total =
        static_cast<double>(vfs.f_blocks) * vfs.f_frsize;
    if (total <= 0.0) return std::nullopt;

    // Lesson from LMCache bug 3: use f_bavail (available to
    // unprivileged users), not f_bfree (includes reserved blocks).
    const double available =
        static_cast<double>(vfs.f_bavail) * vfs.f_frsize;
    return 1.0 - available / total;
}

// -----------------------------------------------------------------
// hwmon temperatures
// -----------------------------------------------------------------

std::optional<double> MetricCollector::ReadHwmonTemp(
    const std::string& label_hint) {
    const std::string hwmon_dir = "/sys/class/hwmon";
    DIR* dir = opendir(hwmon_dir.c_str());
    if (!dir) return std::nullopt;

    std::optional<double> result;
    struct dirent* entry;
    while ((entry = readdir(dir)) != nullptr) {
        if (entry->d_name[0] == '.') continue;
        const std::string this_dir =
            hwmon_dir + "/" + entry->d_name;

        // Look for tempN_input and tempN_label pairs.
        for (int i = 1; i <= 10; ++i) {
            const std::string label_path =
                this_dir + "/temp" + std::to_string(i) + "_label";
            const std::string input_path =
                this_dir + "/temp" + std::to_string(i) + "_input";

            std::ifstream label_file(label_path);
            if (!label_file.is_open()) continue;
            std::string label;
            std::getline(label_file, label);

            // Case-insensitive substring match.
            std::transform(label.begin(), label.end(), label.begin(),
                           ::tolower);
            if (label.find(label_hint) == std::string::npos) continue;

            std::ifstream input_file(input_path);
            if (!input_file.is_open()) continue;
            int64_t raw;
            if (input_file >> raw) {
                result = static_cast<double>(raw) / 1000.0;
                break;
            }
        }
        if (result.has_value()) break;
    }
    closedir(dir);
    return result;
}

}  // namespace mooncake
