// SPDX-License-Identifier: Apache-2.0
// Disk router for state-aware selection.  Weights: (score/10000)^beta
// with a floor lifting every non-zero weight to max*0.03.  A disk at
// or above 75C is gated.  A disk whose coverage is under 0.5 is
// unknown and gets a 0.05 trickle weight.  All disks gated falls
// back to round-robin.  Mirrors the LMCache test suite at
// tests/v1/distributed/scoring/test_router.py.

#include "disk_scorer/router.h"

#include <gtest/gtest.h>

#include <optional>
#include <random>
#include <string>
#include <vector>

namespace mooncake::test {

namespace {

using InjectionEntry = DiskRouter::InjectionEntry;

std::vector<std::string> TwoPaths() {
    return {"/mnt/disk0", "/mnt/disk1"};
}

DiskRouterConfig DefaultConfig() {
    return DiskRouterConfig{};
}

}  // namespace

// -----------------------------------------------------------------
// Weight computation
// -----------------------------------------------------------------

TEST(DiskRouterWeights, BetaTwoGivesTenXFor9600Vs3000) {
    DiskRouter router(TwoPaths(), DefaultConfig());
    router.InjectScores({
        {0, 9600.0, 1.0, std::nullopt},
        {1, 3000.0, 1.0, std::nullopt},
    });
    const auto weights = router.Weights();
    // (0.96/0.30)^2 = 10.24
    EXPECT_NEAR(weights[0] / weights[1], std::pow(0.96 / 0.30, 2.0), 1e-6);
}

TEST(DiskRouterWeights, BetaFourGivesPowerRatioFor10000Vs5000) {
    DiskRouterConfig config;
    config.beta = 4.0;
    DiskRouter router(TwoPaths(), config);
    router.InjectScores({
        {0, 10000.0, 1.0, std::nullopt},
        {1, 5000.0, 1.0, std::nullopt},
    });
    const auto weights = router.Weights();
    // (1.0/0.50)^4 = 16; floor does not trigger because
    // (0.5)^4 = 0.0625 > max_weight * 0.03 = 0.03
    EXPECT_NEAR(weights[0] / weights[1], std::pow(1.0 / 0.50, 4.0), 1e-6);
}

TEST(DiskRouterWeights, FloorLiftsSmallNonzeroToThreePercentOfMax) {
    DiskRouter router(TwoPaths(), DefaultConfig());
    router.InjectScores({
        {0, 10000.0, 1.0, std::nullopt},
        {1, 100.0, 1.0, std::nullopt},
    });
    const auto weights = router.Weights();
    // (0.01)^2 = 0.0001 -> lifted to 1.0 * 0.03
    EXPECT_NEAR(weights[1], 0.03 * weights[0], 1e-9);
}

TEST(DiskRouterWeights, ZeroWeightStaysZero) {
    DiskRouter router(TwoPaths(), DefaultConfig());
    router.InjectScores({
        {0, 10000.0, 1.0, std::nullopt},
        {1, 0.0, 1.0, std::nullopt},
    });
    const auto weights = router.Weights();
    EXPECT_DOUBLE_EQ(weights[1], 0.0);
}

TEST(DiskRouterWeights, TempAtRejectThresholdGatesDisk) {
    DiskRouter router(TwoPaths(), DefaultConfig());
    router.InjectScores({
        {0, 10000.0, 1.0, 75.0},
        {1, 5000.0, 1.0, std::nullopt},
    });
    const auto weights = router.Weights();
    EXPECT_DOUBLE_EQ(weights[0], 0.0);
    EXPECT_GT(weights[1], 0.0);
}

TEST(DiskRouterWeights, TempJustBelowThresholdStaysEligible) {
    DiskRouter router(TwoPaths(), DefaultConfig());
    router.InjectScores({
        {0, 10000.0, 1.0, 74.9},
        {1, 5000.0, 1.0, std::nullopt},
    });
    const auto weights = router.Weights();
    EXPECT_GT(weights[0], 0.0);
}

TEST(DiskRouterWeights, UnknownCoverageGetsTrickleWeight) {
    DiskRouter router(TwoPaths(), DefaultConfig());
    router.InjectScores({
        {0, 10000.0, 0.4, std::nullopt},
        {1, 5000.0, 1.0, std::nullopt},
    });
    const auto weights = router.Weights();
    // unknown means we cannot see it, not that it is broken
    EXPECT_NEAR(weights[0], kStateMinWeight, 1e-9);
}

TEST(DiskRouterWeights, CoverageAtMinBoundaryIsSelectable) {
    DiskRouter router(TwoPaths(), DefaultConfig());
    router.InjectScores({
        {0, 10000.0, 0.5, std::nullopt},
        {1, 5000.0, 1.0, std::nullopt},
    });
    const auto weights = router.Weights();
    EXPECT_GT(weights[0], 0.0);
}

// -----------------------------------------------------------------
// Construction
// -----------------------------------------------------------------

TEST(DiskRouterConstruction, SingleDiskThrows) {
    EXPECT_THROW(
        DiskRouter({"/mnt/disk0"}, DefaultConfig()),
        std::invalid_argument);
}

TEST(DiskRouterConstruction, ZeroDisksThrows) {
    EXPECT_THROW(
        DiskRouter({}, DefaultConfig()),
        std::invalid_argument);
}

// -----------------------------------------------------------------
// Selection
// -----------------------------------------------------------------

TEST(DiskRouterSelection, AllGatedFallsBackToRandom) {
    DiskRouter router(TwoPaths(), DefaultConfig());
    router.InjectScores({
        {0, 10000.0, 1.0, 80.0},
        {1, 8000.0, 1.0, 76.0},
    });
    std::mt19937_64 rng(42);
    const int idx = router.SelectDisk(rng);
    EXPECT_TRUE(idx == 0 || idx == 1);
}

TEST(DiskRouterSelection, NoScoresYetPicksWithTrickleWeight) {
    DiskRouter router(TwoPaths(), DefaultConfig());
    std::mt19937_64 rng(42);
    const int idx = router.SelectDisk(rng);
    EXPECT_TRUE(idx == 0 || idx == 1);
}

TEST(DiskRouterSelection, ReturnsValidDiskIndex) {
    DiskRouter router(TwoPaths(), DefaultConfig());
    router.InjectScores({
        {0, 10000.0, 1.0, std::nullopt},
        {1, 8000.0, 1.0, std::nullopt},
    });
    std::mt19937_64 rng(42);
    const int idx = router.SelectDisk(rng);
    EXPECT_TRUE(idx == 0 || idx == 1);
}

TEST(DiskRouterSelection, HealthierDiskGetsMajority) {
    DiskRouter router(TwoPaths(), DefaultConfig());
    router.InjectScores({
        {0, 9600.0, 1.0, std::nullopt},
        {1, 3000.0, 1.0, std::nullopt},
    });
    std::mt19937_64 rng(42);
    int counts[2] = {0, 0};
    for (int i = 0; i < 400; ++i) {
        const int idx = router.SelectDisk(rng);
        ++counts[idx];
    }
    // p(disk0) = 0.96^2 / (0.96^2 + 0.3^2) = 0.911 -> ~364 of 400
    EXPECT_GT(counts[0], 300);
    // the floor keeps the weak disk reachable
    EXPECT_GT(counts[1], 0);
}

TEST(DiskRouterSelection, GatedDiskIsNeverPicked) {
    DiskRouter router(TwoPaths(), DefaultConfig());
    router.InjectScores({
        {0, 10000.0, 1.0, 80.0},
        {1, 5000.0, 1.0, std::nullopt},
    });
    std::mt19937_64 rng(42);
    for (int i = 0; i < 100; ++i) {
        EXPECT_EQ(router.SelectDisk(rng), 1);
    }
}

// -----------------------------------------------------------------
// Constants
// -----------------------------------------------------------------

TEST(DiskRouterConstants, BetaDefault) {
    EXPECT_DOUBLE_EQ(kBetaDefault, 2.0);
}

TEST(DiskRouterConstants, WeightFloorRatio) {
    EXPECT_DOUBLE_EQ(kWeightFloorRatio, 0.03);
}

TEST(DiskRouterConstants, StateMinWeight) {
    EXPECT_DOUBLE_EQ(kStateMinWeight, 0.05);
}

TEST(DiskRouterConstants, TempRejectC) {
    EXPECT_DOUBLE_EQ(kTempRejectC, 75.0);
}

}  // namespace mooncake::test
