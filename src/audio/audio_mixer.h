#pragma once

#include "utils/render_frame.h"

#include <cstdint>
#include <cstddef>
#include <cstdlib>
#include <cmath>
#include <limits>
#include <optional>
#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <type_traits>
#include <vector>

namespace sr {

// Smoothly limit mixed audio peaks to about -1 dBFS instead of hard clipping.
inline float limit_audio_peak(float sample) noexcept {
    constexpr float start = 0.80f;
    constexpr float knee = 0.09f;
    const float magnitude = std::fabs(sample);
    if (magnitude <= start) return sample;
    const float limited = start + knee *
        (1.0f - std::exp(-(magnitude - start) / knee));
    return std::copysign((limited > 0.89f) ? 0.89f : limited, sample);
}

inline std::optional<size_t> find_loopback_mix_candidate(
    const AudioPacket& mic,
    const std::vector<AudioPacket>& loopback_packets,
    int64_t tolerance_100ns) {

    std::optional<size_t> best_index;
    int64_t best_delta = std::numeric_limits<int64_t>::max();

    for (size_t i = 0; i < loopback_packets.size(); ++i) {
        const auto& candidate = loopback_packets[i];
        if (candidate.is_silence ||
            candidate.buffer.size() != mic.buffer.size() ||
            candidate.sample_rate != mic.sample_rate ||
            candidate.channels != mic.channels) {
            continue;
        }

        const int64_t delta = std::llabs(candidate.pts - mic.pts);
        if (delta <= tolerance_100ns && delta < best_delta) {
            best_delta = delta;
            best_index = i;
        }
    }

    return best_index;
}

inline constexpr size_t kMixedAudioSamplesPerBlock = 480u * 2u;

template <typename SampleStorage>
struct BasicMixedAudioBlock {
    int64_t pts = 0;
    uint32_t frames = 0;
    SampleStorage stereo{};
    bool has_source_audio = false;
};

using MixedAudioBlock = BasicMixedAudioBlock<std::vector<float>>;
using InlineMixedAudioBlock = BasicMixedAudioBlock<std::array<float, kMixedAudioSamplesPerBlock>>;

struct AudioMixerStats {
    uint64_t dropped_packets = 0;
    uint64_t rejected_packets = 0;
    uint64_t generated_silence_blocks = 0;
    uint64_t generated_silence_frames = 0;
    uint64_t late_packet_frames = 0;
    size_t microphone_packets = 0;
    size_t loopback_packets = 0;
    size_t microphone_bytes = 0;
    size_t loopback_bytes = 0;
    size_t microphone_high_water_packets = 0;
    size_t loopback_high_water_packets = 0;
    size_t microphone_high_water_bytes = 0;
    size_t loopback_high_water_bytes = 0;
    int64_t microphone_high_water_duration_100ns = 0;
    int64_t loopback_high_water_duration_100ns = 0;
};

struct AudioMixerPushResult {
    bool accepted = false;
    uint64_t dropped_packets = 0;
    uint64_t late_frames = 0;
    uint64_t lost_frames = 0;
    bool rejected = false;
    bool fully_late_packet = false;
    bool queue_limit_eviction = false;
    uint64_t queue_evicted_packets = 0;
    int64_t first_evicted_packet_pts_100ns = -1;
    uint32_t first_evicted_packet_frames = 0;
    int64_t capture_arrival_qpc_ticks = 0;
    int64_t wasapi_qpc_position_100ns = 0;
    uint64_t wasapi_device_position = 0;
    uint32_t wasapi_buffer_flags = 0;
    size_t queue_packets_before = 0;
    size_t queue_bytes_before = 0;
    int64_t queue_duration_before_100ns = 0;
    size_t queue_packets_after = 0;
    size_t queue_bytes_after = 0;
    int64_t queue_duration_after_100ns = 0;
};

struct AudioPacketRebaseResult {
    bool retained = false;
    uint32_t trimmed_frames = 0;
    uint32_t discarded_frames = 0;
};

// Convert a packet timestamp from the request-relative session clock to the
// shared media origin. If it straddles the origin, trim whole sample frames so
// no pre-origin audio is shifted into the output timeline.
inline AudioPacketRebaseResult rebase_audio_packet_to_origin(
    AudioPacket& packet, int64_t origin_pts_100ns) {
    AudioPacketRebaseResult result;
    if (origin_pts_100ns < 0 || packet.pts < 0 || packet.sample_rate == 0 ||
        packet.channels == 0 || packet.bits_per_sample == 0) return result;

    const size_t bytes_per_frame = static_cast<size_t>(packet.channels) *
                                   (packet.bits_per_sample / 8u);
    if (bytes_per_frame == 0 ||
        packet.buffer.size() < static_cast<size_t>(packet.frame_count) * bytes_per_frame) return result;

    if (packet.pts >= origin_pts_100ns) {
        packet.pts -= origin_pts_100ns;
        result.retained = packet.frame_count != 0;
        return result;
    }

    const int64_t delta_100ns = origin_pts_100ns - packet.pts;
    const long double exact_frames = static_cast<long double>(delta_100ns) * packet.sample_rate /
                                     10'000'000.0L;
    if (packet.frame_count == 0 || exact_frames >= packet.frame_count) {
        result.discarded_frames = packet.frame_count;
        return result;
    }
    const uint64_t frames_to_trim = static_cast<uint64_t>(std::ceil(exact_frames));
    if (frames_to_trim >= packet.frame_count) {
        result.discarded_frames = packet.frame_count;
        return result;
    }

    const size_t bytes_to_trim = static_cast<size_t>(frames_to_trim) * bytes_per_frame;
    packet.buffer.erase(packet.buffer.begin(), packet.buffer.begin() +
                        static_cast<std::ptrdiff_t>(bytes_to_trim));
    packet.frame_count -= static_cast<uint32_t>(frames_to_trim);
    const int64_t trimmed_duration_100ns = static_cast<int64_t>(
        (frames_to_trim * 10'000'000ULL + packet.sample_rate - 1) / packet.sample_rate);
    packet.pts = (std::max)(int64_t{0}, packet.pts + trimmed_duration_100ns - origin_pts_100ns);
    result.retained = packet.frame_count != 0;
    result.trimmed_frames = static_cast<uint32_t>(frames_to_trim);
    return result;
}

// Stateful 10 ms mixer with a short reorder window. It aligns packets by PTS,
// holds output briefly so the slower WASAPI endpoint can deliver its matching
// packet, and emits monotonically timestamped float stereo blocks.
class AudioTimelineMixer {
public:
    static constexpr uint32_t kOutputRate = 48'000;
    static constexpr uint32_t kBlockFrames = 480;
    static constexpr int64_t kBlock100ns = 100'000;
    static constexpr int64_t kReorderFrames = 1'440; // 30 ms
    static constexpr uint32_t kMaxBufferedDurationMs = 2'000;
    static constexpr size_t kMaxBufferedBytes = 4u * 1024u * 1024u;
    static constexpr size_t kMaxBufferedPackets = 512;
    static constexpr int64_t kMaxBufferedFrames =
        static_cast<int64_t>(kOutputRate) * kMaxBufferedDurationMs / 1'000;

    // Start a continuous session timeline before capture sources produce their
    // first packet. This lets the caller emit leading and inter-packet silence
    // through a bounded clock watermark.
    void begin_timeline(int64_t start_pts_100ns = 0) {
        next_frame_ = to_frame(start_pts_100ns);
        latest_end_ = next_frame_;
        initialized_ = true;
        timeline_started_ = true;
        emitted_ = true;
    }

    AudioMixerPushResult push(AudioPacket packet, bool microphone) {
        AudioMixerPushResult result;
        PacketQueue& queue = microphone ? microphone_ : loopback_;
        capture_queue_stats(queue, result.queue_packets_before, result.queue_bytes_before,
                            result.queue_duration_before_100ns);
        result.capture_arrival_qpc_ticks = packet.capture_arrival_qpc_ticks;
        result.wasapi_qpc_position_100ns = packet.wasapi_qpc_position_100ns;
        result.wasapi_device_position = packet.wasapi_device_position;
        result.wasapi_buffer_flags = packet.wasapi_buffer_flags;
        if (!valid(packet) || packet.pts < 0 || packet.buffer.size() > kMaxBufferedBytes ||
            packet.frame_count > static_cast<uint32_t>(kMaxBufferedFrames)) {
            ++stats_.rejected_packets;
            result.rejected = true;
            result.lost_frames = packet.frame_count;
            capture_queue_stats(queue, result.queue_packets_after, result.queue_bytes_after,
                                result.queue_duration_after_100ns);
            return result;
        }
        const int64_t start = to_frame(packet.pts);
        const int64_t end = start + duration_frames(packet);
        if (timeline_started_ && start < next_frame_) {
            result.late_frames = static_cast<uint64_t>((std::min)(end, next_frame_) - start);
            result.lost_frames = result.late_frames;
            packet.mixer_late_frames_accounted = result.late_frames;
            stats_.late_packet_frames += result.late_frames;
            if (end <= next_frame_) {
                ++stats_.dropped_packets;
                result.dropped_packets = 1;
                result.fully_late_packet = true;
                capture_queue_stats(queue, result.queue_packets_after, result.queue_bytes_after,
                                    result.queue_duration_after_100ns);
                return result;
            }
        }
        if (end <= next_frame_) {
            ++stats_.dropped_packets;
            result.dropped_packets = 1;
            result.lost_frames = packet.frame_count;
            result.fully_late_packet = true;
            capture_queue_stats(queue, result.queue_packets_after, result.queue_bytes_after,
                                result.queue_duration_after_100ns);
            return result;
        }
        if (!initialized_) {
            if (!timeline_started_) {
                next_frame_ = (start / kBlockFrames) * kBlockFrames;
                emitted_ = false;
                timeline_started_ = true;
            } else {
                emitted_ = true;
            }
            initialized_ = true;
        } else if (!emitted_) {
            next_frame_ = (std::min)(next_frame_, (start / kBlockFrames) * kBlockFrames);
        }
        const size_t packet_bytes = packet.buffer.size();
        const auto insert_at = std::upper_bound(queue.packets.begin(), queue.packets.end(), packet,
            [](const AudioPacket& incoming, const AudioPacket& queued) {
                return incoming.pts < queued.pts;
            });
        queue.packets.insert(insert_at, std::move(packet));
        queue.bytes += packet_bytes;

        // Record the transient peak before trimming, so diagnostics expose a
        // timestamp-span outlier even when the bounded queue evicts it at once.
        update_high_water(queue, microphone);
        // Keep the newest packet when an outlier temporarily exceeds the
        // bounded queue's packet, byte, or media-span limit. Callers can keep
        // the recording running and decide whether repeated loss is terminal.
        while (!within_limits(queue)) {
            if (queue.packets.empty()) break;
            const AudioPacket& evicted = queue.packets.front();
            if (!result.queue_limit_eviction) {
                result.first_evicted_packet_pts_100ns = evicted.pts;
                result.first_evicted_packet_frames = evicted.frame_count;
            }
            result.queue_limit_eviction = true;
            ++result.queue_evicted_packets;
            const uint64_t packet_frames = static_cast<uint64_t>(duration_frames(evicted));
            const uint64_t already_accounted = (std::min)(packet_frames,
                (std::max)(evicted.mixer_late_frames_accounted,
                           evicted.mixer_consumed_frames_accounted));
            result.lost_frames += packet_frames - already_accounted;
            queue.bytes -= queue.packets.front().buffer.size();
            queue.packets.pop_front();
            ++stats_.dropped_packets;
            ++result.dropped_packets;
        }
        result.accepted = queue.bytes <= kMaxBufferedBytes && !queue.packets.empty();
        if (!result.accepted && result.dropped_packets == 0) {
            ++stats_.rejected_packets;
            result.rejected = true;
        }
        latest_end_ = (std::max)(latest_end_, end);
        capture_queue_stats(queue, result.queue_packets_after, result.queue_bytes_after,
                            result.queue_duration_after_100ns);
        if (result.dropped_packets != 0 && result.accepted) {
            // The newly inserted packet may itself have been the oldest when
            // timestamps arrived out of order. Confirm it remains queued.
            result.accepted = std::any_of(queue.packets.begin(), queue.packets.end(),
                [packet_bytes, start](const AudioPacket& queued) {
                    return queued.buffer.size() == packet_bytes && to_frame(queued.pts) == start;
                });
        }
        return result;
    }

    std::optional<MixedAudioBlock> take(bool flush = false) {
        MixedAudioBlock block;
        if (!take_into(block, flush)) return std::nullopt;
        return block;
    }

    // Caller-owned forms let a producer reuse the output vector or compare an
    // inline fixed-size block without changing the mix/timeline algorithm.
    bool take_into(MixedAudioBlock& block, bool flush = false) {
        if (!initialized_) return false;
        const int64_t block_end = next_frame_ + kBlockFrames;
        if (!flush && latest_end_ < block_end + kReorderFrames) return false;
        if (flush && next_frame_ >= latest_end_) return false;

        populate_block(block, next_frame_, block_end);

        emitted_ = true;
        next_frame_ = block_end;
        discard_consumed(microphone_, next_frame_);
        discard_consumed(loopback_, next_frame_);
        if (next_frame_ >= latest_end_) {
            initialized_ = false;
            emitted_ = false;
        }
        return true;
    }

    template <typename SampleStorage>
    bool take_into(BasicMixedAudioBlock<SampleStorage>& block, bool flush = false) {
        if (!initialized_) return false;
        const int64_t block_end = next_frame_ + kBlockFrames;
        if (!flush && latest_end_ < block_end + kReorderFrames) return false;
        if (flush && next_frame_ >= latest_end_) return false;

        populate_block(block, next_frame_, block_end);

        emitted_ = true;
        next_frame_ = block_end;
        discard_consumed(microphone_, next_frame_);
        discard_consumed(loopback_, next_frame_);
        if (next_frame_ >= latest_end_) {
            initialized_ = false;
            emitted_ = false;
        }
        return true;
    }

    // Emit complete 10 ms blocks through the caller's safe common-clock
    // watermark. The caller keeps a reorder margin so normally late WASAPI
    // packets can still be mixed before silence is committed to output.
    std::optional<MixedAudioBlock> take_until(int64_t watermark_pts_100ns) {
        MixedAudioBlock block;
        if (!take_until_into(watermark_pts_100ns, block)) return std::nullopt;
        return block;
    }

    bool take_until_into(int64_t watermark_pts_100ns, MixedAudioBlock& block) {
        if (!timeline_started_ || watermark_pts_100ns < 0) return false;
        const int64_t watermark_frame = to_frame(watermark_pts_100ns);
        const int64_t block_end = next_frame_ + kBlockFrames;
        if (block_end > watermark_frame) return false;

        populate_block(block, next_frame_, block_end);

        if (!block.has_source_audio) {
            ++stats_.generated_silence_blocks;
            stats_.generated_silence_frames += kBlockFrames;
        }
        emitted_ = true;
        next_frame_ = block_end;
        discard_consumed(microphone_, next_frame_);
        discard_consumed(loopback_, next_frame_);
        initialized_ = true;
        return true;
    }

    template <typename SampleStorage>
    bool take_until_into(int64_t watermark_pts_100ns,
                         BasicMixedAudioBlock<SampleStorage>& block) {
        if (!timeline_started_ || watermark_pts_100ns < 0) return false;
        const int64_t watermark_frame = to_frame(watermark_pts_100ns);
        const int64_t block_end = next_frame_ + kBlockFrames;
        if (block_end > watermark_frame) return false;

        populate_block(block, next_frame_, block_end);
        if (!block.has_source_audio) {
            ++stats_.generated_silence_blocks;
            stats_.generated_silence_frames += kBlockFrames;
        }
        emitted_ = true;
        next_frame_ = block_end;
        discard_consumed(microphone_, next_frame_);
        discard_consumed(loopback_, next_frame_);
        initialized_ = true;
        return true;
    }

    // Adaptive interleave variant: the complete PCM block must fit both the
    // common-clock watermark and the coordinator's bounded audio admission
    // horizon before the mixer consumes source packets or advances its clock.
    std::optional<MixedAudioBlock> take_until(int64_t watermark_pts_100ns,
                                              int64_t admission_limit_100ns) {
        if (!timeline_started_ || watermark_pts_100ns < 0 ||
            admission_limit_100ns < 0) return std::nullopt;
        const int64_t block_end = next_frame_ + kBlockFrames;
        if (frames_to_pts(block_end) > admission_limit_100ns) return std::nullopt;
        return take_until(watermark_pts_100ns);
    }

    template <typename SampleStorage>
    bool take_until_into(int64_t watermark_pts_100ns, int64_t admission_limit_100ns,
                         BasicMixedAudioBlock<SampleStorage>& block) {
        if (!timeline_started_ || watermark_pts_100ns < 0 ||
            admission_limit_100ns < 0) return false;
        const int64_t block_end = next_frame_ + kBlockFrames;
        if (frames_to_pts(block_end) > admission_limit_100ns) return false;
        return take_until_into(watermark_pts_100ns, block);
    }

    AudioMixerStats stats() const {
        AudioMixerStats result = stats_;
        result.microphone_packets = microphone_.packets.size();
        result.loopback_packets = loopback_.packets.size();
        result.microphone_bytes = microphone_.bytes;
        result.loopback_bytes = loopback_.bytes;
        return result;
    }

    int64_t next_block_pts_100ns() const {
        return frames_to_pts(next_frame_);
    }

    void reset() {
        microphone_ = {};
        loopback_ = {};
        next_frame_ = 0;
        latest_end_ = 0;
        initialized_ = false;
        timeline_started_ = false;
        emitted_ = false;
        stats_ = {};
    }

private:
    template <typename SampleStorage>
    void populate_block(BasicMixedAudioBlock<SampleStorage>& block,
                        int64_t block_start, int64_t block_end) {
        block.pts = frames_to_pts(block_start);
        block.frames = kBlockFrames;
        if constexpr (std::is_same_v<SampleStorage, std::vector<float>>) {
            block.stereo.assign(kMixedAudioSamplesPerBlock, 0.0f);
        } else {
            block.stereo.fill(0.0f);
        }
        block.has_source_audio = mix_source(microphone_.packets, block,
                                             block_start, block_end, true);
        block.has_source_audio = mix_source(loopback_.packets, block,
                                             block_start, block_end, false) ||
                                 block.has_source_audio;
        limit(block.stereo);
    }

    struct PacketQueue {
        std::deque<AudioPacket> packets;
        size_t bytes = 0;
    };

    static int64_t to_frame(int64_t pts) {
        return static_cast<int64_t>(std::llround(
            static_cast<long double>((std::max)(int64_t{0}, pts)) * kOutputRate /
            10'000'000.0L));
    }
    static int64_t frames_to_pts(int64_t frame) {
        return static_cast<int64_t>(std::llround(
            static_cast<long double>(frame) * 10'000'000.0L / kOutputRate));
    }
    static bool valid(const AudioPacket& packet) {
        if (packet.sample_rate != kOutputRate || packet.channels == 0 ||
            (packet.bits_per_sample != 16 && !(packet.bits_per_sample == 32 && packet.is_float))) return false;
        const size_t bytes_per_frame = static_cast<size_t>(packet.channels) *
                                       (packet.bits_per_sample / 8);
        return packet.frame_count > 0 && bytes_per_frame != 0 &&
            static_cast<size_t>(packet.frame_count) <=
                (std::numeric_limits<size_t>::max)() / bytes_per_frame &&
            packet.buffer.size() >= static_cast<size_t>(packet.frame_count) * bytes_per_frame;
    }
    static int64_t duration_frames(const AudioPacket& packet) {
        return static_cast<int64_t>(std::llround(
            static_cast<long double>(packet.frame_count) * kOutputRate /
            packet.sample_rate));
    }
    static float read_sample(const AudioPacket& packet, size_t frame, size_t channel) {
        channel = (std::min)(channel, static_cast<size_t>(packet.channels - 1));
        const size_t index = frame * packet.channels + channel;
        if (packet.bits_per_sample == 32 && packet.is_float) {
            float value = 0.0f;
            std::memcpy(&value, packet.buffer.data() + index * sizeof(float), sizeof(float));
            return std::clamp(value, -1.0f, 1.0f);
        }
        int16_t value = 0;
        std::memcpy(&value, packet.buffer.data() + index * sizeof(int16_t), sizeof(int16_t));
        return static_cast<float>(value) / 32768.0f;
    }
    template <typename SampleStorage>
    static bool mix_source(std::deque<AudioPacket>& packets,
                           BasicMixedAudioBlock<SampleStorage>& block,
                           int64_t block_start, int64_t block_end, bool microphone) {
        bool has_source_audio = false;
        for (const auto& packet : packets) {
            const int64_t packet_start = to_frame(packet.pts);
            const int64_t packet_end = packet_start + duration_frames(packet);
            const int64_t begin = (std::max)(block_start, packet_start);
            const int64_t end = (std::min)(block_end, packet_end);
            if (end <= begin) continue;
            has_source_audio = true;
            const float gain = microphone ? 1.0f : 0.50f; // keep speech foregrounded
            for (int64_t frame = begin; frame < end; ++frame) {
                const size_t in_frame = static_cast<size_t>(frame - packet_start);
                const size_t out = static_cast<size_t>(frame - block_start) * 2;
                block.stereo[out] += read_sample(packet, in_frame, 0) * gain;
                block.stereo[out + 1] += read_sample(packet, in_frame,
                    packet.channels > 1 ? 1 : 0) * gain;
            }
        }
        return has_source_audio;
    }
    static int64_t queued_duration_frames(const PacketQueue& queue) {
        if (queue.packets.empty()) return 0;
        const int64_t start = to_frame(queue.packets.front().pts);
        int64_t end = start;
        for (const auto& packet : queue.packets) {
            end = (std::max)(end, to_frame(packet.pts) + duration_frames(packet));
        }
        return (std::max)(int64_t{0}, end - start);
    }
    static bool within_limits(const PacketQueue& queue) {
        return queue.packets.size() <= kMaxBufferedPackets &&
            queue.bytes <= kMaxBufferedBytes &&
            queued_duration_frames(queue) <= kMaxBufferedFrames;
    }
    static int64_t queued_duration_100ns(const PacketQueue& queue) {
        const int64_t frames = queued_duration_frames(queue);
        return frames * 10'000'000LL / kOutputRate;
    }
    static void capture_queue_stats(const PacketQueue& queue, size_t& packets,
                                    size_t& bytes, int64_t& duration_100ns) {
        packets = queue.packets.size();
        bytes = queue.bytes;
        duration_100ns = queued_duration_100ns(queue);
    }
    void update_high_water(const PacketQueue& queue, bool microphone) {
        const size_t packets = queue.packets.size();
        const int64_t duration = queued_duration_100ns(queue);
        if (microphone) {
            stats_.microphone_high_water_packets = (std::max)(stats_.microphone_high_water_packets, packets);
            stats_.microphone_high_water_bytes = (std::max)(stats_.microphone_high_water_bytes, queue.bytes);
            stats_.microphone_high_water_duration_100ns =
                (std::max)(stats_.microphone_high_water_duration_100ns, duration);
        } else {
            stats_.loopback_high_water_packets = (std::max)(stats_.loopback_high_water_packets, packets);
            stats_.loopback_high_water_bytes = (std::max)(stats_.loopback_high_water_bytes, queue.bytes);
            stats_.loopback_high_water_duration_100ns =
                (std::max)(stats_.loopback_high_water_duration_100ns, duration);
        }
    }
    static void discard_consumed(PacketQueue& queue, int64_t frame) {
        for (auto& packet : queue.packets) {
            const int64_t packet_start = to_frame(packet.pts);
            const int64_t consumed = (std::clamp)(frame - packet_start,
                int64_t{0}, duration_frames(packet));
            packet.mixer_consumed_frames_accounted = (std::max)(
                packet.mixer_consumed_frames_accounted, static_cast<uint64_t>(consumed));
        }
        while (!queue.packets.empty() && to_frame(queue.packets.front().pts) +
               duration_frames(queue.packets.front()) <= frame) {
            queue.bytes -= queue.packets.front().buffer.size();
            queue.packets.pop_front();
        }
    }
    template <typename SampleStorage>
    static void limit(SampleStorage& samples) {
        constexpr float start = 0.82f;
        constexpr float knee = 0.12f;
        for (float& sample : samples) {
            const float magnitude = std::fabs(sample);
            if (magnitude > start) {
                const float compressed = start + knee *
                    (1.0f - std::exp(-(magnitude - start) / knee));
                sample = std::copysign((std::min)(compressed, 0.97f), sample);
            }
        }
    }

    PacketQueue microphone_;
    PacketQueue loopback_;
    AudioMixerStats stats_;
    int64_t next_frame_ = 0;
    int64_t latest_end_ = 0;
    bool initialized_ = false;
    bool timeline_started_ = false;
    bool emitted_ = false;
};

} // namespace sr
