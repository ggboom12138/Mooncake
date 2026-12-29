// SPDX-License-Identifier: Apache-2.0
// Implementation of the disk selection router.  See router.h for
// the contract.

#include "disk_scorer/router.h"

#include <glog/logging.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <mutex>
#include <numeric>

#include "disk_scorer/scorer.h"

namespace mooncake {

DiskRouter::DiskRouter(const std::vector<std::string>& paths,
                       const DiskRouterConfig& config)
    : paths_(paths), config_(config) {
    if (paths_.size() < 2) {
        throw std::invalid_argument(
            "state-aware selection requires at least 2 paths, got " +
            std::to_string(paths_.size()));
    }

    // Device discovery per path (lesson from LMCache bugs 20-22:
    // /sys/dev/block handles LVM and device-mapper).
    for (const auto& path : paths_) {
        const auto dev = FindBlockDevice(path);
        devices_.push_back(dev.value_or("unknown"));
    }

    // Create the metrics publisher.
    metrics_ = std::make_unique<DiskScorerMetrics>();
    metrics_->Init(paths_, devices_);

    // One collector and one smoothing chain per disk.
    for (const auto& path : paths_) {
        collectors_.push_back(
            std::make_unique<MetricCollector>(path));
    }
    smoothers_.resize(paths_.size());

    scores_.resize(paths_.size(), 0.0);
    coverages_.resize(paths_.size(), 0.0);
    disk_temps_.resize(paths_.size(), std::nullopt);
}

DiskRouter::~DiskRouter() { Close(); }

int DiskRouter::SelectDisk(std::mt19937_64& rng) const {
    const auto weights = Weights();
    const double total = std::accumulate(weights.begin(), weights.end(), 0.0);

    if (total <= 0.0) {
        // All disks gated: fall back to uniform random.  Writing to
        // a hot disk is better than crashing the backend.
        return static_cast<int>(rng() % paths_.size());
    }

    // Beta-weighted random sampling: draw a point in [0, total)
    // and walk the cumulative weights.
    std::uniform_real_distribution<double> uniform(0.0, total);
    const double point = uniform(rng);
    double cumulative = 0.0;
    for (size_t i = 0; i < weights.size(); ++i) {
        cumulative += weights[i];
        if (point < cumulative) {
            return static_cast<int>(i);
        }
    }
    return static_cast<int>(weights.size() - 1);
}

std::vector<double> DiskRouter::Weights() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return WeightsLocked();
}

std::vector<int> DiskRouter::Scores() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<int> result(scores_.size());
    for (size_t i = 0; i < scores_.size(); ++i) {
        result[i] = static_cast<int>(scores_[i]);
    }
    return result;
}

std::vector<double> DiskRouter::Coverages() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return coverages_;
}

void DiskRouter::InjectScores(const std::vector<InjectionEntry>& entries) {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& entry : entries) {
        const size_t idx = static_cast<size_t>(entry.disk_index);
        if (idx >= scores_.size()) continue;
        scores_[idx] = entry.score;
        coverages_[idx] = entry.coverage;
        disk_temps_[idx] = entry.disk_temp_c;
    }
}

void DiskRouter::Start() {
    if (thread_.has_value()) return;
    stop_flag_.store(false);
    thread_.emplace([this]() { RunCollectionLoop(); });
}

void DiskRouter::Close() {
    stop_flag_.store(true);
    if (thread_.has_value()) {
        if (thread_->joinable()) {
            thread_->join();
        }
        thread_.reset();
    }
}

// -----------------------------------------------------------------
// Collection loop
// -----------------------------------------------------------------

void DiskRouter::RunCollectionLoop() {
    // Lesson from LMCache bug 18: this thread must be started from
    // the backend's Init(); the router does not start itself.
    while (!stop_flag_.load()) {
        CollectAndScore();
        // Wait for the score interval or stop, whichever comes
        // first.
        const auto deadline =
            std::chrono::steady_clock::now() +
            std::chrono::duration<double>(config_.score_interval_seconds);
        while (!stop_flag_.load() &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
}

void DiskRouter::CollectAndScore() {
    // Collect raw metrics from every disk.
    std::vector<std::map<std::string, std::optional<double>>>
        all_subscores;
    std::vector<RawMetrics> all_raw(paths_.size());

    for (size_t i = 0; i < paths_.size(); ++i) {
        all_raw[i] = collectors_[i]->Collect(config_.enable_temp);

        // Apply curves to raw metrics.
        std::map<std::string, std::optional<double>> subscores;

        subscores["wear"] = WearCurve(all_raw[i].wear_pct);
        subscores["spare"] = SpareCurve(all_raw[i].spare_pct);
        subscores["capacity"] = CapacityCurve(
            all_raw[i].capacity_used_ratio);

        subscores["disk_temp"] = TempCurve(
            all_raw[i].disk_temp_c, kDiskTempLowC, kDiskTempHighC);
        subscores["chassis_temp"] = TempCurve(
            all_raw[i].chassis_temp_c,
            kChassisTempLowC, kChassisTempHighC);
        subscores["cpu_temp"] = TempCurve(
            all_raw[i].cpu_temp_c, kCpuTempLowC, kCpuTempHighC);

        subscores["aqu_sz"] = QueueCurve(all_raw[i].aqu_sz);
        subscores["await"] = AwaitCurve(all_raw[i].await_ms);
        subscores["util"] = UtilCurve(all_raw[i].util);

        subscores["w_bw"] = BlendPerf(
            TierScore(all_raw[i].w_bw_mbs, kWriteBwTiers), std::nullopt);
        subscores["w_iops"] = BlendPerf(
            TierScore(all_raw[i].w_iops, kWriteIopsTiers), std::nullopt);
        subscores["w_lat"] = BlendPerf(
            TierScore(all_raw[i].w_lat_ms, kWriteLatTiers), std::nullopt);
        subscores["r_bw"] = BlendPerf(
            TierScore(all_raw[i].r_bw_mbs, kReadBwTiers), std::nullopt);
        subscores["r_iops"] = BlendPerf(
            TierScore(all_raw[i].r_iops, kReadIopsTiers), std::nullopt);
        subscores["r_lat"] = BlendPerf(
            TierScore(all_raw[i].r_lat_ms, kReadLatTiers), std::nullopt);

        all_subscores.push_back(subscores);
    }

    // Aggregate, smooth, and update state.
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t i = 0; i < paths_.size(); ++i) {
        const auto result = Aggregate(all_subscores[i]);
        const double smoothed = smoothers_[i].Push(result.score);
        scores_[i] = smoothed;
        coverages_[i] = result.coverage;
        disk_temps_[i] = all_raw[i].disk_temp_c;
    }

    // Compute weights for the pick_weight metric.
    const auto weights = WeightsLocked();

    // Publish metrics for each disk (outside the lock scope would
    // be ideal, but the metrics publisher is single-threaded from
    // this collection thread only).
    if (metrics_) {
        for (size_t i = 0; i < paths_.size(); ++i) {
            metrics_->PublishScoring(
                i, scores_[i],
                static_cast<double>(Aggregate(all_subscores[i]).score),
                coverages_[i],
                coverages_[i] < kMinCoverage,
                weights[i],
                all_subscores[i]);
            metrics_->PublishRaw(i, all_raw[i]);
        }
    }
}

// -----------------------------------------------------------------
// Weight computation
// -----------------------------------------------------------------

std::vector<double> DiskRouter::WeightsLocked() const {
    std::vector<double> raw_weights(paths_.size(), 0.0);
    for (size_t i = 0; i < paths_.size(); ++i) {
        // Temperature gate takes priority: a known-hot disk gets 0.
        if (config_.enable_temp && disk_temps_[i].has_value() &&
            *disk_temps_[i] >= kTempRejectC) {
            raw_weights[i] = 0.0;
            continue;
        }
        // Unknown disk: cannot see it, not broken — trickle
        // weight so it keeps receiving enough writes to become
        // known.
        if (coverages_[i] < kMinCoverage) {
            raw_weights[i] = kStateMinWeight;
            continue;
        }
        // Known disk: score-based weight.
        if (scores_[i] <= 0.0) {
            raw_weights[i] = 0.0;
            continue;
        }
        raw_weights[i] =
            std::pow(scores_[i] / static_cast<double>(kScoreScale),
                    config_.beta);
    }

    const double max_weight =
        *std::max_element(raw_weights.begin(), raw_weights.end());
    if (max_weight <= 0.0) {
        return raw_weights;  // all zero
    }

    const double floor = max_weight * kWeightFloorRatio;
    for (auto& w : raw_weights) {
        if (w > 0.0) {
            w = std::max(w, floor);
        }
    }
    return raw_weights;
}

}  // namespace mooncake
