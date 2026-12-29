// SPDX-License-Identifier: Apache-2.0
// Curve functions for the disk scorer.  Every test pins a boundary
// value, a mid-curve value, a clamp above or below the thresholds,
// and the nullopt passthrough rule.  Mirrors the LMCache test
// suite at tests/v1/distributed/scoring/test_curves.py.

#include "disk_scorer/scorer.h"

#include <gtest/gtest.h>

#include <cmath>
#include <optional>

namespace mooncake::test {

namespace {

// gtest's EXPECT_DOUBLE_EQ requires exact bitwise equality; curve
// outputs involve pow() so we compare with a tight tolerance.
void ExpectOptNear(std::optional<double> actual, double expected) {
    ASSERT_TRUE(actual.has_value());
    EXPECT_NEAR(*actual, expected, 1e-9);
}

void ExpectOptNull(std::optional<double> actual) {
    EXPECT_FALSE(actual.has_value());
}

}  // namespace

// -----------------------------------------------------------------
// WearCurve
// -----------------------------------------------------------------

TEST(WearCurve, FreshDiskScoresOne) {
    ExpectOptNear(WearCurve(0.0), 1.0);
}

TEST(WearCurve, AtCliffIsZero) {
    ExpectOptNear(WearCurve(kWearCliffPct), 0.0);
}

TEST(WearCurve, AboveCliffClampsToZero) {
    ExpectOptNear(WearCurve(99.0), 0.0);
}

TEST(WearCurve, MidValueMatchesPowerFormula) {
    const double used = 50.0;
    const double expected =
        1.0 - std::pow(used / kWearCliffPct, kWearPower);
    ExpectOptNear(WearCurve(used), expected);
}

TEST(WearCurve, MissingReadingIsNull) {
    ExpectOptNull(WearCurve(std::nullopt));
}

// -----------------------------------------------------------------
// SpareCurve
// -----------------------------------------------------------------

TEST(SpareCurve, AtFullIsOne) {
    ExpectOptNear(SpareCurve(kSpareFullPct), 1.0);
}

TEST(SpareCurve, AboveFullClampsToOne) {
    ExpectOptNear(SpareCurve(80.0), 1.0);
}

TEST(SpareCurve, AtFloorIsZero) {
    ExpectOptNear(SpareCurve(kSpareFloorPct), 0.0);
}

TEST(SpareCurve, BelowFloorClampsToZero) {
    ExpectOptNear(SpareCurve(3.0), 0.0);
}

TEST(SpareCurve, MiddleIsLinear) {
    const double spare = 20.0;
    const double expected =
        (spare - kSpareFloorPct) / (kSpareFullPct - kSpareFloorPct);
    ExpectOptNear(SpareCurve(spare), expected);
}

TEST(SpareCurve, MissingReadingIsNull) {
    ExpectOptNull(SpareCurve(std::nullopt));
}

// -----------------------------------------------------------------
// TempCurve
// -----------------------------------------------------------------

TEST(TempCurve, AtLowIsOne) {
    ExpectOptNear(TempCurve(40.0, 40.0, 65.0), 1.0);
}

TEST(TempCurve, BelowLowClampsToOne) {
    ExpectOptNear(TempCurve(30.0, 40.0, 65.0), 1.0);
}

TEST(TempCurve, AtHighIsZero) {
    ExpectOptNear(TempCurve(65.0, 40.0, 65.0), 0.0);
}

TEST(TempCurve, AboveHighClampsToZero) {
    ExpectOptNear(TempCurve(70.0, 40.0, 65.0), 0.0);
}

TEST(TempCurve, MiddleMatchesPowerFormula) {
    const double t = 52.5;
    const double expected = 1.0 - std::pow((t - 40.0) / (65.0 - 40.0), 1.5);
    ExpectOptNear(TempCurve(t, 40.0, 65.0), expected);
}

TEST(TempCurve, ClassBoundsMatchSpec) {
    EXPECT_DOUBLE_EQ(kDiskTempLowC, 40.0);
    EXPECT_DOUBLE_EQ(kDiskTempHighC, 65.0);
    EXPECT_DOUBLE_EQ(kChassisTempLowC, 30.0);
    EXPECT_DOUBLE_EQ(kChassisTempHighC, 50.0);
    EXPECT_DOUBLE_EQ(kCpuTempLowC, 50.0);
    EXPECT_DOUBLE_EQ(kCpuTempHighC, 80.0);
}

TEST(TempCurve, MissingReadingIsNull) {
    ExpectOptNull(TempCurve(std::nullopt, 40.0, 65.0));
}

// -----------------------------------------------------------------
// CapacityCurve
// -----------------------------------------------------------------

TEST(CapacityCurve, FreeZoneIsOne) {
    ExpectOptNear(CapacityCurve(kCapacityFreeUntil), 1.0);
}

TEST(CapacityCurve, BelowFreeZoneClampsToOne) {
    ExpectOptNear(CapacityCurve(0.3), 1.0);
}

TEST(CapacityCurve, DeadZoneIsZero) {
    ExpectOptNear(CapacityCurve(kCapacityDeadAt), 0.0);
}

TEST(CapacityCurve, AboveDeadZoneClampsToZero) {
    ExpectOptNear(CapacityCurve(0.99), 0.0);
}

TEST(CapacityCurve, MiddleMatchesPowerFormula) {
    const double used = 0.7;
    const double expected =
        std::pow((1.0 - used) / (1.0 - kCapacityFreeUntil),
                 kCapacityPower);
    ExpectOptNear(CapacityCurve(used), expected);
}

TEST(CapacityCurve, MissingReadingIsNull) {
    ExpectOptNull(CapacityCurve(std::nullopt));
}

// -----------------------------------------------------------------
// QueueCurve
// -----------------------------------------------------------------

TEST(QueueCurve, FreeUntilIsOne) {
    ExpectOptNear(QueueCurve(kQueueFreeUntil), 1.0);
}

TEST(QueueCurve, BelowFreeUntilClampsToOne) {
    ExpectOptNear(QueueCurve(0.5), 1.0);
}

TEST(QueueCurve, DeadAtIsZero) {
    ExpectOptNear(QueueCurve(kQueueDeadAt), 0.0);
}

TEST(QueueCurve, AboveDeadAtClampsToZero) {
    ExpectOptNear(QueueCurve(40.0), 0.0);
}

TEST(QueueCurve, MiddleMatchesPowerFormula) {
    const double depth = 9.0;
    const double expected =
        std::pow((kQueueDeadAt - depth) / (kQueueDeadAt - kQueueFreeUntil),
                 kQueuePower);
    ExpectOptNear(QueueCurve(depth), expected);
}

TEST(QueueCurve, MissingReadingIsNull) {
    ExpectOptNull(QueueCurve(std::nullopt));
}

// -----------------------------------------------------------------
// UtilCurve
// -----------------------------------------------------------------

TEST(UtilCurve, FreeUntilIsOne) {
    ExpectOptNear(UtilCurve(kUtilFreeUntil), 1.0);
}

TEST(UtilCurve, DeadAtIsZero) {
    ExpectOptNear(UtilCurve(kUtilDeadAt), 0.0);
}

TEST(UtilCurve, MiddleMatchesPowerFormula) {
    const double util = 0.7;
    const double expected = 1.0 - std::pow(
        (util - kUtilFreeUntil) / (kUtilDeadAt - kUtilFreeUntil),
        kUtilPower);
    ExpectOptNear(UtilCurve(util), expected);
}

TEST(UtilCurve, MissingReadingIsNull) {
    ExpectOptNull(UtilCurve(std::nullopt));
}

// -----------------------------------------------------------------
// AwaitCurve (latency)
// -----------------------------------------------------------------

TEST(AwaitCurve, AtReferenceIsOne) {
    ExpectOptNear(AwaitCurve(2.0), 1.0);
}

TEST(AwaitCurve, DoubleReferenceIsHalf) {
    ExpectOptNear(AwaitCurve(4.0), 0.5);
}

TEST(AwaitCurve, BelowReferenceClampsToOne) {
    ExpectOptNear(AwaitCurve(1.0), 1.0);
}

TEST(AwaitCurve, ScalesInversely) {
    ExpectOptNear(AwaitCurve(10.0), 0.2);
}

TEST(AwaitCurve, MissingReadingIsNull) {
    ExpectOptNull(AwaitCurve(std::nullopt));
}

// -----------------------------------------------------------------
// TierScore
// -----------------------------------------------------------------

TEST(TierScore, ExactTierPoints) {
    const std::vector<std::pair<double, double>> tiers = {
        {5000.0, 1.00}, {3000.0, 0.85}, {1500.0, 0.60},
        {800.0, 0.35},  {300.0, 0.15},  {50.0, 0.00}};
    EXPECT_DOUBLE_EQ(*TierScore(5000.0, tiers), 1.00);
    EXPECT_DOUBLE_EQ(*TierScore(3000.0, tiers), 0.85);
    EXPECT_DOUBLE_EQ(*TierScore(1500.0, tiers), 0.60);
    EXPECT_DOUBLE_EQ(*TierScore(800.0, tiers), 0.35);
    EXPECT_DOUBLE_EQ(*TierScore(300.0, tiers), 0.15);
    EXPECT_DOUBLE_EQ(*TierScore(50.0, tiers), 0.00);
}

TEST(TierScore, InterpolatesBetweenTiers) {
    const std::vector<std::pair<double, double>> tiers = {
        {5000.0, 1.00}, {3000.0, 0.85}};
    // (4000 - 3000) / (5000 - 3000) = 0.5 -> 0.85 + 0.5 * 0.15 = 0.925
    EXPECT_NEAR(*TierScore(4000.0, tiers), 0.925, 1e-9);
}

TEST(TierScore, ClampsAboveTopTier) {
    const std::vector<std::pair<double, double>> tiers = {
        {5000.0, 1.00}, {3000.0, 0.85}};
    EXPECT_DOUBLE_EQ(*TierScore(6000.0, tiers), 1.00);
}

TEST(TierScore, ClampsBelowBottomTier) {
    const std::vector<std::pair<double, double>> tiers = {
        {5000.0, 1.00}, {3000.0, 0.85}};
    EXPECT_DOUBLE_EQ(*TierScore(25.0, tiers), 0.85);
}

TEST(TierScore, MissingReadingIsNull) {
    const std::vector<std::pair<double, double>> tiers = {
        {5000.0, 1.00}, {3000.0, 0.85}};
    EXPECT_FALSE(TierScore(std::nullopt, tiers).has_value());
}

TEST(TierScore, WriteLatencyTable) {
    EXPECT_DOUBLE_EQ(*TierScore(0.02, kWWriteLatTiers), 1.00);
    EXPECT_NEAR(*TierScore(0.05, kWWriteLatTiers), 0.85, 1e-9);
    EXPECT_DOUBLE_EQ(*TierScore(10.0, kWWriteLatTiers), 0.00);
}

TEST(TierScore, ReadIopsTableUsesItsOwnTiers) {
    EXPECT_DOUBLE_EQ(*TierScore(200000.0, kReadIopsTiers), 1.00);
    EXPECT_NEAR(*TierScore(50000.0, kReadIopsTiers), 0.85, 1e-9);
    EXPECT_DOUBLE_EQ(*TierScore(200.0, kReadIopsTiers), 0.00);
}

TEST(TierScore, ReadBwSharesWriteTable) {
    // R_BW_TIERS == W_BW_TIERS (same values, same scores)
    EXPECT_EQ(kReadBwTiers.size(), kWriteBwTiers.size());
    for (size_t i = 0; i < kReadBwTiers.size(); ++i) {
        EXPECT_DOUBLE_EQ(kReadBwTiers[i].first, kWriteBwTiers[i].first);
        EXPECT_DOUBLE_EQ(kReadBwTiers[i].second, kWriteBwTiers[i].second);
    }
}

// -----------------------------------------------------------------
// BlendPerf
// -----------------------------------------------------------------

TEST(BlendPerf, BlendsAbsoluteAndRelative) {
    const double expected =
        kPerfAbsShare * 0.6 + kPerfRelShare * 1.0;
    EXPECT_NEAR(*BlendPerf(0.6, 1.0), expected, 1e-9);
}

TEST(BlendPerf, AbsoluteOnlyUsesAbsolute) {
    EXPECT_NEAR(*BlendPerf(0.5, std::nullopt), 0.5, 1e-9);
}

TEST(BlendPerf, RelativeOnlyUsesRelative) {
    EXPECT_NEAR(*BlendPerf(std::nullopt, 0.5), 0.5, 1e-9);
}

TEST(BlendPerf, BothMissingIsNull) {
    EXPECT_FALSE(BlendPerf(std::nullopt, std::nullopt).has_value());
}

TEST(BlendPerf, SharesSumToOne) {
    EXPECT_NEAR(kPerfAbsShare + kPerfRelShare, 1.0, 1e-12);
}

}  // namespace mooncake::test
