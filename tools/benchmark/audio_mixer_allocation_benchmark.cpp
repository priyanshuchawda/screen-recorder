#include "audio/audio_mixer.h"

#include <Windows.h>
#include <malloc.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <stdexcept>
#include <string_view>
#include <vector>

namespace {
thread_local bool g_track_allocations = false;
uint64_t g_allocation_count = 0;
uint64_t g_allocation_bytes = 0;
volatile uint64_t g_checksum_sink = 0;
extern "C" uint64_t audio_mixer_benchmark_consume_samples(const float*, size_t) noexcept;

void note_allocation(size_t bytes) noexcept {
    if (g_track_allocations) {
        ++g_allocation_count;
        g_allocation_bytes += bytes;
    }
}

struct AllocationResult { uint64_t count = 0; uint64_t bytes = 0; };

AllocationResult reset_allocation_counters() {
    g_allocation_count = 0;
    g_allocation_bytes = 0;
    return {};
}

AllocationResult read_allocation_counters() {
    return {g_allocation_count, g_allocation_bytes};
}

struct PacketSpec { int64_t pts; float value; bool microphone; };

sr::AudioPacket make_packet(int64_t pts, float value) {
    sr::AudioPacket packet;
    packet.pts = pts;
    packet.frame_count = sr::AudioTimelineMixer::kBlockFrames;
    packet.sample_rate = sr::AudioTimelineMixer::kOutputRate;
    packet.channels = 2;
    packet.bits_per_sample = 32;
    packet.is_float = true;
    packet.buffer.resize(static_cast<size_t>(packet.frame_count) * 2 * sizeof(float));
    for (size_t frame = 0; frame < packet.frame_count; ++frame) {
        const float wave = value * (0.75f + 0.25f * static_cast<float>(frame % 97) / 96.0f);
        std::memcpy(packet.buffer.data() + frame * 2 * sizeof(float), &wave, sizeof(wave));
        std::memcpy(packet.buffer.data() + (frame * 2 + 1) * sizeof(float), &wave, sizeof(wave));
    }
    return packet;
}

void prepare_mixer(sr::AudioTimelineMixer& mixer, std::string_view workload) {
    mixer.begin_timeline();
    if (workload == "silence") return;
    const bool mic_only = workload == "microphone";
    const bool loop_only = workload == "loopback";
    const bool clipping = workload == "clipping";
    const bool overlap = workload == "overlap_out_of_order";
    std::vector<PacketSpec> packets;
    packets.reserve(overlap ? 520 : 260);
    for (int block = 0; block < 130; ++block) {
        const int64_t pts = static_cast<int64_t>(block) * sr::AudioTimelineMixer::kBlock100ns;
        const float value = clipping ? 0.96f : 0.08f + static_cast<float>(block % 11) * 0.035f;
        if (!loop_only) packets.push_back({pts, value, true});
        if (!mic_only) packets.push_back({pts, value * 0.72f, false});
        if (overlap) {
            packets.push_back({pts + 50'000, value * 0.5f, true});
            packets.push_back({pts + 50'000, value * 0.4f, false});
        }
    }
    if (workload == "overlap_out_of_order") std::reverse(packets.begin(), packets.end());
    for (const auto& spec : packets) {
        if (!mixer.push(make_packet(spec.pts, spec.value), spec.microphone).accepted)
            throw std::runtime_error("benchmark fixture packet rejected");
    }
}

struct Sample {
    double wall_us = 0.0;
    double cpu_us = 0.0;
    double thread_cycles = 0.0;
    uint64_t blocks = 0;
    AllocationResult allocations;
};

Sample measure(std::string_view implementation, std::string_view workload,
               bool include_consumer_copy, size_t mixer_count, bool trace_allocations) {
    using Clock = std::chrono::steady_clock;
    std::vector<std::unique_ptr<sr::AudioTimelineMixer>> mixers;
    mixers.reserve(mixer_count);
    for (size_t index = 0; index < mixer_count; ++index) {
        auto mixer = std::make_unique<sr::AudioTimelineMixer>();
        prepare_mixer(*mixer, workload);
        mixers.push_back(std::move(mixer));
    }

    std::vector<sr::MixedAudioBlock> reusable_vectors(mixer_count);
    std::vector<sr::InlineMixedAudioBlock> inline_blocks(mixer_count);
    constexpr int64_t watermark = 13'000'000;

    // Warm each implementation and reserve reusable output storage before the
    // timed/allocation-counted region.
    uint64_t checksum = 0;
    for (size_t index = 0; index < mixer_count; ++index) {
        if (implementation == "baseline") {
            auto warm = mixers[index]->take_until(watermark);
            if (!warm) throw std::runtime_error("baseline warm-up had no block");
            checksum ^= audio_mixer_benchmark_consume_samples(
                warm->stereo.data(), warm->stereo.size());
        } else if (implementation == "reused_vector") {
            if (!mixers[index]->take_until_into(watermark, reusable_vectors[index]))
                throw std::runtime_error("reused-vector warm-up had no block");
            checksum ^= audio_mixer_benchmark_consume_samples(
                reusable_vectors[index].stereo.data(), reusable_vectors[index].stereo.size());
        } else {
            if (!mixers[index]->take_until_into(watermark, inline_blocks[index]))
                throw std::runtime_error("inline warm-up had no block");
            checksum ^= audio_mixer_benchmark_consume_samples(
                inline_blocks[index].stereo.data(), inline_blocks[index].stereo.size());
        }
    }

    std::array<float, sr::kMixedAudioSamplesPerBlock> consumer{};
    const auto begin_cpu = [] {
        FILETIME creation{}, exit{}, kernel{}, user{};
        if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user))
            throw std::runtime_error("GetThreadTimes failed");
        ULARGE_INTEGER k{}, u{};
        k.LowPart = kernel.dwLowDateTime; k.HighPart = kernel.dwHighDateTime;
        u.LowPart = user.dwLowDateTime; u.HighPart = user.dwHighDateTime;
        return k.QuadPart + u.QuadPart;
    };
    LARGE_INTEGER qpc_frequency{}, qpc_start{}, qpc_end{};
    QueryPerformanceFrequency(&qpc_frequency);
    ULONG64 cycles_start = 0;
    ULONG64 cycles_end = 0;
    if (trace_allocations) reset_allocation_counters();
    const uint64_t cpu_start = begin_cpu();
    QueryThreadCycleTime(GetCurrentThread(), &cycles_start);
    QueryPerformanceCounter(&qpc_start);
    if (trace_allocations) g_track_allocations = true;

    uint64_t blocks = 0;
    for (size_t index = 0; index < mixer_count; ++index) {
        auto& mixer = *mixers[index];
        if (implementation == "baseline") {
            while (auto block = mixer.take_until(watermark)) {
                const float* samples = block->stereo.data();
                if (include_consumer_copy) {
                    std::memcpy(consumer.data(), samples, sizeof(consumer));
                    samples = consumer.data();
                }
                checksum = (checksum << 7) ^ (checksum >> 3) ^
                    audio_mixer_benchmark_consume_samples(samples, sr::kMixedAudioSamplesPerBlock);
                ++blocks;
            }
        } else if (implementation == "reused_vector") {
            auto& block = reusable_vectors[index];
            while (mixer.take_until_into(watermark, block)) {
                const float* samples = block.stereo.data();
                if (include_consumer_copy) {
                    std::memcpy(consumer.data(), samples, sizeof(consumer));
                    samples = consumer.data();
                }
                checksum = (checksum << 7) ^ (checksum >> 3) ^
                    audio_mixer_benchmark_consume_samples(samples, sr::kMixedAudioSamplesPerBlock);
                ++blocks;
            }
        } else {
            auto& block = inline_blocks[index];
            while (mixer.take_until_into(watermark, block)) {
                const float* samples = block.stereo.data();
                if (include_consumer_copy) {
                    std::memcpy(consumer.data(), samples, sizeof(consumer));
                    samples = consumer.data();
                }
                checksum = (checksum << 7) ^ (checksum >> 3) ^
                    audio_mixer_benchmark_consume_samples(samples, sr::kMixedAudioSamplesPerBlock);
                ++blocks;
            }
        }
    }

    QueryPerformanceCounter(&qpc_end);
    QueryThreadCycleTime(GetCurrentThread(), &cycles_end);
    const uint64_t cpu_end = begin_cpu();
    if (trace_allocations) g_track_allocations = false;
    const AllocationResult allocations = trace_allocations
        ? read_allocation_counters() : AllocationResult{};
    g_checksum_sink = checksum;

    const double wall_us = static_cast<double>(qpc_end.QuadPart - qpc_start.QuadPart) *
        1'000'000.0 / static_cast<double>(qpc_frequency.QuadPart);
    const double cpu_us = static_cast<double>(cpu_end - cpu_start) / 10.0;
    return {wall_us, cpu_us, static_cast<double>(cycles_end - cycles_start), blocks, allocations};
}

double median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

} // namespace

void* operator new(std::size_t bytes) {
    note_allocation(bytes);
    if (void* memory = std::malloc(bytes ? bytes : 1)) return memory;
    throw std::bad_alloc();
}
void* operator new[](std::size_t bytes) {
    note_allocation(bytes);
    if (void* memory = std::malloc(bytes ? bytes : 1)) return memory;
    throw std::bad_alloc();
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete[](void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t) noexcept { std::free(memory); }
void operator delete[](void* memory, std::size_t) noexcept { std::free(memory); }
void* operator new(std::size_t bytes, std::align_val_t alignment) {
    note_allocation(bytes);
    if (void* memory = _aligned_malloc(bytes ? bytes : 1, static_cast<size_t>(alignment))) return memory;
    throw std::bad_alloc();
}
void* operator new[](std::size_t bytes, std::align_val_t alignment) {
    note_allocation(bytes);
    if (void* memory = _aligned_malloc(bytes ? bytes : 1, static_cast<size_t>(alignment))) return memory;
    throw std::bad_alloc();
}
void operator delete(void* memory, std::align_val_t) noexcept { _aligned_free(memory); }
void operator delete[](void* memory, std::align_val_t) noexcept { _aligned_free(memory); }
void operator delete(void* memory, std::size_t, std::align_val_t) noexcept { _aligned_free(memory); }
void operator delete[](void* memory, std::size_t, std::align_val_t) noexcept { _aligned_free(memory); }

int main() {
    constexpr size_t kMixerCount = 32;
    constexpr size_t kRepeats = 7;
    constexpr std::array<std::string_view, 6> workloads{
        "silence", "microphone", "loopback", "simultaneous",
        "overlap_out_of_order", "clipping"};
    constexpr std::array<std::string_view, 3> implementations{
        "baseline", "reused_vector", "inline_array"};

    std::puts("workload,implementation,consumer_copy,median_wall_us_per_block,min_wall_us_per_block,max_wall_us_per_block,median_thread_cpu_us_per_block,median_thread_cycles_per_block,output_allocations,output_allocated_bytes,expected_blocks,checksum_sink");
    for (const auto workload : workloads) {
        for (const bool copy : {false, true}) {
            struct Cell { std::vector<double> wall, cpu, cycles; };
            std::array<Cell, implementations.size()> cells;
            for (size_t repeat = 0; repeat < kRepeats; ++repeat) {
                for (size_t offset = 0; offset < implementations.size(); ++offset) {
                    const size_t implementation_index = (repeat + offset) % implementations.size();
                    const Sample sample = measure(implementations[implementation_index], workload,
                                                  copy, kMixerCount, false);
                    cells[implementation_index].wall.push_back(sample.wall_us / sample.blocks);
                    cells[implementation_index].cpu.push_back(sample.cpu_us / sample.blocks);
                    cells[implementation_index].cycles.push_back(sample.thread_cycles / sample.blocks);
                }
            }
            for (size_t index = 0; index < implementations.size(); ++index) {
                const auto implementation = implementations[index];
                const Sample allocation_sample = measure(implementation, workload, copy,
                                                         kMixerCount, true);
                const auto wall_range = std::minmax_element(
                    cells[index].wall.begin(), cells[index].wall.end());
                std::printf("%.*s,%.*s,%s,%.3f,%.3f,%.3f,%.3f,%.1f,%llu,%llu,%llu,%llu\n",
                    static_cast<int>(workload.size()), workload.data(),
                    static_cast<int>(implementation.size()), implementation.data(),
                    copy ? "true" : "false", median(cells[index].wall),
                    *wall_range.first, *wall_range.second, median(cells[index].cpu),
                    median(cells[index].cycles),
                    static_cast<unsigned long long>(allocation_sample.allocations.count),
                    static_cast<unsigned long long>(allocation_sample.allocations.bytes),
                    static_cast<unsigned long long>(allocation_sample.blocks),
                    static_cast<unsigned long long>(g_checksum_sink));
            }
        }
    }
    return 0;
}
