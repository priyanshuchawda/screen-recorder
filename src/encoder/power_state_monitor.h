#pragma once

#include <windows.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <array>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sr {

enum class PowerSource : uint8_t { Unknown, Ac, Battery, UpsShortTerm };
enum class EnergySaverState : uint8_t { Unavailable, Off, On };
enum class PowerObservationProvenance : uint8_t {
    NeverObserved, Startup, Notification, Reconciliation, SystemResume, ApiFailure
};
enum class PowerNotificationKind : uint8_t {
    None, PowerSource, EnergySaver, PowerScheme, SuspendResume
};

struct PowerStateSnapshot {
    PowerSource source = PowerSource::Unknown;
    EnergySaverState energy_saver = EnergySaverState::Unavailable;
    PowerObservationProvenance provenance = PowerObservationProvenance::NeverObserved;
    PowerObservationProvenance reconciliation_provenance = PowerObservationProvenance::NeverObserved;
    PowerNotificationKind last_notification = PowerNotificationKind::None;
    bool api_sample_valid = false;
    bool battery_available = false;
    bool battery_percent_available = false;
    uint8_t battery_percent = 0;
    int64_t observed_qpc = 0;
    int64_t last_valid_observation_qpc = 0;
    int64_t last_reconciliation_qpc = 0;
    int64_t notification_qpc = 0;
    int64_t notification_to_observation_qpc = -1;
    uint64_t version = 0;
    uint64_t notification_count = 0;
    uint64_t duplicate_notification_count = 0;
    uint64_t stale_notification_count = 0;
    uint64_t notification_queue_dropped_count = 0;
    uint64_t transition_history_dropped_count = 0;
    uint32_t api_error = ERROR_SUCCESS;
    uint32_t scheme_error = ERROR_SUCCESS;
    bool scheme_available = false;
    std::wstring active_scheme_guid;
    bool source_notification_registered = false;
    bool saver_notification_registered = false;
    bool scheme_notification_registered = false;
    bool suspend_resume_notification_registered = false;
    uint32_t source_notification_error = ERROR_SUCCESS;
    uint32_t saver_notification_error = ERROR_SUCCESS;
    uint32_t scheme_notification_error = ERROR_SUCCESS;
    uint32_t suspend_resume_notification_error = ERROR_SUCCESS;
};

struct PowerStateChangeBatch {
    PowerStateSnapshot current;
    std::vector<PowerStateSnapshot> transitions;
};

struct PowerApiSample {
    bool status_call_succeeded = false;
    SYSTEM_POWER_STATUS status{};
    uint32_t status_error = ERROR_SUCCESS;
    bool scheme_call_succeeded = false;
    std::wstring scheme_guid;
    uint32_t scheme_error = ERROR_SUCCESS;
};

// Pure snapshot reducer used by the Win32 observer and deterministic tests.
class PowerStateModel {
public:
    static void apply_notification(PowerStateSnapshot& snapshot,
                                   PowerNotificationKind kind,
                                   uint32_t value,
                                   int64_t qpc);
    static void apply_sample(PowerStateSnapshot& snapshot,
                             const PowerApiSample& sample,
                             PowerObservationProvenance reason,
                             int64_t qpc);
    static void apply_observation_timing(PowerStateSnapshot& transition,
                                         const PowerStateSnapshot& observation);
};

const wchar_t* power_source_name(PowerSource source);
const wchar_t* energy_saver_name(EnergySaverState state);
const wchar_t* power_provenance_name(PowerObservationProvenance provenance);
std::wstring format_power_state_snapshot(const PowerStateSnapshot& snapshot);

// Owns a message-only window for power notifications. Window callbacks only
// copy bounded notification data; API reconciliation runs after dispatch on
// the observer thread. A 60-second reconcile covers startup/resume/missed events.
class PowerStateMonitor {
public:
    using ChangedCallback = std::function<void()>;
    static constexpr DWORD kReconciliationIntervalMs = 60'000;

    PowerStateMonitor() = default;
    ~PowerStateMonitor();
    PowerStateMonitor(const PowerStateMonitor&) = delete;
    PowerStateMonitor& operator=(const PowerStateMonitor&) = delete;

    bool start(ChangedCallback callback = {});
    void stop();
    PowerStateSnapshot snapshot() const;
    uint64_t generation() const noexcept {
        return published_generation_.load(std::memory_order_acquire);
    }
    PowerStateChangeBatch take_changes();
    std::vector<PowerStateSnapshot> take_transition_snapshots();
    PowerStateSnapshot reconcile_now(PowerObservationProvenance reason);
    bool poll_fallback_if_due();
    bool observer_running() const noexcept {
        return observer_running_.load(std::memory_order_acquire);
    }

private:
    struct PendingNotification {
        PowerNotificationKind kind = PowerNotificationKind::None;
        uint32_t value = 0;
        int64_t qpc = 0;
        bool valid = false;
    };

    static LRESULT CALLBACK window_proc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam);
    void run();
    void dispatch_pending_notification();
    PowerApiSample sample_system() const;
    PowerStateSnapshot reconcile(PowerObservationProvenance reason);
    void publish_change(uint64_t generation);
    void set_registration_state(PowerNotificationKind kind, HPOWERNOTIFY handle, DWORD error);
    bool remember_transition_locked(const PowerStateSnapshot& previous);

    mutable std::mutex snapshot_mutex_;
    PowerStateSnapshot snapshot_{};
    mutable std::mutex callback_mutex_;
    ChangedCallback changed_callback_;
    std::mutex pending_mutex_;
    static constexpr size_t kPendingNotificationCapacity = 32;
    std::array<PendingNotification, kPendingNotificationCapacity> pending_notifications_{};
    size_t pending_notification_head_ = 0;
    size_t pending_notification_count_ = 0;
    uint64_t pending_notification_dropped_count_ = 0;
    PowerObservationProvenance pending_reason_ = PowerObservationProvenance::Reconciliation;
    std::atomic<bool> reconcile_requested_{ false };
    std::thread thread_;
    HANDLE stop_event_ = nullptr;
    DWORD thread_id_ = 0;
    HWND window_ = nullptr;
    HPOWERNOTIFY source_notification_ = nullptr;
    HPOWERNOTIFY saver_notification_ = nullptr;
    HPOWERNOTIFY scheme_notification_ = nullptr;
    std::mutex ready_mutex_;
    std::condition_variable ready_cv_;
    bool ready_ = false;
    std::deque<PowerStateSnapshot> transition_snapshots_;
    std::atomic<uint64_t> published_generation_{ 0 };
    std::atomic<bool> observer_running_{ false };
    std::atomic<int64_t> fallback_due_qpc_{ 0 };
    HPOWERNOTIFY suspend_resume_notification_ = nullptr;
};

} // namespace sr
