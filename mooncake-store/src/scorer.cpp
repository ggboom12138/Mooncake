// SPDX-License-Identifier: Apache-2.0
// Implementation of the scoring utilities.  See scorer.h for the
// contract of each function.

#include "disk_scorer/scorer.h"

#include <algorithm>
#include <cmath>
#include <deque>

namespace mooncake {

// -----------------------------------------------------------------
// Curve functions
// -----------------------------------------------------------------

std::optional<double> WearCurve(std::optional<double> used_pct) {
    if (!used_pct.has_value()) return std::nullopt;
    if (*used_pct >= kWearCliffPct) return 0.0;
    return 1.0 - std::pow(*used_pct / kWearCliffPct, kWearPower);
}

std::optional<double> SpareCurve(std::optional<double> spare_pct) {
    if (!spare_pct.has_value()) return std::nullopt;
    if (*spare_pct >= kSpareFullPct) return 1.0;
    if (*spare_pct <= kSpareFloorPct) return 0.0;
    return (*spare_pct - kSpareFloorPct) /
           (kSpareFullPct - kSpareFloorPct);
}

std::optional<double> TempCurve(std::optional<double> temp_c, double low,
                                double high) {
    if (!temp_c.has_value()) return std::nullopt;
    if (*temp_c <= low) return 1.0;
    if (*temp_c >= high) return 0.0;
    return 1.0 - std::pow((*temp_c - low) / (high - low), 1.5);
}

std::optional<double> CapacityCurve(std::optional<double> used_ratio) {
    if (!used_ratio.has_value()) return std::nullopt;
    if (*used_ratio <= kCapacityFreeUntil) return 1.0;
    if (*used_ratio >= kCapacityDeadAt) return 0.0;
    return std::pow((1.0 - *used_ratio) / (1.0 - kCapacityFreeUntil),
                    kCapacityPower);
}

std::optional<double> QueueCurve(std::optional<double> avg_queue_depth) {
    if (!avg_queue_depth.has_value()) return std::nullopt;
    if (*avg_queue_depth <= kQueueFreeUntil) return 1.0;
    if (*avg_queue_depth >= kQueueDeadAt) return 0.0;
    return std::pow(
        (kQueueDeadAt - *avg_queue_depth) /
            (kQueueDeadAt - kQueueFreeUntil),
        kQueuePower);
}

std::optional<double> UtilCurve(std::optional<double> util) {
    if (!util.has_value()) return std::nullopt;
    if (*util <= kUtilFreeUntil) return 1.0;
    if (*util >= kUtilDeadAt) return 0.0;
    return 1.0 -
           std::pow((*util - kUtilFreeUntil) /
                       (kUtilDeadAt - kUtilFreeUntil),
                   kUtilPower);
}

std::optional<double> AwaitCurve(std::optional<double> await_ms) {
    if (!await_ms.has_value()) return std::nullopt;
    if (*await_ms <= 0.0) return 1.0;
    return std::min(kAwaitReferenceMs / *await_ms, 1.0);
}

// -----------------------------------------------------------------
// Tier tables
// -----------------------------------------------------------------

const TierTable kWriteBwTiers = {
    {5000.0, 1.00}, {3000.0, 0.85}, {1500.0, 0.60},
    {800.0, 0.35},  {300.0, 0.15},  {50.0, 0.00}};

const TierTable kWriteIopsTiers = {
    {200000.0, 1.00}, {100000.0, 0.85}, {50000.0, 0.60},
    {20000.0, 0.35},  {5000.0, 0.15},  {500.0, 0.00}};

// Latency tables are sorted by descending VALUE (higher ms = worse
// = lower score) so that TierScore's interpolation works uniformly.
const TierTable kWriteLatTiers = {
    {10.0, 0.00},  {1.0, 0.15},   {0.30, 0.35},
    {0.10, 0.60},  {0.05, 0.85},  {0.02, 1.00}};

const TierTable kReadBwTiers = kWriteBwTiers;

const TierTable kReadIopsTiers = {
    {200000.0, 1.00}, {50000.0, 0.85}, {20000.0, 0.60},
    {10000.0, 0.35},  {2000.0, 0.15},  {200.0, 0.00}};

const TierTable kReadLatTiers = {
    {10.0, 0.00}, {2.0, 0.15},  {0.50, 0.35},
    {0.15, 0.60}, {0.05, 0.85}, {0.02, 1.00}};

std::optional<double> TierScore(std::optional<double> value,
                                const TierTable& tiers) {
    if (!value.has_value()) return std::nullopt;
    if (tiers.empty()) return std::nullopt;
    if (*value >= tiers.front().first) return tiers.front().second;
    if (*value <= tiers.back().first) return tiers.back().second;
    for (size_t i = 0; i + 1 < tiers.size(); ++i) {
        const auto& [hi_val, hi_score] = tiers[i];
        const auto& [lo_val, lo_score] = tiers[i + 1];
        if (lo_val <= *value && *value <= hi_val) {
            if (hi_val == lo_val) return hi_score;
            const double fraction = (*value - lo_val) / (hi_val - lo_val);
            return lo_score + fraction * (hi_score - lo_score);
        }
    }
    return tiers.back().second;
}

std::optional<double> BlendPerf(std::optional<double> abs_score,
                                std::optional<double> rel_score) {
    if (!abs_score.has_value() && !rel_score.has_value())
        return std::nullopt;
    if (!abs_score.has_value()) return rel_score;
    if (!rel_score.has_value()) return abs_score;
    return kPerfAbsShare * *abs_score + kPerfRelShare * *rel_score;
}

// -----------------------------------------------------------------
// Global weights
// -----------------------------------------------------------------

const std::map<std::string, double> kGlobalWeights = {
    // lifespan (0.30)
    {"wear", 0.21},          // 0.30 * 0.70
    {"spare", 0.09},         // 0.30 * 0.30
    // health (0.30)
    {"capacity", 0.15},      // 0.30 * 0.50
    {"disk_temp", 0.09},     // 0.30 * 0.30
    {"chassis_temp", 0.03},  // 0.30 * 0.10
    {"cpu_temp", 0.03},      // 0.30 * 0.10
    // load (0.20)
    {"aqu_sz", 0.09},        // 0.20 * 0.45
    {"await", 0.07},         // 0.20 * 0.35
    {"util", 0.04},          // 0.20 * 0.20
    // perf (0.20)
    {"w_bw", 0.048},         // 0.20 * 0.24
    {"w_iops", 0.036},       // 0.20 * 0.18
    {"w_lat", 0.036},        // 0.20 * 0.18
    {"r_bw", 0.032},         // 0.20 * 0.16
    {"r_iops", 0.024},       // 0.20 * 0.12
    {"r_lat", 0.024},        // 0.20 * 0.12
};

// -----------------------------------------------------------------
// Aggregation
// -----------------------------------------------------------------

AggregateResult Aggregate(
    const std::map<std::string, std::optional<double>>& subscores) {
    if (subscores.empty()) return {0, 0.0};
    double weighted_sum = 0.0;
    double weight_sum = 0.0;
    for (const auto& [name, weight] : kGlobalWeights) {
        const auto it = subscores.find(name);
        if (it == subscores.end() || !it->second.has_value()) continue;
        weighted_sum += weight * *it->second;
        weight_sum += weight;
    }
    if (weight_sum == 0.0) return {0, 0.0};
    const int score = static_cast<int>(kScoreScale * weighted_sum /
                                       weight_sum);
    return {score, weight_sum};
}

// -----------------------------------------------------------------
// Smoothing
// -----------------------------------------------------------------

double Smoother::Push(double raw_score) {
    // Stage 1: median of the last kMedianWindow values
    window_.push_back(raw_score);
    if (static_cast<int>(window_.size()) > kMedianWindow) {
        window_.erase(window_.begin());
    }
    std::vector<double> sorted(window_);
    std::sort(sorted.begin(), sorted.end());
    const size_t n = sorted.size();
    double median;
    if (n % 2 == 1) {
        median = sorted[n / 2];
    } else {
        median = (sorted[n / 2 - 1] + sorted[n / 2]) / 2.0;
    }

    // Stage 2: EMA
    if (!ema_.has_value()) {
        ema_ = median;
    } else {
        ema_ = kAlphaEma * median + (1.0 - kAlphaEma) * *ema_;
    }

    // Stage 3: step limiter
    if (!output_.has_value()) {
        output_ = *ema_;
    } else {
        const double lower = *output_ - kMaxStep;
        const double upper = *output_ + kMaxStep;
        output_ = std::clamp(*ema_, lower, upper);
    }

    return *output_;
}

}  // namespace mooncake
