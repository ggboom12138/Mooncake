// SPDX-License-Identifier: Apache-2.0
// Implementation of the disk selection router.  See router.h for
// the contract.

#include "disk_scorer/router.h"

#include <glog/logging.h>

#include <algorithm>
#include <chrono>
#include <cmath>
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

void DiskRouter::RunCollectionLoop() {
    // Placeholder: the real collection loop will call the
    // collector, apply curves, aggregate, smooth, and update
    // state.  For now this just waits so tests can inject scores.
    while (!stop_flag_.load()) {
        std::this_thread::sleep_for(
            std::chrono::duration<double>(config_.score_interval_seconds));
    }
}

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
