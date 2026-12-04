#pragma once
// session_machine.h — State machine for recording session
// States: Idle -> Recording -> Paused -> Stopping -> Idle

#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>

namespace sr {

enum class SessionState : uint8_t {
    Idle,
    Recording,
    Paused,
    Stopping
};

inline const wchar_t* state_name(SessionState s) {
    switch (s) {
        case SessionState::Idle:      return L"Idle";
        case SessionState::Recording: return L"Recording";
        case SessionState::Paused:    return L"Paused";
        case SessionState::Stopping:  return L"Stopping";
        default:                      return L"Unknown";
    }
}

enum class SessionEvent : uint8_t {
    Start,
    Stop,
    Pause,
    Resume,
    Finalized  // Stopping -> Idle (after flush completes)
};

inline const wchar_t* event_name(SessionEvent e) {
    switch (e) {
        case SessionEvent::Start:     return L"Start";
        case SessionEvent::Stop:      return L"Stop";
        case SessionEvent::Pause:     return L"Pause";
        case SessionEvent::Resume:    return L"Resume";
        case SessionEvent::Finalized: return L"Finalized";
        default:                      return L"Unknown";
    }
}

class SessionMachine {
public:
    using StateChangeCallback = std::function<void(SessionState old_state, SessionState new_state)>;

    SessionMachine() : state_(SessionState::Idle) {}

    SessionState state() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_;
    }

    // Linearization point for an ordinary CFR video submission. A successful
    // admission belongs to the recording timeline even if Stop transitions
    // immediately afterward. The caller must release this method's lock
    // before conversion or encoder work; no lifecycle lock spans GPU/MFT calls.
    bool try_begin_regular_video_submission() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return state_ == SessionState::Recording;
    }

    // Run a short, policy-only scheduling decision while Stop/Pause/Resume
    // cannot cross its admission point. The callback must not block or call
    // encoder, GPU, writer, or other potentially slow pipeline operations.
    template <typename ScheduleWork>
    bool with_regular_video_admission(ScheduleWork&& schedule_work) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != SessionState::Recording) return false;
        std::forward<ScheduleWork>(schedule_work)();
        return true;
    }

    // Execute a short lifecycle request only while the expected state is
    // current. This lets asynchronous operations (such as waiting for encoder
    // capacity before Resume) be queued without racing Stop.
    template <typename StateAction>
    bool with_state_action(SessionState expected, StateAction&& action) const {
        std::lock_guard<std::mutex> lock(mutex_);
        if (state_ != expected) return false;
        return std::forward<StateAction>(action)();
    }

    // Attempt a state transition. Returns true if valid, false if rejected
    bool transition(SessionEvent event) {
        return transition_with_action(event, [] { return true; });
    }

    // Keep a media-clock boundary consistent with the state transition. The
    // short action runs under the state lock and must not call back into this
    // machine. State readers cannot observe the new state until it completes.
    template <typename BoundaryAction>
    bool transition_with_action(SessionEvent event, BoundaryAction&& boundary_action) {
        SessionState old_state = SessionState::Idle;
        SessionState new_state = SessionState::Idle;
        StateChangeCallback callback;

        {
            std::lock_guard<std::mutex> lock(mutex_);
            switch (state_) {
            case SessionState::Idle:
                if (event == SessionEvent::Start) {
                    new_state = SessionState::Recording;
                } else {
                    return false; // Invalid
                }
                break;

            case SessionState::Recording:
                if (event == SessionEvent::Stop) {
                    new_state = SessionState::Stopping;
                } else if (event == SessionEvent::Pause) {
                    new_state = SessionState::Paused;
                } else {
                    return false;
                }
                break;

            case SessionState::Paused:
                if (event == SessionEvent::Resume) {
                    new_state = SessionState::Recording;
                } else if (event == SessionEvent::Stop) {
                    new_state = SessionState::Stopping;
                } else {
                    return false;
                }
                break;

            case SessionState::Stopping:
                if (event == SessionEvent::Finalized) {
                    new_state = SessionState::Idle;
                } else {
                    return false;
                }
                break;

            default:
                return false;
            }

            old_state = state_;
            state_ = new_state;
            if (!std::forward<BoundaryAction>(boundary_action)()) {
                state_ = old_state;
                return false;
            }
            callback = on_state_change_;
        }

        if (callback) {
            callback(old_state, new_state);
        }
        return true;
    }

    void set_callback(StateChangeCallback cb) {
        std::lock_guard<std::mutex> lock(mutex_);
        on_state_change_ = std::move(cb);
    }

    bool is_idle()      const { return state() == SessionState::Idle; }
    bool is_recording() const { return state() == SessionState::Recording; }
    bool is_paused()    const { return state() == SessionState::Paused; }
    bool is_stopping()  const { return state() == SessionState::Stopping; }

private:
    mutable std::mutex   mutex_;
    SessionState        state_;
    StateChangeCallback on_state_change_;
};

} // namespace sr
