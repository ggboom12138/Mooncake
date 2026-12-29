// SPDX-License-Identifier: Apache-2.0
// Disk selection router for SSD state-aware placement.  Owns one
// collector and one smoothing chain per disk, runs the
// collection/scoring cycle in a background thread, and selects a
// disk for each write with a beta-weighted random sample.

#pragma once

#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "disk_scorer/collector.h"
#include "disk_scorer/metrics.h"
#include "disk_scorer/scorer.h"

namespace mooncake {

// -----------------------------------------------------------------
// Constants
// -----------------------------------------------------------------

// Default power applied to the normalized score.
constexpr double kBetaDefault = 2.0;

// All non-zero weights are lifted to at least this fraction of the
// maximum weight, so a weak disk is never fully starved.
constexpr double kWeightFloorRatio = 0.03;

// Unknown disks (coverage < kMinCoverage) get this trickle weight:
// unknown means we cannot see the disk, not that it is broken.
constexpr double kStateMinWeight = 0.05;

// A disk at or above this temperature is gated (never selected).
constexpr double kTempRejectC = 75.0;

// -----------------------------------------------------------------
// Configuration
// -----------------------------------------------------------------

struct DiskRouterConfig {
    // Seconds between collection/scoring cycles.
    double score_interval_seconds = 300.0;

    // When false, temperature metrics are not collected and the
    // temperature gate is disabled.
    bool enable_temp = true;

    // The power applied to the normalized score when computing
    // selection weights.
    double beta = kBetaDefault;
};

// -----------------------------------------------------------------
// Router
// -----------------------------------------------------------------

class DiskRouter {
   public:
    // Test seam: directly set per-disk state bypassing curves.
    struct InjectionEntry {
        int disk_index;
        double score;       // [0, 10000]
        double coverage;    // [0, 1]
        std::optional<double> disk_temp_c;
    };

    // Build the router.  Throws std::invalid_argument when fewer
    // than 2 paths are given (nothing to choose between).
    explicit DiskRouter(const std::vector<std::string>& paths,
                        const DiskRouterConfig& config = {});

    ~DiskRouter();

    // Non-copyable, non-movable (owns a thread and collectors).
    DiskRouter(const DiskRouter&) = delete;
    DiskRouter& operator=(const DiskRouter&) = delete;

    // Select a disk index via beta-weighted random sampling.
    // Falls back to uniform random when all disks are gated.
    // Throws std::runtime_error when no disk is eligible and
    // uniform fallback also fails (empty path list).
    int SelectDisk(std::mt19937_64& rng) const;

    // Current selection weight for each disk (after floor).
    std::vector<double> Weights() const;

    // Current smoothed score for each disk.
    std::vector<int> Scores() const;

    // Current coverage for each disk.
    std::vector<double> Coverages() const;

    // Test seams (bypass the collector and curves).
    void InjectScores(const std::vector<InjectionEntry>& entries);

    // Start the background collection thread (idempotent).
    void Start();

    // Stop the background thread.
    void Close();

   private:
    std::vector<double> WeightsLocked() const;
    void RunCollectionLoop();
    void CollectAndScore();

    std::vector<std::string> paths_;
    std::vector<std::string> devices_;
    DiskRouterConfig config_;

    // One collector per disk.
    std::vector<std::unique_ptr<MetricCollector>> collectors_;

    // One smoothing chain per disk.
    std::vector<Smoother> smoothers_;

    // Metrics publisher (26 Prometheus definitions).
    std::unique_ptr<DiskScorerMetrics> metrics_;

    // Per-disk state, guarded by the mutex.
    mutable std::mutex mutex_;
    std::vector<double> scores_;
    std::vector<double> coverages_;
    std::vector<std::optional<double>> disk_temps_;

    std::optional<std::thread> thread_;
    std::atomic<bool> stop_flag_{false};
};

}  // namespace mooncake
