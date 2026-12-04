#include "encoder/power_state_monitor.h"

#include <powersetting.h>
#include <powrprof.h>
#include <objbase.h>

#include <algorithm>
#include <cstring>
#include <iterator>

namespace sr {
namespace {
constexpr wchar_t kPowerWindowClass[] = L"ScreenRecorderPowerStateWindow";

int64_t qpc_now() {
    LARGE_INTEGER now{};
    return QueryPerformanceCounter(&now) ? now.QuadPart : 0;
}

PowerApiSample sample_power_apis() {
    PowerApiSample sample{};
    sample.status_call_succeeded = GetSystemPowerStatus(&sample.status) != FALSE;
    if (!sample.status_call_succeeded) sample.status_error = GetLastError();

    GUID* scheme = nullptr;
    const DWORD result = PowerGetActiveScheme(nullptr, &scheme);
    if (result == ERROR_SUCCESS && scheme) {
        wchar_t text[64]{};
        if (StringFromGUID2(*scheme, text, static_cast<int>(std::size(text))) > 0) {
            sample.scheme_guid = text;
            sample.scheme_call_succeeded = true;
        } else {
            sample.scheme_error = ERROR_INVALID_DATA;
        }
        LocalFree(scheme);
    } else {
        sample.scheme_error = result == ERROR_SUCCESS ? ERROR_INVALID_DATA : result;
    }
    return sample;
}

} // namespace

void PowerStateModel::apply_notification(PowerStateSnapshot& snapshot,
                                         PowerNotificationKind kind,
                                         uint32_t value,
                                         int64_t qpc) {
    bool valid = false;
    bool duplicate = false;
    const bool stale = qpc > 0 && snapshot.observed_qpc > 0 &&
        qpc <= snapshot.observed_qpc;
    switch (kind) {
        case PowerNotificationKind::PowerSource:
            if (value <= 2) {
                const auto next = value == 0 ? PowerSource::Ac
                    : value == 1 ? PowerSource::Battery : PowerSource::UpsShortTerm;
                duplicate = snapshot.source == next;
                if (!stale) snapshot.source = next;
                valid = true;
            }
            break;
        case PowerNotificationKind::EnergySaver:
            if (value <= 1) {
                const auto next = value ? EnergySaverState::On : EnergySaverState::Off;
                duplicate = snapshot.energy_saver == next;
                if (!stale) snapshot.energy_saver = next;
                valid = true;
            }
            break;
        case PowerNotificationKind::PowerScheme:
            // Scheme notifications carry a GUID, so only their arrival is
            // represented here; the worker retrieves the authoritative value.
            valid = true;
            break;
        case PowerNotificationKind::SuspendResume:
            valid = true;
            break;
        case PowerNotificationKind::None:
            break;
    }
    if (!valid) return;
    ++snapshot.notification_count;
    if (duplicate) ++snapshot.duplicate_notification_count;
    if (stale) ++snapshot.stale_notification_count;
    if (qpc >= snapshot.notification_qpc) {
        snapshot.notification_qpc = qpc;
        snapshot.last_notification = kind;
    }
    if (!stale) snapshot.provenance = PowerObservationProvenance::Notification;
    ++snapshot.version;
}

void PowerStateModel::apply_sample(PowerStateSnapshot& snapshot,
                                   const PowerApiSample& sample,
                                   PowerObservationProvenance reason,
                                   int64_t qpc) {
    snapshot.observed_qpc = qpc;
    snapshot.last_reconciliation_qpc = qpc;
    snapshot.provenance = sample.status_call_succeeded
        ? reason : PowerObservationProvenance::ApiFailure;
    snapshot.reconciliation_provenance = reason;
    snapshot.api_sample_valid = sample.status_call_succeeded;
    snapshot.api_error = sample.status_call_succeeded ? ERROR_SUCCESS
        : (sample.status_error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : sample.status_error);

    if (sample.status_call_succeeded) {
        switch (sample.status.ACLineStatus) {
            // GetSystemPowerStatus cannot distinguish an active UPS from an
            // ordinary battery. Keep the more specific source event until a
            // later AC/unknown result or a new source notification.
            case 0:
                if (snapshot.source != PowerSource::UpsShortTerm)
                    snapshot.source = PowerSource::Battery;
                break;
            case 1: snapshot.source = PowerSource::Ac; break;
            default: snapshot.source = PowerSource::Unknown; break;
        }
        snapshot.energy_saver = sample.status.SystemStatusFlag == 1
            ? EnergySaverState::On : EnergySaverState::Off;
        snapshot.battery_available = sample.status.BatteryFlag != 128 &&
            sample.status.BatteryFlag != 255;
        snapshot.battery_percent_available = sample.status.BatteryLifePercent != 255;
        if (snapshot.battery_percent_available)
            snapshot.battery_percent = sample.status.BatteryLifePercent;
        snapshot.last_valid_observation_qpc = qpc;
    } else if (snapshot.last_valid_observation_qpc == 0) {
        // A failed first read remains explicitly unknown. Later failures keep
        // the last valid values but expose the current error and stale time.
        snapshot.source = PowerSource::Unknown;
        snapshot.energy_saver = EnergySaverState::Unavailable;
        snapshot.battery_available = false;
        snapshot.battery_percent_available = false;
    }

    snapshot.scheme_available = sample.scheme_call_succeeded;
    snapshot.scheme_error = sample.scheme_call_succeeded ? ERROR_SUCCESS
        : (sample.scheme_error == ERROR_SUCCESS ? ERROR_GEN_FAILURE : sample.scheme_error);
    snapshot.active_scheme_guid = sample.scheme_call_succeeded ? sample.scheme_guid : L"";
    if ((reason == PowerObservationProvenance::Notification ||
         reason == PowerObservationProvenance::SystemResume) &&
        snapshot.notification_qpc > 0 && qpc >= snapshot.notification_qpc) {
        snapshot.notification_to_observation_qpc = qpc - snapshot.notification_qpc;
    }
    ++snapshot.version;
}

void PowerStateModel::apply_observation_timing(PowerStateSnapshot& transition,
                                               const PowerStateSnapshot& observation) {
    transition.observed_qpc = observation.observed_qpc;
    transition.last_valid_observation_qpc = observation.last_valid_observation_qpc;
    transition.last_reconciliation_qpc = observation.last_reconciliation_qpc;
    transition.reconciliation_provenance = observation.reconciliation_provenance;
    transition.api_sample_valid = observation.api_sample_valid;
    transition.api_error = observation.api_error;
    transition.battery_available = observation.battery_available;
    transition.battery_percent_available = observation.battery_percent_available;
    transition.battery_percent = observation.battery_percent;
    transition.scheme_available = observation.scheme_available;
    transition.scheme_error = observation.scheme_error;
    transition.active_scheme_guid = observation.active_scheme_guid;
    transition.notification_to_observation_qpc =
        transition.notification_qpc > 0 &&
        observation.observed_qpc >= transition.notification_qpc
            ? observation.observed_qpc - transition.notification_qpc : -1;
}

const wchar_t* power_source_name(PowerSource source) {
    switch (source) {
        case PowerSource::Ac: return L"AC";
        case PowerSource::Battery: return L"Battery";
        case PowerSource::UpsShortTerm: return L"UPSShortTerm";
        default: return L"Unknown";
    }
}

const wchar_t* energy_saver_name(EnergySaverState state) {
    switch (state) {
        case EnergySaverState::On: return L"On";
        case EnergySaverState::Off: return L"Off";
        default: return L"Unavailable";
    }
}

const wchar_t* power_provenance_name(PowerObservationProvenance provenance) {
    switch (provenance) {
        case PowerObservationProvenance::Startup: return L"Startup";
        case PowerObservationProvenance::Notification: return L"Notification";
        case PowerObservationProvenance::Reconciliation: return L"Reconciliation";
        case PowerObservationProvenance::SystemResume: return L"SystemResume";
        case PowerObservationProvenance::ApiFailure: return L"ApiFailure";
        default: return L"NeverObserved";
    }
}

std::wstring format_power_state_snapshot(const PowerStateSnapshot& s) {
    return L"source=" + std::wstring(power_source_name(s.source)) +
        L" energy_saver=" + energy_saver_name(s.energy_saver) +
        L" battery_available=" + std::to_wstring(s.battery_available ? 1 : 0) +
        L" battery_percent=" + (s.battery_percent_available ? std::to_wstring(s.battery_percent) : L"unavailable") +
        L" api_sample_valid=" + std::to_wstring(s.api_sample_valid ? 1 : 0) +
        L" api_error=" + std::to_wstring(s.api_error) +
        L" last_valid_qpc=" + std::to_wstring(s.last_valid_observation_qpc) +
        L" observed_qpc=" + std::to_wstring(s.observed_qpc) +
        L" last_reconciliation_qpc=" + std::to_wstring(s.last_reconciliation_qpc) +
        L" provenance=" + power_provenance_name(s.provenance) +
        L" reconciliation_provenance=" + power_provenance_name(s.reconciliation_provenance) +
        L" notification=" + std::to_wstring(static_cast<unsigned>(s.last_notification)) +
        L" notification_qpc=" + std::to_wstring(s.notification_qpc) +
        L" notification_observation_delta_qpc=" + std::to_wstring(s.notification_to_observation_qpc) +
        L" scheme=" + (s.scheme_available ? s.active_scheme_guid : L"unavailable") +
        L" scheme_error=" + std::to_wstring(s.scheme_error) +
        L" source_notify_registered=" + std::to_wstring(s.source_notification_registered ? 1 : 0) +
        L" source_notify_error=" + std::to_wstring(s.source_notification_error) +
        L" saver_notify_registered=" + std::to_wstring(s.saver_notification_registered ? 1 : 0) +
        L" saver_notify_error=" + std::to_wstring(s.saver_notification_error) +
        L" scheme_notify_registered=" + std::to_wstring(s.scheme_notification_registered ? 1 : 0) +
        L" scheme_notify_error=" + std::to_wstring(s.scheme_notification_error) +
        L" suspend_resume_notify_registered=" + std::to_wstring(s.suspend_resume_notification_registered ? 1 : 0) +
        L" suspend_resume_notify_error=" + std::to_wstring(s.suspend_resume_notification_error) +
        L" notification_count=" + std::to_wstring(s.notification_count) +
        L" duplicate_notifications=" + std::to_wstring(s.duplicate_notification_count) +
        L" stale_notifications=" + std::to_wstring(s.stale_notification_count) +
        L" notification_queue_dropped=" + std::to_wstring(s.notification_queue_dropped_count) +
        L" transition_history_dropped=" + std::to_wstring(s.transition_history_dropped_count);
}

PowerStateMonitor::~PowerStateMonitor() { stop(); }

bool PowerStateMonitor::start(ChangedCallback callback) {
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        changed_callback_ = std::move(callback);
    }
    if (thread_.joinable()) return true;
    stop_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop_event_) return false;
    {
        std::lock_guard<std::mutex> lock(ready_mutex_);
        ready_ = false;
    }
    try {
        thread_ = std::thread(&PowerStateMonitor::run, this);
    } catch (...) {
        CloseHandle(stop_event_);
        stop_event_ = nullptr;
        observer_running_.store(false, std::memory_order_release);
        return false;
    }
    std::unique_lock<std::mutex> lock(ready_mutex_);
    ready_cv_.wait(lock, [this] { return ready_; });
    return true; // Notifications may be unavailable; reconciliation remains active.
}

void PowerStateMonitor::stop() {
    if (stop_event_) SetEvent(stop_event_);
    if (thread_.joinable()) thread_.join();
    observer_running_.store(false, std::memory_order_release);
    if (stop_event_) CloseHandle(stop_event_);
    stop_event_ = nullptr;
}

PowerStateSnapshot PowerStateMonitor::snapshot() const {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    return snapshot_;
}

PowerStateChangeBatch PowerStateMonitor::take_changes() {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    PowerStateChangeBatch result;
    result.current = snapshot_;
    result.transitions.reserve(transition_snapshots_.size());
    while (!transition_snapshots_.empty()) {
        result.transitions.push_back(std::move(transition_snapshots_.front()));
        transition_snapshots_.pop_front();
    }
    return result;
}

std::vector<PowerStateSnapshot> PowerStateMonitor::take_transition_snapshots() {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    std::vector<PowerStateSnapshot> result;
    result.reserve(transition_snapshots_.size());
    while (!transition_snapshots_.empty()) {
        result.push_back(std::move(transition_snapshots_.front()));
        transition_snapshots_.pop_front();
    }
    return result;
}

PowerStateSnapshot PowerStateMonitor::reconcile_now(PowerObservationProvenance reason) {
    return reconcile(reason);
}

PowerApiSample PowerStateMonitor::sample_system() const { return sample_power_apis(); }

PowerStateSnapshot PowerStateMonitor::reconcile(PowerObservationProvenance reason) {
    auto sample = sample_system();
    auto qpc = qpc_now();
    PowerStateSnapshot result;
    {
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        const auto previous = snapshot_;
        PowerStateModel::apply_sample(snapshot_, sample, reason, qpc);
        remember_transition_locked(previous);
        result = snapshot_;
    }
    LARGE_INTEGER frequency{};
    if (QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0) {
        const int64_t interval = frequency.QuadPart * static_cast<int64_t>(kReconciliationIntervalMs) / 1000;
        fallback_due_qpc_.store(qpc + interval, std::memory_order_release);
    }
    publish_change(result.version);
    return result;
}

void PowerStateMonitor::publish_change(uint64_t generation) {
    auto published = published_generation_.load(std::memory_order_relaxed);
    while (published < generation &&
           !published_generation_.compare_exchange_weak(
               published, generation, std::memory_order_release,
               std::memory_order_relaxed)) {}
    ChangedCallback callback;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        callback = changed_callback_;
    }
    if (callback) callback();
}

bool PowerStateMonitor::poll_fallback_if_due() {
    if (observer_running_.load(std::memory_order_acquire)) return false;
    LARGE_INTEGER now{};
    LARGE_INTEGER frequency{};
    if (!QueryPerformanceCounter(&now) || !QueryPerformanceFrequency(&frequency) ||
        frequency.QuadPart <= 0) return false;
    const int64_t interval = frequency.QuadPart * static_cast<int64_t>(kReconciliationIntervalMs) / 1000;
    int64_t due = fallback_due_qpc_.load(std::memory_order_acquire);
    if (due == 0) {
        (void)fallback_due_qpc_.compare_exchange_strong(
            due, now.QuadPart + interval, std::memory_order_acq_rel);
        return false;
    }
    if (now.QuadPart < due) return false;
    const int64_t next_due = now.QuadPart + interval;
    if (!fallback_due_qpc_.compare_exchange_strong(
            due, next_due, std::memory_order_acq_rel, std::memory_order_acquire)) return false;
    (void)reconcile(PowerObservationProvenance::Reconciliation);
    return true;
}

void PowerStateMonitor::set_registration_state(PowerNotificationKind kind,
                                                HPOWERNOTIFY handle,
                                                DWORD error) {
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    if (kind == PowerNotificationKind::PowerSource) {
        snapshot_.source_notification_registered = handle != nullptr;
        snapshot_.source_notification_error = handle ? ERROR_SUCCESS : error;
    } else if (kind == PowerNotificationKind::EnergySaver) {
        snapshot_.saver_notification_registered = handle != nullptr;
        snapshot_.saver_notification_error = handle ? ERROR_SUCCESS : error;
    } else if (kind == PowerNotificationKind::PowerScheme) {
        snapshot_.scheme_notification_registered = handle != nullptr;
        snapshot_.scheme_notification_error = handle ? ERROR_SUCCESS : error;
    } else if (kind == PowerNotificationKind::SuspendResume) {
        snapshot_.suspend_resume_notification_registered = handle != nullptr;
        snapshot_.suspend_resume_notification_error = handle ? ERROR_SUCCESS : error;
    }
}

bool PowerStateMonitor::remember_transition_locked(const PowerStateSnapshot& previous) {
    const bool changed = previous.source != snapshot_.source ||
        previous.energy_saver != snapshot_.energy_saver ||
        previous.active_scheme_guid != snapshot_.active_scheme_guid ||
        previous.api_sample_valid != snapshot_.api_sample_valid ||
        previous.api_error != snapshot_.api_error;
    if (!changed) return false;
    if (transition_snapshots_.size() == 32) {
        transition_snapshots_.pop_front();
        ++snapshot_.transition_history_dropped_count;
    }
    transition_snapshots_.push_back(snapshot_);
    return true;
}

void PowerStateMonitor::dispatch_pending_notification() {
    std::array<PendingNotification, kPendingNotificationCapacity> pending{};
    size_t pending_count = 0;
    uint64_t pending_dropped = 0;
    PowerObservationProvenance reason;
    {
        std::lock_guard<std::mutex> lock(pending_mutex_);
        pending_count = pending_notification_count_;
        for (size_t i = 0; i < pending_count; ++i) {
            pending[i] = pending_notifications_[pending_notification_head_];
            pending_notifications_[pending_notification_head_] = {};
            pending_notification_head_ = (pending_notification_head_ + 1) % kPendingNotificationCapacity;
        }
        pending_notification_count_ = 0;
        pending_dropped = pending_notification_dropped_count_;
        pending_notification_dropped_count_ = 0;
        reason = pending_reason_;
        pending_reason_ = PowerObservationProvenance::Reconciliation;
    }
    const auto sample = sample_system();
    const auto observed = qpc_now();
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        PowerStateSnapshot notification_metadata = snapshot_;
        size_t notification_transition_count = 0;
        bool sample_transition_recorded = false;
        if (pending_dropped == 0) {
            // Apply queued event payloads in their arrival order first. The
            // API sample below is newer and wins for values it can observe.
            for (size_t i = 0; i < pending_count; ++i) {
                if (!pending[i].valid) continue;
                const auto before_notification = snapshot_;
                PowerStateModel::apply_notification(snapshot_, pending[i].kind,
                    pending[i].value, pending[i].qpc);
                if (remember_transition_locked(before_notification))
                    ++notification_transition_count;
            }
        } else {
            // We lost part of the event sequence. Keep the API sample as the
            // sole authority for state, and retain only notification metadata.
            for (size_t i = 0; i < pending_count; ++i) {
                if (pending[i].valid)
                    PowerStateModel::apply_notification(notification_metadata,
                        pending[i].kind, pending[i].value, pending[i].qpc);
            }
            snapshot_.notification_count = notification_metadata.notification_count;
            snapshot_.duplicate_notification_count = notification_metadata.duplicate_notification_count;
            snapshot_.stale_notification_count = notification_metadata.stale_notification_count;
            snapshot_.notification_qpc = notification_metadata.notification_qpc;
            snapshot_.last_notification = notification_metadata.last_notification;
        }
        snapshot_.notification_queue_dropped_count += pending_dropped;
        const auto before_sample = snapshot_;
        const auto prior_notification_latency = snapshot_.notification_to_observation_qpc;
        PowerStateModel::apply_sample(snapshot_, sample, reason, observed);
        if (pending_dropped > 0)
            snapshot_.notification_to_observation_qpc = prior_notification_latency;
        sample_transition_recorded = remember_transition_locked(before_sample);
        if (pending_dropped == 0 && notification_transition_count > 0) {
            auto it = transition_snapshots_.end();
            if (sample_transition_recorded) --it;
            while (notification_transition_count > 0 && it != transition_snapshots_.begin()) {
                --it;
                PowerStateModel::apply_observation_timing(*it, snapshot_);
                --notification_transition_count;
            }
        }
        generation = snapshot_.version;
    }
    publish_change(generation);
}

LRESULT CALLBACK PowerStateMonitor::window_proc(HWND hwnd, UINT message,
                                                WPARAM wparam, LPARAM lparam) {
    PowerStateMonitor* self = reinterpret_cast<PowerStateMonitor*>(
        GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (message == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lparam);
        self = static_cast<PowerStateMonitor*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    }
    if (!self) return DefWindowProcW(hwnd, message, wparam, lparam);

    if (message == WM_POWERBROADCAST) {
        if (wparam == PBT_POWERSETTINGCHANGE && lparam) {
            const auto* setting = reinterpret_cast<const POWERBROADCAST_SETTING*>(lparam);
            if (setting->DataLength >= sizeof(DWORD)) {
                uint32_t value = 0;
                memcpy(&value, setting->Data, sizeof(value));
                PowerNotificationKind kind = PowerNotificationKind::None;
                if (IsEqualGUID(setting->PowerSetting, GUID_ACDC_POWER_SOURCE))
                    kind = PowerNotificationKind::PowerSource;
                else if (IsEqualGUID(setting->PowerSetting, GUID_POWER_SAVING_STATUS))
                    kind = PowerNotificationKind::EnergySaver;
                else if (IsEqualGUID(setting->PowerSetting, GUID_ACTIVE_POWERSCHEME))
                    kind = PowerNotificationKind::PowerScheme;
                if (kind != PowerNotificationKind::None) {
                    std::lock_guard<std::mutex> lock(self->pending_mutex_);
                    if (self->pending_notification_count_ == kPendingNotificationCapacity) {
                        ++self->pending_notification_dropped_count_;
                    } else {
                        const size_t tail = (self->pending_notification_head_ +
                            self->pending_notification_count_) % kPendingNotificationCapacity;
                        self->pending_notifications_[tail] = {kind, value, qpc_now(), true};
                        ++self->pending_notification_count_;
                    }
                    self->pending_reason_ = PowerObservationProvenance::Notification;
                    self->reconcile_requested_.store(true, std::memory_order_release);
                }
            }
            return TRUE;
        }
        if (wparam == PBT_APMRESUMEAUTOMATIC || wparam == PBT_APMRESUMESUSPEND ||
            wparam == PBT_APMRESUMECRITICAL || wparam == PBT_APMPOWERSTATUSCHANGE) {
            std::lock_guard<std::mutex> lock(self->pending_mutex_);
            if (self->pending_notification_count_ == kPendingNotificationCapacity) {
                ++self->pending_notification_dropped_count_;
            } else {
                const size_t tail = (self->pending_notification_head_ +
                    self->pending_notification_count_) % kPendingNotificationCapacity;
                self->pending_notifications_[tail] = {
                    PowerNotificationKind::SuspendResume,
                    static_cast<uint32_t>(wparam), qpc_now(), true};
                ++self->pending_notification_count_;
            }
            self->pending_reason_ = (wparam == PBT_APMRESUMEAUTOMATIC ||
                wparam == PBT_APMRESUMESUSPEND || wparam == PBT_APMRESUMECRITICAL)
                ? PowerObservationProvenance::SystemResume
                : PowerObservationProvenance::Reconciliation;
            self->reconcile_requested_.store(true, std::memory_order_release);
            return TRUE;
        }
    }
    if (message == WM_NCDESTROY) SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

void PowerStateMonitor::run() {
    thread_id_ = GetCurrentThreadId();
    observer_running_.store(true, std::memory_order_release);
    WNDCLASSW klass{};
    klass.lpfnWndProc = &PowerStateMonitor::window_proc;
    klass.hInstance = GetModuleHandleW(nullptr);
    klass.lpszClassName = kPowerWindowClass;
    if (!RegisterClassW(&klass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        {
            std::lock_guard<std::mutex> lock(ready_mutex_);
            ready_ = true;
        }
        ready_cv_.notify_all();
        (void)reconcile(PowerObservationProvenance::Startup);
        while (stop_event_ && WaitForSingleObject(
                   stop_event_, kReconciliationIntervalMs) == WAIT_TIMEOUT) {
            (void)reconcile(PowerObservationProvenance::Reconciliation);
        }
        observer_running_.store(false, std::memory_order_release);
        return;
    }

    window_ = CreateWindowExW(0, kPowerWindowClass, L"", 0, 0, 0, 0, 0,
        HWND_MESSAGE, nullptr, klass.hInstance, this);
    if (window_) {
        source_notification_ = RegisterPowerSettingNotification(
            window_, &GUID_ACDC_POWER_SOURCE, DEVICE_NOTIFY_WINDOW_HANDLE);
        set_registration_state(PowerNotificationKind::PowerSource, source_notification_,
            source_notification_ ? ERROR_SUCCESS : GetLastError());
        saver_notification_ = RegisterPowerSettingNotification(
            window_, &GUID_POWER_SAVING_STATUS, DEVICE_NOTIFY_WINDOW_HANDLE);
        set_registration_state(PowerNotificationKind::EnergySaver, saver_notification_,
            saver_notification_ ? ERROR_SUCCESS : GetLastError());
        scheme_notification_ = RegisterPowerSettingNotification(
            window_, &GUID_ACTIVE_POWERSCHEME, DEVICE_NOTIFY_WINDOW_HANDLE);
        set_registration_state(PowerNotificationKind::PowerScheme, scheme_notification_,
            scheme_notification_ ? ERROR_SUCCESS : GetLastError());
        suspend_resume_notification_ = RegisterSuspendResumeNotification(
            static_cast<HANDLE>(window_), DEVICE_NOTIFY_WINDOW_HANDLE);
        set_registration_state(PowerNotificationKind::SuspendResume,
            suspend_resume_notification_, suspend_resume_notification_ ? ERROR_SUCCESS : GetLastError());
    } else {
        const DWORD error = GetLastError();
        set_registration_state(PowerNotificationKind::PowerSource, nullptr, error);
        set_registration_state(PowerNotificationKind::EnergySaver, nullptr, error);
        set_registration_state(PowerNotificationKind::PowerScheme, nullptr, error);
        set_registration_state(PowerNotificationKind::SuspendResume, nullptr, error);
    }
    (void)reconcile(PowerObservationProvenance::Startup);
    {
        std::lock_guard<std::mutex> lock(ready_mutex_);
        ready_ = true;
    }
    ready_cv_.notify_all();

    while (stop_event_) {
        const DWORD wait = MsgWaitForMultipleObjectsEx(1, &stop_event_,
            kReconciliationIntervalMs, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (wait == WAIT_OBJECT_0) break;
        if (wait == WAIT_OBJECT_0 + 1) {
            MSG message{};
            while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE)) {
                if (message.message == WM_QUIT) goto done;
                TranslateMessage(&message);
                DispatchMessageW(&message);
            }
            if (reconcile_requested_.exchange(false, std::memory_order_acq_rel))
                dispatch_pending_notification();
        } else if (wait == WAIT_TIMEOUT) {
            (void)reconcile(PowerObservationProvenance::Reconciliation);
        } else {
            break;
        }
    }

done:
    if (suspend_resume_notification_)
        UnregisterSuspendResumeNotification(suspend_resume_notification_);
    suspend_resume_notification_ = nullptr;
    if (source_notification_) UnregisterPowerSettingNotification(source_notification_);
    if (saver_notification_) UnregisterPowerSettingNotification(saver_notification_);
    if (scheme_notification_) UnregisterPowerSettingNotification(scheme_notification_);
    source_notification_ = saver_notification_ = scheme_notification_ = nullptr;
    if (window_) DestroyWindow(window_);
    window_ = nullptr;
    observer_running_.store(false, std::memory_order_release);
}

} // namespace sr
