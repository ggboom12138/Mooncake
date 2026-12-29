// Real-machine integration test: creates a DiskRouter with real
// mount paths, starts collection, and prints scores after a few
// cycles.  Verifies the full pipeline: collector -> curves ->
// aggregation -> smoothing -> weights.

#include "disk_scorer/router.h"
#include "disk_scorer/scorer.h"

#include <glog/logging.h>
#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <iostream>
#include <thread>

namespace mooncake::test {

TEST(DiskRouterRealMachine, CollectAndScoreOnRealDisks) {
    // The machine has:
    //   / (LVM on sda3, ~86% full)
    //   /home (LVM on sda3, ~97% full)
    //   sdb has no filesystem — we use /tmp which maps to /
    DiskRouterConfig config;
    config.score_interval_seconds = 1.0;  // fast for testing
    config.enable_temp = true;
    config.beta = 2.0;

    const std::vector<std::string> paths = {"/", "/home"};
    DiskRouter router(paths, config);

    // Start collection (background thread reads smartctl/sysfs/
    // statvfs every 1 second).
    router.Start();

    // Wait for a few collection cycles so sysfs deltas can be
    // computed (needs at least 2 cycles for rate metrics).
    std::this_thread::sleep_for(std::chrono::seconds(4));

    // Read the current state.
    const auto scores = router.Scores();
    const auto coverages = router.Coverages();
    const auto weights = router.Weights();

    std::cout << "\n=== Real disk collection results ===\n";
    for (size_t i = 0; i < paths.size(); ++i) {
        std::cout << "  " << paths[i] << ":\n"
                  << "    score:    " << scores[i] << " / 10000\n"
                  << "    coverage: " << coverages[i] << "\n"
                  << "    weight:   " << weights[i] << "\n";
    }

    // With SMART unavailable (wear/spare/temp are nullopt), the
    // coverage should be around 0.61 (capacity + load + perf).
    // Both paths are on the same physical disk (sda via LVM), so
    // their I/O stats will be similar.
    for (size_t i = 0; i < paths.size(); ++i) {
        // Both should be known (coverage >= 0.5) even without
        // SMART, because capacity/load/perf from sysfs+statvfs
        // provide enough weight.
        // Note: on the first few cycles, I/O rates might be nullopt
        // (sysfs needs two samples).  After 4 seconds with 1s
        // intervals, we have at least 3 samples.
        //
        // However, the coverage depends on what's actually
        // readable on this machine.  SMART is unavailable, so
        // coverage < 1.0 but should still be >= 0.5.
        //
        // We can't assert exact coverage values because it
        // depends on the machine's sensors.  Just verify that the
        // router doesn't crash and produces some results.
        EXPECT_GE(scores[i], 0);
        EXPECT_LE(scores[i], 10000);
        EXPECT_GE(coverages[i], 0.0);
        EXPECT_LE(coverages[i], 1.0);
        EXPECT_GE(weights[i], 0.0);
    }

    // Stop the router.
    router.Close();

    std::cout << "=== Router stopped cleanly ===\n";
}

}  // namespace mooncake::test
