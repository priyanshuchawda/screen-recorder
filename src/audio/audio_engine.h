#pragma once
// audio_engine.h — WASAPI shared-mode event-driven audio capture
// T012: AudioEngine: captures PCM, pushes AudioPackets, supports silence injection
// T032: Integrates AudioResampler for native-rate → 48 kHz conversion;
//       IMMNotificationClient handles device invalidation/removal.
// Supports both Microphone (eCapture) and System/Loopback (eRender) capture modes.

#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <wrl/client.h>
#include <atomic>
#include <vector>
#include <thread>
#include <functional>
#include "utils/render_frame.h"
#include "utils/bounded_queue.h"
#include "audio/audio_resampler.h"
#include "audio/audio_path_trace.h"
#include "audio/audio_source_health.h"
#include "diagnostics/bounded_incident_history.h"
#include "diagnostics/incident_trace.h"

namespace sr {

class SyncManager;

using Microsoft::WRL::ComPtr;

inline bool is_terminal_audio_capture_hresult(HRESULT hr) noexcept {
    return hr == AUDCLNT_E_DEVICE_INVALIDATED ||
           hr == AUDCLNT_E_RESOURCES_INVALIDATED ||
           hr == AUDCLNT_E_SERVICE_NOT_RUNNING ||
           hr == AUDCLNT_E_OUT_OF_ORDER;
}

// Capture mode: microphone input or system/desktop loopback audio
enum class AudioCaptureMode {
    Microphone,  // eCapture — default input device (mic)
    Loopback     // eRender + AUDCLNT_STREAMFLAGS_LOOPBACK — system audio
};

// A bounded reserve absorbs transient writer stalls. With 10 ms WASAPI packets
// this holds roughly 20 seconds; other packet sizes change the duration.
using AudioQueue = BoundedQueue<AudioPacket, 2048>;

// Device-invalidation callback type — called when the audio device is removed
// or invalidated (e.g., USB mic unplugged). If set, engine signals the caller
// so recording can gracefully stop or switch to the next default device.
using AudioDeviceInvalidCallback = std::function<void()>;
using AudioCaptureFailureCallback = std::function<void()>;

// ─── IMMNotificationClient implementation ────────────────────────────────────
// Monitors audio endpoint changes and fires the invalidation callback.
// Ref-counted via atomic to satisfy COM requirements.
class AudioDeviceNotifier : public IMMNotificationClient {
public:
    void setup(std::wstring endpoint_id, AudioDeviceInvalidCallback cb) {
        endpoint_id_ = std::move(endpoint_id);
        callback_    = std::move(cb);
        fired_.store(false, std::memory_order_relaxed);
    }

    // IUnknown — lightweight ref counting (AudioEngine owns the lifetime)
    ULONG   STDMETHODCALLTYPE AddRef()  override { return ++ref_; }
    ULONG   STDMETHODCALLTYPE Release() override { return --ref_; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef(); return S_OK;
        }
        *ppv = nullptr; return E_NOINTERFACE;
    }

    // IMMNotificationClient
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR id, DWORD state) override {
        if (endpoint_id_ == id &&
            (state == DEVICE_STATE_DISABLED ||
             state == DEVICE_STATE_NOTPRESENT ||
             state == DEVICE_STATE_UNPLUGGED)) { fire(); }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR id) override {
        if (endpoint_id_ == id) fire(); return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override {
        // This client remains bound to the endpoint selected at initialization;
        // a default-device preference change alone does not invalidate it.
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    void fire() {
        bool expected = false;
        if (fired_.compare_exchange_strong(expected, true) && callback_) callback_();
    }
    std::wstring               endpoint_id_;
    AudioDeviceInvalidCallback callback_;
    std::atomic<ULONG>         ref_  { 1 };
    std::atomic<bool>          fired_{ false };
};

// ─── AudioEngine ─────────────────────────────────────────────────────────────
class AudioEngine {
public:
    struct RuntimeInfo {
        bool initialization_succeeded = false;
        bool mix_format_observed = false;
        bool stream_format_initialized = false;
        bool engine_period_range_available = false;
        bool current_engine_period_available = false;
        bool started = false;
        AudioCaptureWorkerState worker_state = AudioCaptureWorkerState::Stopped;
        int32_t terminal_error = 0;
        uint32_t native_rate_hz = 0;
        uint32_t channels = 0;
        uint32_t bits_per_sample = 0;
        bool is_float = false;
        uint32_t default_period_frames = 0;
        uint32_t fundamental_period_frames = 0;
        uint32_t minimum_period_frames = 0;
        uint32_t maximum_period_frames = 0;
        uint32_t current_period_frames = 0;
        uint32_t current_engine_rate_hz = 0;
        uint32_t current_engine_channels = 0;
        uint32_t buffer_frames = 0;
        uint64_t packets_observed = 0;
        uint64_t capture_packets = 0;
        uint64_t event_wait_timeouts = 0;
        uint64_t event_wait_errors = 0;
        uint64_t get_buffer_errors = 0;
        uint64_t release_buffer_errors = 0;
        uint32_t last_event_wait_error = 0;
        int32_t last_get_buffer_hresult = 0;
        int32_t last_release_buffer_hresult = 0;
        uint64_t started_at_tick_ms = 0;
        uint64_t last_packet_activity_tick_ms = 0;
        int64_t last_packet_arrival_qpc_ticks = 0;
        int64_t last_device_qpc_position_100ns = 0;
        uint64_t last_device_position = 0;
    };

    AudioEngine()  = default;
    ~AudioEngine() { stop(); }

    // Attach an output queue and configure the WASAPI capture device.
    // mode: Microphone (default) or Loopback (system audio capture)
    // Must be called before start().
    bool initialize(AudioQueue* queue, AudioCaptureMode mode = AudioCaptureMode::Microphone);

    // Start the capture thread
    bool start();

    // Signal stop and join the capture thread
    void stop();
    // Release all endpoint, client, event, notification and resampler state.
    void shutdown();

    // Toggle mute: when muted, zeroed PCM is pushed instead of real audio
    void set_muted(bool muted) { muted_.store(muted, std::memory_order_relaxed); }
    bool is_muted()    const   { return muted_.load(std::memory_order_relaxed); }

    // Register device-invalidation callback (T032).
    // Fired once if the active capture device is removed or invalidated.
    void set_device_invalid_callback(AudioDeviceInvalidCallback cb) {
        device_invalid_cb_ = std::move(cb);
    }
    void set_capture_failure_callback(AudioCaptureFailureCallback cb) {
        capture_failure_cb_ = std::move(cb);
    }

    // Audio format — always returns 48 kHz (resampled if device differs)
    uint32_t sample_rate()     const {
        return resampler_.is_passthrough() ? sample_rate_ : resampler_.output_rate();
    }
    uint16_t channels()        const { return channels_; }
    uint32_t bits_per_sample() const { return bits_per_sample_ == 32 ? 32u : 16u; }
    bool is_float() const { return is_float_; }
    uint32_t queue_drops() const { return queue_drops_.load(std::memory_order_relaxed); }
    uint32_t resampler_failures() const {
        return resampler_failures_.load(std::memory_order_relaxed);
    }
    uint64_t discontinuities() const { return discontinuities_.load(std::memory_order_relaxed); }
    uint64_t estimated_missing_duration_100ns() const {
        return estimated_missing_duration_100ns_.load(std::memory_order_relaxed);
    }

    // Native device rate (before resampling) — for diagnostics
    uint32_t native_sample_rate() const { return sample_rate_; }
    RuntimeInfo runtime_info() const {
        RuntimeInfo info = runtime_info_;
        info.initialization_succeeded = initialized_;
        info.started = started_.load(std::memory_order_acquire);
        info.worker_state = worker_state_.load(std::memory_order_acquire);
        info.terminal_error = terminal_error_.load(std::memory_order_relaxed);
        info.packets_observed = packets_observed_.load(std::memory_order_relaxed);
        info.capture_packets = capture_packets_.load(std::memory_order_relaxed);
        info.event_wait_timeouts = event_wait_timeouts_.load(std::memory_order_relaxed);
        info.event_wait_errors = event_wait_errors_.load(std::memory_order_relaxed);
        info.get_buffer_errors = get_buffer_errors_.load(std::memory_order_relaxed);
        info.release_buffer_errors = release_buffer_errors_.load(std::memory_order_relaxed);
        info.last_event_wait_error = last_event_wait_error_.load(std::memory_order_relaxed);
        info.last_get_buffer_hresult = last_get_buffer_hresult_.load(std::memory_order_relaxed);
        info.last_release_buffer_hresult = last_release_buffer_hresult_.load(std::memory_order_relaxed);
        info.started_at_tick_ms = started_at_tick_ms_.load(std::memory_order_relaxed);
        info.last_packet_activity_tick_ms = last_packet_activity_tick_ms_.load(std::memory_order_relaxed);
        info.last_packet_arrival_qpc_ticks = last_packet_arrival_qpc_ticks_.load(std::memory_order_relaxed);
        info.last_device_qpc_position_100ns = last_device_qpc_position_100ns_.load(std::memory_order_relaxed);
        info.last_device_position = last_device_position_.load(std::memory_order_relaxed);
        return info;
    }
    // Available only when SR_AUDIO_PATH_TRACE=1 was present before start().
    // Snapshot is synchronized with capture-thread appends and may be read
    // during failure teardown without racing the active producer.
    std::vector<AudioPathPacketTrace> audio_path_trace_snapshot() const;
    void freeze_audio_path_trace_on_incident() noexcept {
        if (audio_path_trace_enabled_) audio_path_trace_.freeze_first_incident();
    }
    bool audio_path_trace_enabled() const { return audio_path_trace_enabled_; }
    uint64_t audio_path_trace_dropped() const {
        return audio_path_trace_.overwritten();
    }
    uint64_t audio_path_trace_discarded_after_incident() const {
        return audio_path_trace_.discarded_after_incident();
    }
    using IncidentTraceSnapshot = BoundedIncidentHistory<AudioDiscontinuityEvent, 64>::Snapshot;
    IncidentTraceSnapshot incident_trace_snapshot() const noexcept {
        return incident_trace_.snapshot();
    }
    bool incident_trace_enabled() const noexcept { return incident_trace_.enabled(); }

    // Set QPC anchor for PTS calculation (call just before start())
    void set_sync_anchor_100ns(int64_t anchor) { pts_anchor_100ns_ = anchor; }
    void set_sync_manager(SyncManager* sync) { sync_manager_ = sync; }

private:
    bool initialize_impl();
    void capture_loop();

    ComPtr<IMMDeviceEnumerator>  enumerator_;
    ComPtr<IMMDevice>            device_;
    ComPtr<IAudioClient>         audio_client_;
    ComPtr<IAudioCaptureClient>  capture_client_;
    HANDLE                       event_handle_ = nullptr;

    AudioQueue* queue_          = nullptr;
    uint32_t    sample_rate_    = 48000;  // native device rate
    uint16_t    channels_       = 2;
    uint32_t    bits_per_sample_= 16;
    bool        is_float_       = false;
    uint32_t    block_align_    = 4;

    // T032: MF Resampler for native-rate → 48 kHz conversion
    AudioResampler             resampler_;

    // T032: device-invalidation notification
    AudioDeviceInvalidCallback device_invalid_cb_;
    AudioCaptureFailureCallback capture_failure_cb_;
    AudioDeviceNotifier        notifier_;
    bool                       notifier_registered_ = false;

    AudioCaptureMode           mode_ = AudioCaptureMode::Microphone;
    std::atomic<bool> running_{ false };
    bool              initialized_ = false;
    RuntimeInfo       runtime_info_{};
    std::atomic<bool> started_{ false };
    std::atomic<AudioCaptureWorkerState> worker_state_{ AudioCaptureWorkerState::Stopped };
    std::atomic<int32_t> terminal_error_{ 0 };
    std::atomic<bool> device_invalidated_{ false };
    std::atomic<uint64_t> packets_observed_{ 0 };
    std::atomic<uint64_t> capture_packets_{ 0 };
    std::atomic<uint64_t> event_wait_timeouts_{ 0 };
    std::atomic<uint64_t> event_wait_errors_{ 0 };
    std::atomic<uint64_t> get_buffer_errors_{ 0 };
    std::atomic<uint64_t> release_buffer_errors_{ 0 };
    std::atomic<uint32_t> last_event_wait_error_{ 0 };
    std::atomic<int32_t> last_get_buffer_hresult_{ 0 };
    std::atomic<int32_t> last_release_buffer_hresult_{ 0 };
    std::atomic<uint64_t> started_at_tick_ms_{ 0 };
    std::atomic<uint64_t> last_packet_activity_tick_ms_{ 0 };
    std::atomic<int64_t> last_packet_arrival_qpc_ticks_{ 0 };
    std::atomic<int64_t> last_device_qpc_position_100ns_{ 0 };
    std::atomic<uint64_t> last_device_position_{ 0 };
    std::atomic<bool> muted_  { false };
    std::atomic<uint32_t> queue_drops_{ 0 };
    std::atomic<uint32_t> resampler_failures_{ 0 };
    std::atomic<uint64_t> discontinuities_{ 0 };
    std::atomic<uint64_t> estimated_missing_duration_100ns_{ 0 };
    bool audio_path_trace_enabled_ = false;
    static constexpr size_t kAudioPathStartupTraceCapacity = 128;
    static constexpr size_t kAudioPathRollingTraceCapacity = 2048;
    AudioPathTraceBuffer audio_path_trace_;
    BoundedIncidentHistory<AudioDiscontinuityEvent, 64> incident_trace_;
    int64_t incident_qpc_frequency_ = 0;
    std::thread       thread_;

    int64_t  pts_anchor_100ns_ = 0;   // 100ns epoch offset
    SyncManager* sync_manager_ = nullptr; // Owned by SessionController.
    int64_t  start_pts_100ns_  = 0;   // stream start on the shared QPC timeline
    int64_t  sample_count_     = 0;   // monotonic sample counter for PTS
    float    mic_level_envelope_ = 0.0f; // smoothed microphone RMS for automatic level
    float    mic_gain_linear_ = 1.0f;    // adaptive gain, capped to avoid runaway noise
};

} // namespace sr
