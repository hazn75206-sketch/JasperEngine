// (c) Eduardo Doria and contributors
// SPDX-License-Identifier: MIT

#include <gtest/gtest.h>

#include "render/SceneGrid.h"

#include <cmath>
#include <limits>

namespace SceneGridTest_cpp {

using namespace jasperengine::editor;

TEST(SceneGrid, DefaultGridIsBounded) {
    const scenegrid::Plan plan = scenegrid::makePlan(1.0f, 8000.0f, 0.0f, 0.0f);
    EXPECT_FLOAT_EQ(plan.spacing, 63.0f);
    EXPECT_EQ(plan.halfExtent, 8000.0f);
    EXPECT_EQ(plan.x.first, -127LL);
    EXPECT_EQ(plan.x.last, 126LL);
    EXPECT_EQ(plan.x.count, 254);
    EXPECT_EQ(plan.z.first, -127LL);
    EXPECT_EQ(plan.z.last, 126LL);
    EXPECT_EQ(plan.z.count, 254);
    EXPECT_LE(plan.x.count + plan.z.count + 1, 2 * (scenegrid::kMaxIntervalsPerAxis + 1) + 1);
}

TEST(SceneGrid, SpacingIsPreservedWithinTheCap) {
    const scenegrid::Plan plan = scenegrid::makePlan(1.0f, 100.0f, 0.0f, 0.0f);
    EXPECT_FLOAT_EQ(plan.spacing, 1.0f);
    EXPECT_EQ(plan.x.first, -100LL);
    EXPECT_EQ(plan.x.last, 100LL);
    EXPECT_EQ(plan.x.count, 201);
}

TEST(SceneGrid, LargerConfiguredSpacingIsPreserved) {
    const scenegrid::Plan plan = scenegrid::makePlan(100.0f, 8000.0f, 0.0f, 0.0f);
    EXPECT_FLOAT_EQ(plan.spacing, 100.0f);
    EXPECT_EQ(plan.x.first, -80LL);
    EXPECT_EQ(plan.x.last, 80LL);
    EXPECT_EQ(plan.x.count, 161);
}

TEST(SceneGrid, IntervalCapIsConfigurable) {
    const scenegrid::Plan plan = scenegrid::makePlan(1.0f, 8000.0f, 0.0f, 0.0f, 100);
    EXPECT_FLOAT_EQ(plan.spacing, 160.0f);
    EXPECT_EQ(plan.x.first, -50LL);
    EXPECT_EQ(plan.x.last, 50LL);
    EXPECT_EQ(plan.x.count, 101);
    EXPECT_EQ(plan.z.count, 101);
}

TEST(SceneGrid, InvalidInputsFallBackSafely) {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float infinity = std::numeric_limits<float>::infinity();
    for (float spacing : {0.0f, -1.0f, nan, infinity}) {
        const scenegrid::Plan plan = scenegrid::makePlan(spacing, 100.0f, 0.0f, 0.0f);
        EXPECT_FLOAT_EQ(plan.spacing, 1.0f);
        EXPECT_EQ(plan.x.count, 201);
        EXPECT_EQ(plan.z.count, 201);
    }
    const scenegrid::Plan flat = scenegrid::makePlan(1.0f, infinity, nan, -infinity);
    EXPECT_FLOAT_EQ(flat.spacing, 1.0f);
    EXPECT_EQ(flat.x.count, 1);
    EXPECT_EQ(flat.z.count, 1);
    EXPECT_EQ(flat.x.first, 0LL);
    EXPECT_EQ(flat.x.last, 0LL);
}

TEST(SceneGrid, OffsetKeepsTheGridCappedAndIncludesOrigin) {
    const scenegrid::Plan plan = scenegrid::makePlan(1.0f, 8000.0f, 1234.5f, -0.5f);
    EXPECT_FLOAT_EQ(plan.spacing, 63.0f);
    EXPECT_LE(plan.x.count, scenegrid::kMaxIntervalsPerAxis + 1);
    EXPECT_LE(plan.z.count, scenegrid::kMaxIntervalsPerAxis + 1);
    EXPECT_LE(plan.x.first, 0LL);
    EXPECT_GE(plan.x.last, 0LL);
}

}
