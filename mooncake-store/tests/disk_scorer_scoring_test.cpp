// SPDX-License-Identifier: Apache-2.0
// Aggregation and smoothing for the disk scorer.  Aggregation drops
// missing sub-metrics from both the numerator and the denominator;
// coverage is the fraction of weight still in play; the score lands
// in [0, 10000].  The Smoother pins the exact median->EMA->step
// chain for a three-sample sequence.  Mirrors the LMCache test
// suite at tests/v1/distributed/scoring/test_scorer.py.

#include "disk_scorer/scorer.h"

#include <gtest/gtest.h>

#include <map>
#include <optional>
#include <string>

namespace mooncake::test {

namespace {

// Build a subscores map with every metric set to the given value.
std::map<std::string, std::optional<double>> AllOnes() {
    std::map<std::string, std::optional<double>> subscores;
    for (const auto& [name, _] : kGlobalWeights) {
        subscores[name] = 1.0;
    }
    return subscores;
}

}  // namespace

// -----------------------------------------------------------------
// Global weights
// -----------------------------------------------------------------

TEST(GlobalWeights, FifteenSubMetrics) {
    EXPECT_EQ(kGlobalWeights.size(), 15u);
}

TEST(GlobalWeights, SumToOne) {
    double sum = 0.0;
    for (const auto& [_, weight] : kGlobalWeights) {
        sum += weight;
    }
    EXPECT_NEAR(sum, 1.0, 1e-12);
}

TEST(GlobalWeights, WearIsDimensionTimesSub) {
    // lifespan 0.30 * wear 0.70 = 0.21
    EXPECT_NEAR(kGlobalWeights.at("wear"), 0.21, 1e-12);
}

TEST(GlobalWeights, SpareGlobalWeight) {
    // lifespan 0.30 * spare 0.30 = 0.09
    EXPECT_NEAR(kGlobalWeights.at("spare"), 0.09, 1e-12);
}

TEST(GlobalWeights, CapacityGlobalWeight) {
    // health 0.30 * capacity 0.50 = 0.15
    EXPECT_NEAR(kGlobalWeights.at("capacity"), 0.15, 1e-12);
}

TEST(GlobalWeights, CpuTempGlobalWeight) {
    // health 0.30 * cpu_temp 0.10 = 0.03
    EXPECT_NEAR(kGlobalWeights.at("cpu_temp"), 0.03, 1e-12);
}

TEST(GlobalWeights, AwaitGlobalWeight) {
    // load 0.20 * await 0.35 = 0.07
    EXPECT_NEAR(kGlobalWeights.at("await"), 0.07, 1e-12);
}

TEST(GlobalWeights, WriteBwGlobalWeight) {
    // perf 0.20 * w_bw 0.24 = 0.048
    EXPECT_NEAR(kGlobalWeights.at("w_bw"), 0.048, 1e-12);
}

TEST(GlobalWeights, ReadLatGlobalWeight) {
    // perf 0.20 * r_lat 0.12 = 0.024
    EXPECT_NEAR(kGlobalWeights.at("r_lat"), 0.024, 1e-12);
}

// -----------------------------------------------------------------
// Aggregate
// -----------------------------------------------------------------

TEST(Aggregate, FullCoverageAllOnesScoresTenThousand) {
    const auto result = Aggregate(AllOnes());
    EXPECT_EQ(result.score, 10000);
    EXPECT_NEAR(result.coverage, 1.0, 1e-9);
}

TEST(Aggregate, AllZerosScoresZeroWithFullCoverage) {
    std::map<std::string, std::optional<double>> subscores;
    for (const auto& [name, _] : kGlobalWeights) {
        subscores[name] = 0.0;
    }
    const auto result = Aggregate(subscores);
    EXPECT_EQ(result.score, 0);
    EXPECT_NEAR(result.coverage, 1.0, 1e-9);
}

TEST(Aggregate, UniformHalfScoresFiveThousand) {
    std::map<std::string, std::optional<double>> subscores;
    for (const auto& [name, _] : kGlobalWeights) {
        subscores[name] = 0.5;
    }
    const auto result = Aggregate(subscores);
    EXPECT_NEAR(result.score, 5000, 1.0);
}

TEST(Aggregate, MissingMetricDropsFromNumeratorAndDenominator) {
    auto subscores = AllOnes();
    subscores["wear"] = std::nullopt;  // 0.21 of weight leaves
    const auto result = Aggregate(subscores);
    EXPECT_EQ(result.score, 10000);
    EXPECT_NEAR(result.coverage, 0.79, 1e-9);
}

TEST(Aggregate, MissingMetricScalesItsWeightOut) {
    auto subscores = AllOnes();
    subscores["wear"] = std::nullopt;
    subscores["spare"] = 0.0;  // only spare contributes zero
    const auto result = Aggregate(subscores);
    // weighted sum = 0.79 - 0.09 = 0.70 over 0.79 of weight
    EXPECT_NEAR(result.score, static_cast<int>(10000.0 * 0.70 / 0.79), 2.0);
}

TEST(Aggregate, NoReadingsScoresZeroWithZeroCoverage) {
    std::map<std::string, std::optional<double>> subscores;
    for (const auto& [name, _] : kGlobalWeights) {
        subscores[name] = std::nullopt;
    }
    const auto result = Aggregate(subscores);
    EXPECT_EQ(result.score, 0);
    EXPECT_NEAR(result.coverage, 0.0, 1e-9);
}

TEST(Aggregate, UnknownMetricNamesAreIgnored) {
    auto subscores = AllOnes();
    subscores["not_a_metric"] = 0.0;
    const auto result = Aggregate(subscores);
    EXPECT_EQ(result.score, 10000);
    EXPECT_NEAR(result.coverage, 1.0, 1e-9);
}

TEST(Aggregate, EmptyMapScoresZero) {
    const auto result = Aggregate({});
    EXPECT_EQ(result.score, 0);
    EXPECT_NEAR(result.coverage, 0.0, 1e-9);
}

TEST(Aggregate, MinCoverageConstant) {
    EXPECT_DOUBLE_EQ(kMinCoverage, 0.5);
}

// -----------------------------------------------------------------
// Smoother (median 3 -> EMA 0.2 -> step 500)
// -----------------------------------------------------------------

TEST(Smoother, FirstSamplePassesThrough) {
    Smoother smoother;
    EXPECT_NEAR(smoother.Push(8000.0), 8000.0, 1e-9);
}

TEST(Smoother, StepLimitCapsChangeAtFiveHundred) {
    Smoother smoother;
    smoother.Push(5000.0);
    EXPECT_NEAR(smoother.Push(10000.0), 5500.0, 1e-9);
}

TEST(Smoother, StepLimitCapsDownwardChangeAtFiveHundred) {
    Smoother smoother;
    smoother.Push(5000.0);
    EXPECT_NEAR(smoother.Push(0.0), 4500.0, 1e-9);
}

TEST(Smoother, ChainOrderMedianEmaStep) {
    // Pins the exact composition for the sequence
    // [8000, 100, 5000] -> outputs [8000, 7500, 7000]
    Smoother smoother;
    EXPECT_NEAR(smoother.Push(8000.0), 8000.0, 1e-9);
    // window [8000, 100] -> median (8000+100)/2 = 4050
    // ema = 0.2*4050 + 0.8*8000 = 7210
    // step clamps to 8000-500 = 7500
    EXPECT_NEAR(smoother.Push(100.0), 7500.0, 1e-9);
    // window [8000, 100, 5000] -> median 5000
    // ema = 0.2*5000 + 0.8*7210 = 6768
    // step clamps to 7500-500 = 7000
    EXPECT_NEAR(smoother.Push(5000.0), 7000.0, 1e-9);
}

TEST(Smoother, MedianWindowConstant) {
    EXPECT_EQ(kMedianWindow, 3);
}

TEST(Smoother, AlphaEmaConstant) {
    EXPECT_DOUBLE_EQ(kAlphaEma, 0.2);
}

TEST(Smoother, MaxStepConstant) {
    EXPECT_EQ(kMaxStep, 500);
}

}  // namespace mooncake::test
