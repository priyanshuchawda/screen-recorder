#include "audio/audio_sample_factory.h"

#include <Windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {
constexpr DWORD kSampleRate = 48'000;
constexpr DWORD kChannels = 2;
constexpr DWORD kFramesPerBlock = 480;
constexpr DWORD kBytesPerBlock = kFramesPerBlock * kChannels * sizeof(float);
constexpr LONGLONG kBlockDuration = 100'000;
constexpr uint32_t kBlocksPerRun = 500; // Five seconds of 10 ms PCM blocks.
constexpr size_t kPoolCapacity = 16;
using AudioBlock = std::array<float, kFramesPerBlock * kChannels>;

void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw std::runtime_error(std::string(what) + " HRESULT=" +
                                            std::to_string(static_cast<uint32_t>(hr)));
}

struct SamplePair {
    ComPtr<IMFSample> sample;
    ComPtr<IMFMediaBuffer> buffer;
};

SamplePair make_sample() {
    SamplePair pair;
    check(sr::create_audio_sample(kBytesPerBlock, &pair.sample, &pair.buffer),
          "create_audio_sample");
    return pair;
}

class ReleaseCallback final : public IMFAsyncCallback {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMFAsyncCallback)) {
            *out = static_cast<IMFAsyncCallback*>(this);
            AddRef();
            return S_OK;
        }
        return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override {
        return refs_.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG left = refs_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        if (left == 0) delete this;
        return left;
    }
    HRESULT STDMETHODCALLTYPE GetParameters(DWORD* flags, DWORD* queue) override {
        if (flags) *flags = 0;
        if (queue) *queue = MFASYNC_CALLBACK_QUEUE_MULTITHREADED;
        return E_NOTIMPL;
    }
    HRESULT STDMETHODCALLTYPE Invoke(IMFAsyncResult* result) override {
        if (!result) return E_POINTER;
        ComPtr<IUnknown> object;
        HRESULT hr = result->GetObject(&object);
        if (FAILED(hr)) {
            callback_failures_.fetch_add(1, std::memory_order_relaxed);
            return hr;
        }
        ComPtr<IMFSample> sample;
        hr = object.As(&sample);
        if (FAILED(hr)) {
            callback_failures_.fetch_add(1, std::memory_order_relaxed);
            return hr;
        }
        {
            std::lock_guard lock(mutex_);
            available_.push_back(std::move(sample));
        }
        const uint64_t current = outstanding_.fetch_sub(1, std::memory_order_acq_rel) - 1;
        (void)current;
        released_.fetch_add(1, std::memory_order_release);
        cv_.notify_one();
        return S_OK;
    }

    bool take(ComPtr<IMFSample>& sample, std::chrono::milliseconds timeout) {
        std::unique_lock lock(mutex_);
        if (!cv_.wait_for(lock, timeout, [this] { return !available_.empty(); })) return false;
        sample = std::move(available_.front());
        available_.pop_front();
        return true;
    }
    uint64_t released() const { return released_.load(std::memory_order_acquire); }
    uint64_t failures() const { return callback_failures_.load(std::memory_order_relaxed); }
    size_t submitted() { return submitted_.load(std::memory_order_acquire); }
    void note_submit() {
        const size_t current = outstanding_.fetch_add(1, std::memory_order_acq_rel) + 1;
        submitted_.fetch_add(1, std::memory_order_release);
        size_t previous = max_outstanding_.load(std::memory_order_relaxed);
        while (current > previous && !max_outstanding_.compare_exchange_weak(
                   previous, current, std::memory_order_relaxed)) {}
    }
    size_t max_outstanding() const { return max_outstanding_.load(std::memory_order_relaxed); }
    size_t outstanding() const { return outstanding_.load(std::memory_order_acquire); }
    size_t available() {
        std::lock_guard lock(mutex_);
        return available_.size();
    }

private:
    ~ReleaseCallback() = default;
    std::atomic<ULONG> refs_{1};
    std::atomic<uint64_t> released_{0};
    std::atomic<uint64_t> callback_failures_{0};
    std::atomic<size_t> submitted_{0};
    std::atomic<size_t> outstanding_{0};
    std::atomic<size_t> max_outstanding_{0};
    std::mutex mutex_;
    std::condition_variable cv_;
    std::deque<ComPtr<IMFSample>> available_;
};

struct Sink {
    ComPtr<IMFSinkWriter> writer;
    DWORD stream = 0;
    fs::path path;

    explicit Sink(fs::path output) : path(std::move(output)) {
        ComPtr<IMFAttributes> attrs;
        check(MFCreateAttributes(&attrs, 2), "MFCreateAttributes");
        // Keep the documented default throttling enabled, matching the recorder.
        check(MFCreateSinkWriterFromURL(path.c_str(), nullptr, attrs.Get(), &writer),
              "MFCreateSinkWriterFromURL");

        ComPtr<IMFMediaType> output_type;
        check(MFCreateMediaType(&output_type), "MFCreateMediaType output");
        check(output_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio), "output major type");
        check(output_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC), "output AAC subtype");
        check(output_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kSampleRate), "output rate");
        check(output_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kChannels), "output channels");
        check(output_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 24'000), "output bitrate");
        check(output_type->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0), "AAC payload type");
        check(writer->AddStream(output_type.Get(), &stream), "AddStream");

        ComPtr<IMFMediaType> input_type;
        check(MFCreateMediaType(&input_type), "MFCreateMediaType input");
        check(input_type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio), "input major type");
        check(input_type->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float), "input float subtype");
        check(input_type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, kSampleRate), "input rate");
        check(input_type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, kChannels), "input channels");
        check(input_type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 32), "input bits");
        check(input_type->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, kChannels * sizeof(float)), "input align");
        check(input_type->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND,
                                    kSampleRate * kChannels * sizeof(float)), "input byte rate");
        check(writer->SetInputMediaType(stream, input_type.Get(), nullptr), "SetInputMediaType");
        check(writer->BeginWriting(), "BeginWriting");
    }

    void finalize() {
        check(writer->Finalize(), "Finalize");
        writer.Reset();
    }
};

AudioBlock make_input_block() {
    AudioBlock samples{};
    for (DWORD frame = 0; frame < kFramesPerBlock; ++frame) {
        const float value = 0.1f * std::sin(0.025f * static_cast<float>(frame));
        samples[frame * 2] = value;
        samples[frame * 2 + 1] = value;
    }
    return samples;
}

void copy_and_stamp(IMFSample* sample, IMFMediaBuffer* buffer, uint32_t block,
                    const AudioBlock& source, uint64_t& lock_unlock_ns,
                    uint64_t& copy_ns, uint64_t& metadata_ns) {
    const auto lock_started = std::chrono::steady_clock::now();
    BYTE* bytes = nullptr;
    DWORD max_length = 0;
    DWORD current_length = 0;
    check(buffer->Lock(&bytes, &max_length, &current_length), "buffer Lock");
    if (max_length < kBytesPerBlock) {
        buffer->Unlock();
        throw std::runtime_error("audio buffer too small");
    }
    const auto started = std::chrono::steady_clock::now();
    std::memcpy(bytes, source.data(), kBytesPerBlock);
    copy_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - started).count());
    check(buffer->Unlock(), "buffer Unlock");
    lock_unlock_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - lock_started).count());
    const auto metadata_started = std::chrono::steady_clock::now();
    check(buffer->SetCurrentLength(kBytesPerBlock), "SetCurrentLength");
    check(sample->SetSampleTime(static_cast<LONGLONG>(block) * kBlockDuration), "SetSampleTime");
    check(sample->SetSampleDuration(kBlockDuration), "SetSampleDuration");
    metadata_ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now() - metadata_started).count());
}

struct Result {
    const char* mode = "";
    uint64_t blocks = 0;
    uint64_t sample_create_calls = 0;
    uint64_t buffer_create_calls = 0;
    uint64_t preparation_ns = 0;
    uint64_t pool_construction_ns = 0;
    uint64_t lock_unlock_ns = 0;
    uint64_t fill_copy_ns = 0;
    uint64_t metadata_ns = 0;
    uint64_t thread_cycles = 0;
    uint64_t process_cycles = 0;
    uint64_t process_cpu_100ns = 0;
    uint64_t elapsed_ms = 0;
    uint64_t callbacks = 0;
    uint64_t callback_failures = 0;
    size_t max_outstanding = 0;
    uint64_t private_bytes_peak = 0;
    uint64_t working_set_peak = 0;
    bool decode_or_finalize_ok = false;
};

void capture_memory(Result& result) {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (GetProcessMemoryInfo(GetCurrentProcess(),
            reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters))) {
        result.private_bytes_peak = (std::max<uint64_t>)(result.private_bytes_peak,
            counters.PrivateUsage);
        result.working_set_peak = (std::max<uint64_t>)(result.working_set_peak,
            counters.WorkingSetSize);
    }
}

Result run_fresh(const fs::path& output) {
    Result result{};
    result.mode = "fresh_sample_and_buffer";
    result.blocks = kBlocksPerRun;
    Sink sink(output);
    const AudioBlock source = make_input_block();
    const auto start = std::chrono::steady_clock::now();
    ULONG64 cycles_before = 0, cycles_after = 0;
    ULONG64 process_cycles_before = 0, process_cycles_after = 0;
    FILETIME process_create{}, process_exit{}, kernel_before{}, user_before{};
    FILETIME kernel_after{}, user_after{};
    GetProcessTimes(GetCurrentProcess(), &process_create, &process_exit, &kernel_before, &user_before);
    QueryThreadCycleTime(GetCurrentThread(), &cycles_before);
    QueryProcessCycleTime(GetCurrentProcess(), &process_cycles_before);
    uint64_t copy_ns = 0, metadata_ns = 0, lock_unlock_ns = 0;
    for (uint32_t index = 0; index < kBlocksPerRun; ++index) {
        const auto prep_start = std::chrono::steady_clock::now();
        auto pair = make_sample();
        result.preparation_ns += static_cast<uint64_t>(std::chrono::duration_cast<
            std::chrono::nanoseconds>(std::chrono::steady_clock::now() - prep_start).count());
        ++result.sample_create_calls;
        ++result.buffer_create_calls;
        copy_and_stamp(pair.sample.Get(), pair.buffer.Get(), index, source,
                       lock_unlock_ns, copy_ns, metadata_ns);
        check(sink.writer->WriteSample(sink.stream, pair.sample.Get()), "WriteSample fresh");
        if ((index % 50) == 0) capture_memory(result);
    }
    QueryThreadCycleTime(GetCurrentThread(), &cycles_after);
    QueryProcessCycleTime(GetCurrentProcess(), &process_cycles_after);
    result.thread_cycles = cycles_after - cycles_before;
    result.process_cycles = process_cycles_after - process_cycles_before;
    GetProcessTimes(GetCurrentProcess(), &process_create, &process_exit, &kernel_after, &user_after);
    ULARGE_INTEGER kernel_before_value{}, user_before_value{}, kernel_after_value{}, user_after_value{};
    kernel_before_value.LowPart = kernel_before.dwLowDateTime; kernel_before_value.HighPart = kernel_before.dwHighDateTime;
    user_before_value.LowPart = user_before.dwLowDateTime; user_before_value.HighPart = user_before.dwHighDateTime;
    kernel_after_value.LowPart = kernel_after.dwLowDateTime; kernel_after_value.HighPart = kernel_after.dwHighDateTime;
    user_after_value.LowPart = user_after.dwLowDateTime; user_after_value.HighPart = user_after.dwHighDateTime;
    result.process_cpu_100ns = kernel_after_value.QuadPart - kernel_before_value.QuadPart +
                               user_after_value.QuadPart - user_before_value.QuadPart;
    sink.finalize();
    result.elapsed_ms = static_cast<uint64_t>(std::chrono::duration_cast<
        std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
    result.fill_copy_ns = copy_ns;
    result.lock_unlock_ns = lock_unlock_ns;
    result.metadata_ns = metadata_ns;
    capture_memory(result);
    result.decode_or_finalize_ok = fs::exists(output) && fs::file_size(output) > 0;
    return result;
}

Result run_tracked_pool(const fs::path& output) {
    Result result{};
    result.mode = "tracked_sample_pool_16";
    result.blocks = kBlocksPerRun;
    Sink sink(output);
    const AudioBlock source = make_input_block();
    ComPtr<ReleaseCallback> callback;
    callback.Attach(new ReleaseCallback());

    std::deque<ComPtr<IMFSample>> available;
    uint64_t copy_ns = 0, lock_unlock_ns = 0;
    const auto pool_start = std::chrono::steady_clock::now();
    for (size_t index = 0; index < kPoolCapacity; ++index) {
        ComPtr<IMFMediaBuffer> buffer;
        check(MFCreateMemoryBuffer(kBytesPerBlock, &buffer), "pool MFCreateMemoryBuffer");
        ComPtr<IMFTrackedSample> tracked;
        check(MFCreateTrackedSample(&tracked), "MFCreateTrackedSample");
        // MFCreateTrackedSample returns an empty tracked sample. Attach the
        // payload buffer once; the sample identity is reused after release.
        ComPtr<IMFSample> sample;
        check(tracked.As(&sample), "tracked As IMFSample");
        check(sample->AddBuffer(buffer.Get()), "tracked AddBuffer");
        available.push_back(std::move(sample));
        ++result.sample_create_calls;
        ++result.buffer_create_calls;
    }
    result.pool_construction_ns = static_cast<uint64_t>(std::chrono::duration_cast<
        std::chrono::nanoseconds>(std::chrono::steady_clock::now() - pool_start).count());
    // Buffers are owned by their samples; do not keep another external buffer
    // reference in the pool, so the sample-release callback is the reuse point.
    result.preparation_ns = 0; // Pool construction is reported separately in elapsed runtime.
    ULONG64 cycles_before = 0, cycles_after = 0;
    ULONG64 process_cycles_before = 0, process_cycles_after = 0;
    FILETIME process_create{}, process_exit{}, kernel_before{}, user_before{};
    FILETIME kernel_after{}, user_after{};
    GetProcessTimes(GetCurrentProcess(), &process_create, &process_exit, &kernel_before, &user_before);
    QueryThreadCycleTime(GetCurrentThread(), &cycles_before);
    QueryProcessCycleTime(GetCurrentProcess(), &process_cycles_before);
    const auto start = std::chrono::steady_clock::now();
    uint64_t metadata_ns = 0;
    for (uint32_t index = 0; index < kBlocksPerRun; ++index) {
        ComPtr<IMFSample> sample;
        if (available.empty()) {
            if (!callback->take(sample, std::chrono::seconds(2))) {
                throw std::runtime_error("tracked sample pool exhausted before reuse callback");
            }
        } else {
            sample = std::move(available.front());
            available.pop_front();
        }
        ComPtr<IMFTrackedSample> tracked;
        check(sample.As(&tracked), "reuse sample lacks IMFTrackedSample");
        check(tracked->SetAllocator(callback.Get(), nullptr), "SetAllocator");
        ComPtr<IMFMediaBuffer> buffer;
        check(sample->GetBufferByIndex(0, &buffer), "GetBufferByIndex");
        const auto prep_start = std::chrono::steady_clock::now();
        copy_and_stamp(sample.Get(), buffer.Get(), index, source,
                       lock_unlock_ns, copy_ns, metadata_ns);
        result.preparation_ns += static_cast<uint64_t>(std::chrono::duration_cast<
            std::chrono::nanoseconds>(std::chrono::steady_clock::now() - prep_start).count());
        callback->note_submit();
        check(sink.writer->WriteSample(sink.stream, sample.Get()), "WriteSample tracked");
        sample.Reset(); // Transfer the only client-side sample ref after submission.
        result.max_outstanding = callback->max_outstanding();
        if ((index % 50) == 0) capture_memory(result);
    }
    QueryThreadCycleTime(GetCurrentThread(), &cycles_after);
    QueryProcessCycleTime(GetCurrentProcess(), &process_cycles_after);
    result.thread_cycles = cycles_after - cycles_before;
    result.process_cycles = process_cycles_after - process_cycles_before;
    GetProcessTimes(GetCurrentProcess(), &process_create, &process_exit, &kernel_after, &user_after);
    ULARGE_INTEGER kernel_before_value{}, user_before_value{}, kernel_after_value{}, user_after_value{};
    kernel_before_value.LowPart = kernel_before.dwLowDateTime; kernel_before_value.HighPart = kernel_before.dwHighDateTime;
    user_before_value.LowPart = user_before.dwLowDateTime; user_before_value.HighPart = user_before.dwHighDateTime;
    kernel_after_value.LowPart = kernel_after.dwLowDateTime; kernel_after_value.HighPart = kernel_after.dwHighDateTime;
    user_after_value.LowPart = user_after.dwLowDateTime; user_after_value.HighPart = user_after.dwHighDateTime;
    result.process_cpu_100ns = kernel_after_value.QuadPart - kernel_before_value.QuadPart +
                               user_after_value.QuadPart - user_before_value.QuadPart;
    check(sink.writer->Finalize(), "Finalize tracked");
    sink.writer.Reset();
    for (size_t spin = 0; spin < 500 && callback->released() < kBlocksPerRun; ++spin) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    result.callbacks = callback->released();
    result.max_outstanding = callback->max_outstanding();
    result.callback_failures = callback->failures();
    result.elapsed_ms = static_cast<uint64_t>(std::chrono::duration_cast<
        std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count());
    result.fill_copy_ns = copy_ns;
    result.lock_unlock_ns = lock_unlock_ns;
    result.metadata_ns = metadata_ns;
    capture_memory(result);
    result.decode_or_finalize_ok = fs::exists(output) && fs::file_size(output) > 0;
    if (result.callbacks != kBlocksPerRun) {
        throw std::runtime_error("tracked callbacks did not return all submitted samples after Finalize");
    }
    if (result.callback_failures != 0) throw std::runtime_error("tracked callback failed");
    return result;
}

void print(const Result& r) {
    std::printf("{\"mode\":\"%s\",\"blocks\":%llu,\"sample_create_calls\":%llu,"
                "\"buffer_create_calls\":%llu,\"preparation_ns\":%llu,\"pool_construction_ns\":%llu,\"lock_unlock_ns\":%llu,\"fill_copy_ns\":%llu,\"metadata_ns\":%llu,"
                "\"thread_cycles\":%llu,\"process_cycles\":%llu,\"process_cpu_100ns\":%llu,\"elapsed_ms\":%llu,\"tracked_release_callbacks\":%llu,"
                "\"callback_failures\":%llu,\"max_outstanding\":%zu,\"private_bytes_peak\":%llu,"
                "\"working_set_peak\":%llu,\"sink_output_valid\":%s}\n",
        r.mode, static_cast<unsigned long long>(r.blocks),
        static_cast<unsigned long long>(r.sample_create_calls),
        static_cast<unsigned long long>(r.buffer_create_calls),
        static_cast<unsigned long long>(r.preparation_ns),
        static_cast<unsigned long long>(r.pool_construction_ns),
        static_cast<unsigned long long>(r.lock_unlock_ns),
        static_cast<unsigned long long>(r.fill_copy_ns),
        static_cast<unsigned long long>(r.metadata_ns),
        static_cast<unsigned long long>(r.thread_cycles),
        static_cast<unsigned long long>(r.process_cycles),
        static_cast<unsigned long long>(r.process_cpu_100ns),
        static_cast<unsigned long long>(r.elapsed_ms),
        static_cast<unsigned long long>(r.callbacks),
        static_cast<unsigned long long>(r.callback_failures), r.max_outstanding,
        static_cast<unsigned long long>(r.private_bytes_peak),
        static_cast<unsigned long long>(r.working_set_peak),
        r.decode_or_finalize_ok ? "true" : "false");
}
} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc != 3) {
        std::fwprintf(stderr, L"usage: mf_audio_sample_reuse_probe.exe <fresh|tracked-pool> <output-mp4>\n");
        return 2;
    }
    const std::wstring mode(argv[1]);
    const fs::path output(argv[2]);
    try {
        fs::create_directories(output.parent_path());
        check(MFStartup(MF_VERSION), "MFStartup");
        const auto result = mode == L"fresh" ? run_fresh(output) :
            mode == L"tracked-pool" ? run_tracked_pool(output) :
            throw std::runtime_error("mode must be fresh or tracked-pool");
        print(result);
        MFShutdown();
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "probe failed: %s\n", e.what());
        MFShutdown();
        return 1;
    }
}
