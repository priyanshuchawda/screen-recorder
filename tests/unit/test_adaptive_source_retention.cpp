#include <gtest/gtest.h>

#include <cstdint>
#include <memory>
#include <vector>

#include "sync/adaptive_source_retention.h"

namespace {
struct FakeSource { uint64_t id; };
}

TEST(AdaptiveSourceRetention, LaterCoalescedCapturesCannotReplaceOpeningSurface) {
    sr::AdaptiveSourceRetention<FakeSource> retained;
    auto opening = std::make_shared<FakeSource>(FakeSource{1});
    auto first_change = std::make_shared<FakeSource>(FakeSource{2});
    auto latest_change = std::make_shared<FakeSource>(FakeSource{3});

    ASSERT_TRUE(retained.retain_opening(opening));
    retained.retain_change(first_change);
    retained.retain_change(latest_change);

    EXPECT_EQ(retained.find(1), opening);
    EXPECT_EQ(retained.find(2), nullptr);
    EXPECT_EQ(retained.find(3), latest_change);
    EXPECT_EQ(retained.held_capture_ids(), (std::vector<uint64_t>{1, 3}));

    retained.activate(opening);
    EXPECT_EQ(retained.active(), opening);
    EXPECT_EQ(retained.opening(), nullptr);
    EXPECT_EQ(retained.find(3), latest_change);
}

TEST(AdaptiveSourceRetention, StopCancellationReleasesOnlyMatchingDeferredCapture) {
    sr::AdaptiveSourceRetention<FakeSource> retained;
    auto opening = std::make_shared<FakeSource>(FakeSource{1});
    auto change = std::make_shared<FakeSource>(FakeSource{2});
    ASSERT_TRUE(retained.retain_opening(opening));
    retained.retain_change(change);
    retained.cancel_capture(2);
    EXPECT_EQ(retained.find(1), opening);
    EXPECT_EQ(retained.find(2), nullptr);
}
