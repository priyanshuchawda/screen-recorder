#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <thread>
#include <vector>

#include "streaming/ffmpeg_flv_sink.h"

namespace sr {
namespace {

#ifdef _WIN32
using SocketHandle = SOCKET;
using SocketLength = int;
constexpr SocketHandle kInvalidSocket = INVALID_SOCKET;
constexpr int kShutdownBoth = SD_BOTH;

bool socket_call_failed(int result) { return result == SOCKET_ERROR; }
void close_socket(SocketHandle socket) { closesocket(socket); }
#else
using SocketHandle = int;
using SocketLength = socklen_t;
constexpr SocketHandle kInvalidSocket = -1;
constexpr int kShutdownBoth = SHUT_RDWR;

bool socket_call_failed(int result) { return result < 0; }
void close_socket(SocketHandle socket) { ::close(socket); }
#endif

EncodedTrackFormat make_video(EncodedFraming framing = EncodedFraming::H264Avcc) {
    EncodedTrackFormat format;
    format.kind = EncodedTrackKind::Video;
    format.codec = EncodedCodec::H264;
    format.framing = framing;
    format.codec_data = std::make_shared<const std::vector<std::byte>>(
        std::vector<std::byte>{
            std::byte{0x01}, std::byte{0x42}, std::byte{0xc0}, std::byte{0x1e},
            std::byte{0xff}, std::byte{0xe1}, std::byte{0x00}, std::byte{0x09},
            std::byte{0x67}, std::byte{0x42}, std::byte{0xc0}, std::byte{0x1e},
            std::byte{0xd9}, std::byte{0x01}, std::byte{0x40}, std::byte{0x7b},
            std::byte{0x20}, std::byte{0x01}, std::byte{0x00}, std::byte{0x04},
            std::byte{0x68}, std::byte{0xce}, std::byte{0x3c}, std::byte{0x80}});
    format.width = 1280;
    format.height = 720;
    format.frame_rate_num = 30;
    format.frame_rate_den = 1;
    return format;
}

std::filesystem::path temporary_flv_path() {
    static std::atomic<uint64_t> sequence{0};
    return std::filesystem::temp_directory_path() /
        ("sr_sink_accounting_" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) + "_" +
         std::to_string(sequence.fetch_add(1, std::memory_order_relaxed)) + ".flv");
}

class StalledRtmpPeer {
public:
    explicit StalledRtmpPeer(bool disconnect_after_accept = false)
        : disconnect_after_accept_(disconnect_after_accept) {
#ifdef _WIN32
        socket_layer_started_ = WSAStartup(MAKEWORD(2, 2), &wsa_data_) == 0;
#else
        socket_layer_started_ = true;
#endif
    }
    ~StalledRtmpPeer() { stop(); }
    StalledRtmpPeer(const StalledRtmpPeer&) = delete;
    StalledRtmpPeer& operator=(const StalledRtmpPeer&) = delete;

    bool start() {
        if (!socket_layer_started_) return false;
        listener_ = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == kInvalidSocket) return false;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = 0;
        if (socket_call_failed(bind(listener_, reinterpret_cast<const sockaddr*>(&address), sizeof(address))) ||
            socket_call_failed(listen(listener_, 1))) return false;
        SocketLength length = sizeof(address);
        if (socket_call_failed(getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length)))
            return false;
        port_ = ntohs(address.sin_port);
        worker_ = std::thread([this] {
            fd_set readable;
            timeval poll_timeout{0, 50'000};
            while (!stopping_.load(std::memory_order_acquire)) {
                FD_ZERO(&readable);
                FD_SET(listener_, &readable);
                timeval timeout = poll_timeout;
#ifdef _WIN32
                const int ready = select(0, &readable, nullptr, nullptr, &timeout);
#else
                const int ready = select(listener_ + 1, &readable, nullptr, nullptr, &timeout);
#endif
                if (socket_call_failed(ready)) return;
                if (ready == 0) continue;
                client_ = accept(listener_, nullptr, nullptr);
                if (client_ == kInvalidSocket) return;
                client_accepted_.store(true, std::memory_order_release);
                if (disconnect_after_accept_) {
                    shutdown(client_, kShutdownBoth);
                    close_socket(client_);
                    client_ = kInvalidSocket;
                    return;
                }
                // Deliberately never complete the RTMP handshake or read data.
                while (!stopping_.load(std::memory_order_acquire))
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                shutdown(client_, kShutdownBoth);
                close_socket(client_);
                client_ = kInvalidSocket;
                return;
            }
        });
        return true;
    }

    std::string url() const {
        return "rtmp://127.0.0.1:" + std::to_string(port_) + "/live/test";
    }
    bool client_accepted() const noexcept {
        return client_accepted_.load(std::memory_order_acquire);
    }

    void stop() noexcept {
        stopping_.store(true, std::memory_order_release);
        if (worker_.joinable()) worker_.join();
        if (listener_ != kInvalidSocket) {
            close_socket(listener_);
            listener_ = kInvalidSocket;
        }
#ifdef _WIN32
        if (socket_layer_started_) {
            WSACleanup();
            socket_layer_started_ = false;
        }
#endif
    }

private:
#ifdef _WIN32
    WSADATA wsa_data_{};
#endif
    SocketHandle listener_ = kInvalidSocket;
    SocketHandle client_ = kInvalidSocket;
    uint16_t port_ = 0;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> client_accepted_{false};
    bool socket_layer_started_ = false;
    bool disconnect_after_accept_ = false;
    std::thread worker_;
};

EncodedPacket make_packet(EncodedTrackKind kind, uint64_t sequence, int64_t pts,
                          int64_t duration, std::vector<std::byte> payload,
                          bool keyframe = false) {
    EncodedPacket packet;
    packet.kind = kind;
    packet.codec = kind == EncodedTrackKind::Video ? EncodedCodec::H264
                                                   : EncodedCodec::AacLc;
    packet.pts_100ns = pts;
    packet.dts_100ns = pts;
    packet.duration_100ns = duration;
    packet.keyframe = keyframe;
    packet.sequence = sequence;
    packet.payload = std::make_shared<const std::vector<std::byte>>(std::move(payload));
    return packet;
}

EncodedTrackFormat make_audio(EncodedFraming framing = EncodedFraming::AacRaw) {
    EncodedTrackFormat format;
    format.kind = EncodedTrackKind::Audio;
    format.codec = EncodedCodec::AacLc;
    format.framing = framing;
    format.codec_data = std::make_shared<const std::vector<std::byte>>(
        std::vector<std::byte>{std::byte{0x11}, std::byte{0x90}});
    format.sample_rate = 48'000;
    format.channels = 2;
    return format;
}

TEST(FfmpegFlvSink, AcceptsOnlyMuxerReadyH264AndAacFraming) {
    EXPECT_TRUE(FfmpegFlvSink::supports(make_video(), make_audio()));
    EXPECT_FALSE(FfmpegFlvSink::supports(
        make_video(EncodedFraming::H264AnnexB), make_audio()));
    EXPECT_FALSE(FfmpegFlvSink::supports(
        make_video(), make_audio(EncodedFraming::AacAdts)));
}

TEST(FfmpegFlvSink, RejectsInvalidConfigurationBeforeOpeningOutput) {
    FfmpegFlvSink sink("C:/this-path-must-not-be-created.flv");
    auto video = make_video(EncodedFraming::H264AnnexB);
    EXPECT_FALSE(sink.configure(video, make_audio()));
    EXPECT_FALSE(sink.finalize());
}

TEST(FfmpegFlvSink, RejectsZeroQueueBudget) {
    FfmpegFlvSink sink("C:/this-path-must-not-be-created.flv", 0);
    EXPECT_FALSE(sink.configure(make_video(), make_audio()));
}

TEST(FfmpegFlvSink, SuccessfulFinalizeReconcilesEveryAcceptedPacket) {
    const auto path = temporary_flv_path();
    FfmpegFlvSink sink(path.string());
    ASSERT_TRUE(sink.configure(make_video(), make_audio())) << sink.last_error();

    const auto video = make_packet(EncodedTrackKind::Video, 0, 0, 333'333,
        {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{2},
         std::byte{0x65}, std::byte{0x88}}, true);
    const auto audio = make_packet(EncodedTrackKind::Audio, 0, 0, 213'333,
        {std::byte{0x21}, std::byte{0x10}});
    ASSERT_EQ(sink.submit(video), EncodedSinkResult::Accepted);
    ASSERT_EQ(sink.submit(audio), EncodedSinkResult::Accepted);
    ASSERT_TRUE(sink.finalize()) << sink.last_error();

    sink.abort(); // Abort after successful finalization must remain idempotent.
    const auto state = sink.snapshot();
    EXPECT_TRUE(state.transport_finalized_cleanly());
    EXPECT_TRUE(state.reconciles());
    EXPECT_EQ(state.video.accepted, 1u);
    EXPECT_EQ(state.video.muxed, 1u);
    EXPECT_EQ(state.audio.accepted, 1u);
    EXPECT_EQ(state.audio.muxed, 1u);
    EXPECT_EQ(state.pending_bytes, 0u);
    EXPECT_GT(state.pending_bytes_high_watermark, 0u);
    EXPECT_GT(state.pending_packets_high_watermark, 0u);
    EXPECT_TRUE(std::filesystem::exists(path));
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(FfmpegFlvSink, AbortAccountsAcceptedPacketsAsMuxedOrAbandoned) {
    const auto path = temporary_flv_path();
    FfmpegFlvSink sink(path.string());
    ASSERT_TRUE(sink.configure(make_video(), make_audio())) << sink.last_error();
    ASSERT_EQ(sink.submit(make_packet(EncodedTrackKind::Video, 0, 0, 333'333,
        {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{2},
         std::byte{0x65}, std::byte{0x88}}, true)), EncodedSinkResult::Accepted);
    ASSERT_EQ(sink.submit(make_packet(EncodedTrackKind::Audio, 0, 0, 213'333,
        {std::byte{0x21}, std::byte{0x10}})), EncodedSinkResult::Accepted);

    sink.abort();
    const auto state = sink.snapshot();
    EXPECT_TRUE(state.aborted);
    EXPECT_FALSE(state.transport_finalized_cleanly());
    EXPECT_TRUE(state.reconciles());
    EXPECT_EQ(state.video.accepted, state.video.muxed + state.video.abandoned);
    EXPECT_EQ(state.audio.accepted, state.audio.muxed + state.audio.abandoned);
    EXPECT_EQ(state.video.queued + state.video.in_flight, 0u);
    EXPECT_EQ(state.audio.queued + state.audio.in_flight, 0u);
    EXPECT_EQ(state.pending_bytes, 0u);
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}

TEST(FfmpegFlvSink, ConcurrentFinalizeAndAbortRemainAccounted) {
    for (uint64_t iteration = 0; iteration < 4; ++iteration) {
        const auto path = temporary_flv_path();
        FfmpegFlvSink sink(path.string());
        ASSERT_TRUE(sink.configure(make_video(), make_audio())) << sink.last_error();
        ASSERT_EQ(sink.submit(make_packet(EncodedTrackKind::Video, 0, 0, 333'333,
            {std::byte{0}, std::byte{0}, std::byte{0}, std::byte{2},
             std::byte{0x65}, std::byte{0x88}}, true)), EncodedSinkResult::Accepted);
        ASSERT_EQ(sink.submit(make_packet(EncodedTrackKind::Audio, 0, 0, 213'333,
            {std::byte{0x21}, std::byte{0x10}})), EncodedSinkResult::Accepted);

        std::thread finalizer([&] { (void)sink.finalize(); });
        std::thread canceller([&] { sink.abort(); });
        finalizer.join();
        canceller.join();

        const auto state = sink.snapshot();
        EXPECT_TRUE(state.reconciles());
        EXPECT_EQ(state.video.queued + state.video.in_flight, 0u);
        EXPECT_EQ(state.audio.queued + state.audio.in_flight, 0u);
        EXPECT_EQ(state.pending_bytes, 0u);
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
    }
}

TEST(FfmpegFlvSink, StalledLocalRtmpHandshakeHonorsStartupDeadline) {
    StalledRtmpPeer peer;
    ASSERT_TRUE(peer.start());
    FfmpegFlvSinkOptions options;
    options.startup_timeout = std::chrono::milliseconds(250);
    options.network_io_timeout = std::chrono::seconds(5);
    options.cancellation_grace = std::chrono::milliseconds(500);
    FfmpegFlvSink sink(peer.url(), options);

    const auto started = std::chrono::steady_clock::now();
    EXPECT_FALSE(sink.configure(make_video(), make_audio()));
    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_LT(elapsed, std::chrono::seconds(2));
    EXPECT_FALSE(sink.last_error().empty());
    const auto state = sink.snapshot();
    EXPECT_TRUE(state.finished);
    EXPECT_FALSE(state.open);
    EXPECT_TRUE(state.failed);
    EXPECT_TRUE(state.reconciles());
    peer.stop();
}

TEST(FfmpegFlvSink, DisconnectedLocalRtmpPeerFailsStartupPromptly) {
    StalledRtmpPeer peer(true);
    ASSERT_TRUE(peer.start());
    FfmpegFlvSinkOptions options;
    options.startup_timeout = std::chrono::seconds(2);
    options.network_io_timeout = std::chrono::seconds(2);
    options.cancellation_grace = std::chrono::milliseconds(500);
    FfmpegFlvSink sink(peer.url(), options);

    const auto started = std::chrono::steady_clock::now();
    EXPECT_FALSE(sink.configure(make_video(), make_audio()));
    EXPECT_LT(std::chrono::steady_clock::now() - started, std::chrono::seconds(2));
    EXPECT_FALSE(sink.last_error().empty());
    const auto state = sink.snapshot();
    EXPECT_TRUE(state.finished);
    EXPECT_FALSE(state.open);
    EXPECT_TRUE(state.failed);
    EXPECT_TRUE(state.reconciles());
    peer.stop();
}

TEST(FfmpegFlvSink, RequestCancelInterruptsHandshakeWithoutJoiningCaller) {
    StalledRtmpPeer peer;
    ASSERT_TRUE(peer.start());
    FfmpegFlvSinkOptions options;
    options.startup_timeout = std::chrono::seconds(10);
    options.network_io_timeout = std::chrono::seconds(10);
    options.cancellation_grace = std::chrono::seconds(1);
    FfmpegFlvSink sink(peer.url(), options);

    std::atomic<bool> configured{true};
    std::thread starter([&] { configured.store(sink.configure(make_video(), make_audio())); });
    const auto accept_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!peer.client_accepted() && std::chrono::steady_clock::now() < accept_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));

    const auto cancel_started = std::chrono::steady_clock::now();
    sink.request_cancel();
    const auto cancel_elapsed = std::chrono::steady_clock::now() - cancel_started;
    starter.join();

    EXPECT_TRUE(peer.client_accepted());
    EXPECT_LT(cancel_elapsed, std::chrono::milliseconds(100));
    EXPECT_FALSE(configured.load());
    const auto state = sink.snapshot();
    EXPECT_TRUE(state.finished);
    EXPECT_TRUE(state.aborted);
    EXPECT_TRUE(state.reconciles());
    peer.stop();
}

} // namespace
} // namespace sr
