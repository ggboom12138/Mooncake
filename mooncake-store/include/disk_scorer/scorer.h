// SPDX-License-Identifier: Apache-2.0
// Scoring utilities for SSD state-aware disk placement.  Pure
// curve functions, tier tables, the aggregation model with
// smoothing, and the global weight table.  Mirrors the LMCache
// Python module lmcache/v1/distributed/scoring/{curves,scorer}.py.

#pragma once

#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mooncake {

// -----------------------------------------------------------------
// Curve constants
// -----------------------------------------------------------------

// Wear (lifespan dimension, weight 0.70 of 0.30)
constexpr double kWearCliffPct = 95.0;   // >= this -> score 0
constexpr double kWearPower = 1.5;       // exponent on used/cliff

// Spare (lifespan dimension, weight 0.30 of 0.30)
constexpr double kSpareFullPct = 50.0;   // >= this -> score 1
constexpr double kSpareFloorPct = 5.0;   // <= this -> score 0

// Temperature (health dimension, three sub-metrics)
constexpr double kDiskTempLowC = 40.0;      // <= low -> score 1
constexpr double kDiskTempHighC = 65.0;     // >= high -> score 0
constexpr double kChassisTempLowC = 30.0;
constexpr double kChassisTempHighC = 50.0;
constexpr double kCpuTempLowC = 50.0;
constexpr double kCpuTempHighC = 80.0;

// Capacity (health dimension, weight 0.50 of 0.30)
constexpr double kCapacityFreeUntil = 0.60;  // <= this -> score 1
constexpr double kCapacityDeadAt = 0.95;     // >= this -> score 0
constexpr double kCapacityPower = 0.6;      // exponent on free fraction

// Queue depth (load dimension, weight 0.45 of 0.20)
constexpr double kQueueFreeUntil = 2.0;   // <= this -> score 1
constexpr double kQueueDeadAt = 16.0;     // >= this -> score 0
constexpr double kQueuePower = 1.5;

// Utilization (load dimension, weight 0.20 of 0.20)
constexpr double kUtilFreeUntil = 0.50;
constexpr double kUtilDeadAt = 0.90;
constexpr double kUtilPower = 1.5;

// Latency (load dimension, weight 0.35 of 0.20)
constexpr double kAwaitReferenceMs = 2.0;  // scores 1.0 at or below

// Perf blend shares
constexpr double kPerfAbsShare = 0.8;
constexpr double kPerfRelShare = 0.2;

// -----------------------------------------------------------------
// Curve functions (optional<double> in, optional<double> out)
// -----------------------------------------------------------------

// Score remaining write endurance: 1.0 at 0% used, 0.0 at or above
// the cliff, 1-(u/cliff)^power in between.
std::optional<double> WearCurve(std::optional<double> used_pct);

// Score available spare blocks: 1.0 at or above full, 0.0 at or
// below floor, linear in between.
std::optional<double> SpareCurve(std::optional<double> spare_pct);

// Score a temperature reading against its [low, high] comfort
// band: 1.0 at or below low, 0.0 at or above high, power curve in
// between.
std::optional<double> TempCurve(std::optional<double> temp_c, double low,
                                double high);

// Score the used capacity fraction of a disk.
std::optional<double> CapacityCurve(std::optional<double> used_ratio);

// Score the average I/O queue depth of a disk.
std::optional<double> QueueCurve(std::optional<double> avg_queue_depth);

// Score the busy-time fraction of a disk.
std::optional<double> UtilCurve(std::optional<double> util);

// Score an average I/O latency against the reference: lower is
// better, saturating at 1.0.
std::optional<double> AwaitCurve(std::optional<double> await_ms);

// -----------------------------------------------------------------
// Tier tables for the perf dimension (6 sub-metrics)
// -----------------------------------------------------------------

// (value, score) pairs, sorted by descending value; linear
// interpolation between adjacent tiers, clamped outside.
using TierTable = std::vector<std::pair<double, double>>;

extern const TierTable kWriteBwTiers;    // MB/s
extern const TierTable kWriteIopsTiers;
extern const TierTable kWriteLatTiers;    // ms
extern const TierTable kReadBwTiers;      // MB/s (same as write)
extern const TierTable kReadIopsTiers;
extern const TierTable kReadLatTiers;     // ms

// Score a value against a descending (value, score) tier table.
// Linear interpolation between adjacent tiers; clamped to the top
// score above the highest tier and to the bottom score below the
// lowest tier.
std::optional<double> TierScore(std::optional<double> value,
                                const TierTable& tiers);

// Blend an absolute tier score with a relative score.  In the
// current pipeline rel is always nullopt (the parameter is
// retained for future use), so the blend resolves to abs.
std::optional<double> BlendPerf(std::optional<double> abs_score,
                                std::optional<double> rel_score);

// -----------------------------------------------------------------
// Sub-metric names and global weights
// -----------------------------------------------------------------

// Global weight per sub-metric = dimension weight * sub-metric
// weight.  15 entries summing to 1.0.
extern const std::map<std::string, double> kGlobalWeights;

// -----------------------------------------------------------------
// Aggregation
// -----------------------------------------------------------------

// Coverage below this fraction makes a disk "unknown".
constexpr double kMinCoverage = 0.5;

// The score scale factor: [0,1] -> [0,10000].
constexpr int kScoreScale = 10000;

struct AggregateResult {
    int score;       // [0, kScoreScale]
    double coverage; // [0, 1]
};

// Aggregate per-sub-metric scores into a disk score and coverage.
// A nullopt sub-metric drops from both the numerator and the
// denominator; a name not in kGlobalWeights is ignored.
AggregateResult Aggregate(
    const std::map<std::string, std::optional<double>>& subscores);

// -----------------------------------------------------------------
// Smoothing
// -----------------------------------------------------------------

// Per-disk smoothing chain: median(3) -> EMA(0.2) -> step(500).
constexpr int kMedianWindow = 3;
constexpr double kAlphaEma = 0.2;
constexpr int kMaxStep = 500;

// Median of last kMedianWindow raw scores, then EMA, then a step
// limiter.  The first sample passes through.
class Smoother {
   public:
    Smoother() = default;

    // Feed one raw score and return the smoothed output.
    double Push(double raw_score);

   private:
    std::vector<double> window_;
    std::optional<double> ema_;
    std::optional<double> output_;
};

}  // namespace mooncake
