// test_session_machine.cpp — Unit tests for SessionMachine (T007)
// Covers all valid transitions and invalid transition rejections

#include <gtest/gtest.h>
#include <atomic>
#include <latch>
#include <thread>
#include "controller/session_machine.h"

using sr::SessionMachine;
using sr::SessionState;
using sr::SessionEvent;

class SessionMachineTest : public ::testing::Test {
protected:
    SessionMachine machine;
};

// T007: Valid transitions

TEST_F(SessionMachineTest, StartsInIdle) {
    EXPECT_EQ(machine.state(), SessionState::Idle);
    EXPECT_TRUE(machine.is_idle());
}

TEST_F(SessionMachineTest, IdleToRecording) {
    EXPECT_TRUE(machine.transition(SessionEvent::Start));
    EXPECT_EQ(machine.state(), SessionState::Recording);
}

TEST_F(SessionMachineTest, RecordingToPaused) {
    machine.transition(SessionEvent::Start);
    EXPECT_TRUE(machine.transition(SessionEvent::Pause));
    EXPECT_EQ(machine.state(), SessionState::Paused);
}

TEST_F(SessionMachineTest, ClockBoundaryActionRunsBeforeStateIsPublished) {
    ASSERT_TRUE(machine.transition(SessionEvent::Start));
    bool clock_is_paused = false;
    bool callback_saw_consistent_boundary = false;
    machine.set_callback([&](SessionState, SessionState new_state) {
        if (new_state == SessionState::Paused)
            callback_saw_consistent_boundary = clock_is_paused;
    });

    EXPECT_TRUE(machine.transition_with_action(SessionEvent::Pause, [&] {
        clock_is_paused = true;
        return true;
    }));
    EXPECT_TRUE(callback_saw_consistent_boundary);
    EXPECT_EQ(machine.state(), SessionState::Paused);
}

TEST_F(SessionMachineTest, FailedClockBoundaryActionRollsBackStateTransition) {
    ASSERT_TRUE(machine.transition(SessionEvent::Start));
    unsigned callbacks = 0;
    machine.set_callback([&](SessionState, SessionState) { ++callbacks; });

    EXPECT_FALSE(machine.transition_with_action(SessionEvent::Pause, [] { return false; }));
    EXPECT_EQ(machine.state(), SessionState::Recording);
    EXPECT_EQ(callbacks, 0u);
}

TEST_F(SessionMachineTest, StateActionRunsOnlyForExpectedState) {
    bool called = false;
    EXPECT_FALSE(machine.with_state_action(sr::SessionState::Paused, [&] {
        called = true;
        return true;
    }));
    EXPECT_FALSE(called);

    ASSERT_TRUE(machine.transition(sr::SessionEvent::Start));
    ASSERT_TRUE(machine.transition(sr::SessionEvent::Pause));
    EXPECT_TRUE(machine.with_state_action(sr::SessionState::Paused, [&] {
        called = true;
        return true;
    }));
    EXPECT_TRUE(called);
}

TEST_F(SessionMachineTest, PausedToRecording) {
    machine.transition(SessionEvent::Start);
    machine.transition(SessionEvent::Pause);
    EXPECT_TRUE(machine.transition(SessionEvent::Resume));
    EXPECT_EQ(machine.state(), SessionState::Recording);
}

TEST_F(SessionMachineTest, RecordingToStopping) {
    machine.transition(SessionEvent::Start);
    EXPECT_TRUE(machine.transition(SessionEvent::Stop));
    EXPECT_EQ(machine.state(), SessionState::Stopping);
}

TEST_F(SessionMachineTest, StopBetweenRegularFrameAdmissionAndSubmissionIsLinearized) {
    ASSERT_TRUE(machine.transition(SessionEvent::Start));

    std::latch admitted(1);
    std::latch allow_submission(1);
    std::atomic<bool> slot_admitted{ false };
    std::atomic<unsigned> submitted_slots{ 0 };

    std::thread controller([&]() {
        // This is the same gate used immediately before ordinary CFR
        // submission. The latch creates the stop/admission interleaving
        // deterministically without holding the machine mutex while blocked.
        const bool admitted_before_stop = machine.try_begin_regular_video_submission();
        slot_admitted.store(admitted_before_stop, std::memory_order_release);
        admitted.count_down();
        allow_submission.wait();
        if (admitted_before_stop) {
            submitted_slots.fetch_add(1, std::memory_order_relaxed);
        }
    });

    admitted.wait();
    const bool stop_transitioned = machine.transition(SessionEvent::Stop);
    allow_submission.count_down();
    controller.join();

    EXPECT_TRUE(stop_transitioned);
    EXPECT_TRUE(slot_admitted.load(std::memory_order_acquire));
    EXPECT_EQ(submitted_slots.load(std::memory_order_relaxed), 1u);
    EXPECT_FALSE(machine.try_begin_regular_video_submission());
}

TEST_F(SessionMachineTest, StopCannotPassAdaptiveSchedulingAdmissionInProgress) {
    ASSERT_TRUE(machine.transition(SessionEvent::Start));

    std::latch schedule_entered(1);
    std::latch allow_schedule_to_finish(1);
    std::latch stop_attempting(1);
    std::atomic<unsigned> order{ 0 };
    bool admitted = false;
    bool stopped = false;

    std::thread adaptive_controller([&] {
        admitted = machine.with_regular_video_admission([&] {
            schedule_entered.count_down();
            allow_schedule_to_finish.wait();
            order.store(1, std::memory_order_release);
        });
    });
    schedule_entered.wait();

    std::thread stopper([&] {
        stop_attempting.count_down();
        stopped = machine.transition(SessionEvent::Stop);
        order.store(2, std::memory_order_release);
    });
    stop_attempting.wait();
    allow_schedule_to_finish.count_down();
    adaptive_controller.join();
    stopper.join();

    EXPECT_TRUE(admitted);
    EXPECT_TRUE(stopped);
    EXPECT_EQ(order.load(std::memory_order_acquire), 2u);
    EXPECT_FALSE(machine.with_regular_video_admission([] {}));
}

TEST_F(SessionMachineTest, PausedToStopping) {
    machine.transition(SessionEvent::Start);
    machine.transition(SessionEvent::Pause);
    EXPECT_TRUE(machine.transition(SessionEvent::Stop));
    EXPECT_EQ(machine.state(), SessionState::Stopping);
}

TEST_F(SessionMachineTest, StoppingToIdle) {
    machine.transition(SessionEvent::Start);
    machine.transition(SessionEvent::Stop);
    EXPECT_TRUE(machine.transition(SessionEvent::Finalized));
    EXPECT_EQ(machine.state(), SessionState::Idle);
}

TEST_F(SessionMachineTest, FullCycle) {
    // Idle -> Recording -> Paused -> Recording -> Stopping -> Idle
    EXPECT_TRUE(machine.transition(SessionEvent::Start));
    EXPECT_TRUE(machine.transition(SessionEvent::Pause));
    EXPECT_TRUE(machine.transition(SessionEvent::Resume));
    EXPECT_TRUE(machine.transition(SessionEvent::Stop));
    EXPECT_TRUE(machine.transition(SessionEvent::Finalized));
    EXPECT_TRUE(machine.is_idle());
}

// T007: Invalid transitions (rejected)

TEST_F(SessionMachineTest, IdleCannotPause) {
    EXPECT_FALSE(machine.transition(SessionEvent::Pause));
    EXPECT_EQ(machine.state(), SessionState::Idle);
}

TEST_F(SessionMachineTest, IdleCannotStop) {
    EXPECT_FALSE(machine.transition(SessionEvent::Stop));
    EXPECT_EQ(machine.state(), SessionState::Idle);
}

TEST_F(SessionMachineTest, IdleCannotResume) {
    EXPECT_FALSE(machine.transition(SessionEvent::Resume));
    EXPECT_EQ(machine.state(), SessionState::Idle);
}

TEST_F(SessionMachineTest, IdleCannotFinalize) {
    EXPECT_FALSE(machine.transition(SessionEvent::Finalized));
    EXPECT_EQ(machine.state(), SessionState::Idle);
}

TEST_F(SessionMachineTest, RecordingCannotStart) {
    machine.transition(SessionEvent::Start);
    EXPECT_FALSE(machine.transition(SessionEvent::Start));
    EXPECT_EQ(machine.state(), SessionState::Recording);
}

TEST_F(SessionMachineTest, RecordingCannotResume) {
    machine.transition(SessionEvent::Start);
    EXPECT_FALSE(machine.transition(SessionEvent::Resume));
    EXPECT_EQ(machine.state(), SessionState::Recording);
}

TEST_F(SessionMachineTest, PausedCannotStart) {
    machine.transition(SessionEvent::Start);
    machine.transition(SessionEvent::Pause);
    EXPECT_FALSE(machine.transition(SessionEvent::Start));
    EXPECT_EQ(machine.state(), SessionState::Paused);
}

TEST_F(SessionMachineTest, PausedCannotPause) {
    machine.transition(SessionEvent::Start);
    machine.transition(SessionEvent::Pause);
    EXPECT_FALSE(machine.transition(SessionEvent::Pause));
    EXPECT_EQ(machine.state(), SessionState::Paused);
}

TEST_F(SessionMachineTest, StoppingCannotStart) {
    machine.transition(SessionEvent::Start);
    machine.transition(SessionEvent::Stop);
    EXPECT_FALSE(machine.transition(SessionEvent::Start));
    EXPECT_EQ(machine.state(), SessionState::Stopping);
}

TEST_F(SessionMachineTest, StoppingCannotStop) {
    machine.transition(SessionEvent::Start);
    machine.transition(SessionEvent::Stop);
    EXPECT_FALSE(machine.transition(SessionEvent::Stop));
    EXPECT_EQ(machine.state(), SessionState::Stopping);
}

// T007: State change callback

TEST_F(SessionMachineTest, CallbackFiredOnTransition) {
    SessionState captured_old = SessionState::Idle;
    SessionState captured_new = SessionState::Idle;
    int callback_count = 0;

    machine.set_callback([&](SessionState old_s, SessionState new_s) {
        captured_old = old_s;
        captured_new = new_s;
        callback_count++;
    });

    machine.transition(SessionEvent::Start);
    EXPECT_EQ(callback_count, 1);
    EXPECT_EQ(captured_old, SessionState::Idle);
    EXPECT_EQ(captured_new, SessionState::Recording);
}

TEST_F(SessionMachineTest, CallbackNotFiredOnInvalidTransition) {
    int callback_count = 0;
    machine.set_callback([&](SessionState, SessionState) {
        callback_count++;
    });

    machine.transition(SessionEvent::Stop); // Invalid from Idle
    EXPECT_EQ(callback_count, 0);
}
