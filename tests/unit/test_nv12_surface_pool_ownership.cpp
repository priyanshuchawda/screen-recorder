#include <gtest/gtest.h>

#include "utils/render_frame.h"

#include <array>
#include <memory>
#include <new>
#include <vector>

namespace {

template <size_t N>
struct SimulatedPool {
    std::shared_ptr<sr::Nv12SurfacePoolTelemetry> telemetry =
        std::make_shared<sr::Nv12SurfacePoolTelemetry>();
    std::array<std::shared_ptr<sr::TextureSurfaceSlot>, N> slots{};

    SimulatedPool() {
        telemetry->capacity.store(N, std::memory_order_release);
        telemetry->active.store(true, std::memory_order_release);
        for (auto& slot : slots) slot = std::make_shared<sr::TextureSurfaceSlot>(telemetry);
    }

    std::shared_ptr<sr::TextureSurfaceLease> acquire() {
        for (auto& slot : slots) {
            if (slot->try_acquire()) return std::make_shared<sr::TextureSurfaceLease>(slot);
        }
        return {};
    }
};

template <size_t N>
void ExercisePoolOwnership() {
    SimulatedPool<N> pool;
    std::vector<std::shared_ptr<sr::TextureSurfaceLease>> queued;
    for (size_t i = 0; i < N; ++i) {
        auto lease = pool.acquire();
        ASSERT_NE(lease, nullptr);
        queued.push_back(std::move(lease)); // capture queue retains each surface
    }
    EXPECT_EQ(pool.telemetry->leased.load(std::memory_order_acquire), N);
    EXPECT_EQ(pool.telemetry->leased_high_water.load(std::memory_order_acquire), N);
    EXPECT_EQ(pool.acquire(), nullptr); // full queue / encoder stall: no recycling

    // A retained duplicate and a prepared/in-flight encoder reference share
    // the existing lease; they do not manufacture another surface slot.
    auto retained_duplicate = queued.back();
    auto prepared_input = queued.back();
    auto in_flight_input = prepared_input;
    queued.pop_back();
    EXPECT_EQ(pool.telemetry->leased.load(std::memory_order_acquire), N);
    EXPECT_EQ(pool.acquire(), nullptr);

    // Completing unrelated inputs frees only their own slots.
    queued.erase(queued.begin());
    ASSERT_EQ(pool.telemetry->leased.load(std::memory_order_acquire), N - 1);
    auto replacement = pool.acquire();
    ASSERT_NE(replacement, nullptr);
    EXPECT_EQ(pool.telemetry->leased.load(std::memory_order_acquire), N);

    // Pause/resume retains the duplicate; stop/drain releases the remaining
    // queued inputs. The encoder's late completion still protects its slot.
    queued.clear();
    replacement.reset();
    EXPECT_EQ(pool.telemetry->leased.load(std::memory_order_acquire), 1u);
    retained_duplicate.reset();
    prepared_input.reset();
    EXPECT_EQ(pool.telemetry->leased.load(std::memory_order_acquire), 1u);
    in_flight_input.reset();
    EXPECT_EQ(pool.telemetry->leased.load(std::memory_order_acquire), 0u);
    EXPECT_EQ(pool.telemetry->leased_high_water.load(std::memory_order_acquire), N);
}

} // namespace

TEST(Nv12SurfacePoolOwnershipTest, EightSurfaceCapacityDoesNotRecycleLeasedSlots) {
    ExercisePoolOwnership<8>();
}

TEST(Nv12SurfacePoolOwnershipTest, TwelveSurfaceCapacityDoesNotRecycleLeasedSlots) {
    ExercisePoolOwnership<12>();
}

TEST(Nv12SurfacePoolOwnershipTest, EighteenSurfaceCapacityDoesNotRecycleLeasedSlots) {
    ExercisePoolOwnership<18>();
}

TEST(Nv12SurfacePoolOwnershipTest, ExhaustionDoesNotCreateOrLeakLease) {
    auto telemetry = std::make_shared<sr::Nv12SurfacePoolTelemetry>();
    telemetry->capacity.store(1, std::memory_order_release);
    auto slot = std::make_shared<sr::TextureSurfaceSlot>(telemetry);
    ASSERT_TRUE(slot->try_acquire());
    EXPECT_FALSE(slot->try_acquire()); // models exhaustion; no slot is recycled
    EXPECT_EQ(telemetry->leased.load(std::memory_order_acquire), 1u);
    slot->release();
    EXPECT_EQ(telemetry->leased.load(std::memory_order_acquire), 0u);
    EXPECT_TRUE(slot->try_acquire()); // reuse is safe only after the prior lease releases
    slot->release();
}

TEST(Nv12SurfacePoolOwnershipTest, LeaseRecordAllocationFailureReleasesReservedSlot) {
    auto telemetry = std::make_shared<sr::Nv12SurfacePoolTelemetry>();
    telemetry->capacity.store(1, std::memory_order_release);
    auto slot = std::make_shared<sr::TextureSurfaceSlot>(telemetry);
    ASSERT_TRUE(slot->try_acquire());
    EXPECT_EQ(telemetry->leased.load(std::memory_order_acquire), 1u);

    auto failed = sr::try_make_texture_surface_lease(slot,
        [](const std::shared_ptr<sr::TextureSurfaceSlot>&)
            -> std::shared_ptr<sr::TextureSurfaceLease> { throw std::bad_alloc(); });
    EXPECT_EQ(failed, nullptr);
    EXPECT_TRUE(slot->available.load(std::memory_order_acquire));
    EXPECT_EQ(telemetry->leased.load(std::memory_order_acquire), 0u);
    EXPECT_TRUE(slot->try_acquire());
    slot->release();
}

