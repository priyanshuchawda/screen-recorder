#include <gtest/gtest.h>

#include <mfapi.h>
#include <chrono>
#include <memory>
#include <thread>
#include "encoder/tracked_sample_allocator.h"

using Microsoft::WRL::ComPtr;

TEST(TrackedSurfaceSampleTest, ReturnsSurfaceLeaseAfterMediaFoundationReleasesSample) {
    ASSERT_TRUE(SUCCEEDED(MFStartup(MF_VERSION)));

    auto slot = std::make_shared<sr::TextureSurfaceSlot>();
    slot->available.store(false, std::memory_order_release);
    auto lease = std::make_shared<sr::TextureSurfaceLease>(slot);
    ComPtr<IMFSample> sample;
    ASSERT_TRUE(SUCCEEDED(sr::create_tracked_surface_sample(lease, &sample)));
    lease.reset();
    EXPECT_FALSE(slot->available.load(std::memory_order_acquire));

    sample.Reset();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!slot->available.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    EXPECT_TRUE(slot->available.load(std::memory_order_acquire));
    EXPECT_TRUE(SUCCEEDED(MFShutdown()));
}

TEST(TrackedSurfaceSampleTest, PoolHighWaterSurvivesCaptureTeardownAndLateLeaseRelease) {
    auto telemetry = std::make_shared<sr::Nv12SurfacePoolTelemetry>();
    telemetry->capacity.store(18, std::memory_order_release);
    telemetry->active.store(true, std::memory_order_release);
    auto first = std::make_shared<sr::TextureSurfaceSlot>(telemetry);
    auto second = std::make_shared<sr::TextureSurfaceSlot>(telemetry);
    ASSERT_TRUE(first->try_acquire());
    ASSERT_TRUE(second->try_acquire());
    auto first_lease = std::make_shared<sr::TextureSurfaceLease>(first);
    auto second_lease = std::make_shared<sr::TextureSurfaceLease>(second);
    EXPECT_EQ(telemetry->leased.load(std::memory_order_acquire), 2u);
    EXPECT_EQ(telemetry->leased_high_water.load(std::memory_order_acquire), 2u);

    // Simulate CaptureEngine::stop(): the capture implementation is gone,
    // but encoder-owned surface leases still carry their session telemetry.
    telemetry->active.store(false, std::memory_order_release);
    first_lease.reset();
    EXPECT_EQ(telemetry->leased.load(std::memory_order_acquire), 1u);
    EXPECT_EQ(telemetry->leased_high_water.load(std::memory_order_acquire), 2u);
    EXPECT_FALSE(telemetry->active.load(std::memory_order_acquire));

    // A later session has independent accounting; a late release from the old
    // session cannot change its counters.
    auto next_session = std::make_shared<sr::Nv12SurfacePoolTelemetry>();
    next_session->capacity.store(18, std::memory_order_release);
    auto next_slot = std::make_shared<sr::TextureSurfaceSlot>(next_session);
    ASSERT_TRUE(next_slot->try_acquire());
    EXPECT_EQ(next_session->leased.load(std::memory_order_acquire), 1u);
    EXPECT_EQ(next_session->leased_high_water.load(std::memory_order_acquire), 1u);
    second_lease.reset();
    EXPECT_EQ(telemetry->leased.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(next_session->leased.load(std::memory_order_acquire), 1u);
}
