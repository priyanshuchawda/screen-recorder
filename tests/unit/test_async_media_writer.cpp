#include <atomic>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "storage/async_media_writer.h"

using namespace std::chrono_literals;

namespace {
using Writer = sr::AsyncMediaWriter<int>;
using Packet = sr::MediaPacket<int>;

Packet make_packet(int value, uint64_t bytes = 4) {
    return {sr::MediaStream::Video, value, bytes,
            static_cast<int64_t>(value) * 100'000, 100'000};
}
} // namespace

TEST(AsyncMediaWriterTest, DrainsAllAcceptedPacketsBeforeFinishReturns) {
    Writer writer({4, 64, 50'000'000});
    std::mutex mutex;
    std::vector<int> written;
    ASSERT_TRUE(writer.start([&](Writer::Packet& packet) {
        std::lock_guard lock(mutex);
        written.push_back(packet.payload);
        return true;
    }));
    for (int i = 0; i < 4; ++i) {
        EXPECT_EQ(writer.enqueue(make_packet(i)), sr::MediaQueueResult::Accepted);
    }
    EXPECT_TRUE(writer.finish());
    EXPECT_EQ(writer.snapshot().samples_accepted, 4u);
    EXPECT_EQ(writer.snapshot().samples_written, 4u);
    ASSERT_EQ(written.size(), 4u);
    for (int i = 0; i < 4; ++i) EXPECT_EQ(written[i], i);
}

TEST(AsyncMediaWriterTest, BlockedAudioStaysInBoundedQueueUntilVideoConfigurationIsWritten) {
    Writer writer({4, 64, 50'000'000});
    std::mutex mutex;
    std::vector<sr::MediaStream> written;
    std::promise<void> video_written;
    ASSERT_TRUE(writer.start([&](Writer::Packet& item) {
        std::lock_guard lock(mutex);
        written.push_back(item.stream);
        if (item.stream == sr::MediaStream::Video) video_written.set_value();
        return true;
    }));
    writer.block_stream(sr::MediaStream::Audio);
    ASSERT_EQ(writer.enqueue({sr::MediaStream::Audio, 1, 4, 0, 100'000}),
              sr::MediaQueueResult::Accepted);
    ASSERT_EQ(writer.enqueue({sr::MediaStream::Video, 2, 4, 0, 100'000}),
              sr::MediaQueueResult::Accepted);
    ASSERT_EQ(video_written.get_future().wait_for(2s), std::future_status::ready);
    writer.unblock_stream(sr::MediaStream::Audio);
    ASSERT_TRUE(writer.finish());
    ASSERT_EQ(written.size(), 2u);
    EXPECT_EQ(written[0], sr::MediaStream::Video);
    EXPECT_EQ(written[1], sr::MediaStream::Audio);
}

TEST(AsyncMediaWriterTest, DelayedWriterAppliesByteAndPacketBackpressure) {
    Writer writer({2, 8, 50'000'000});
    std::promise<void> entered;
    std::promise<void> unblock;
    auto release = unblock.get_future().share();
    std::atomic<bool> first_call{true};
    ASSERT_TRUE(writer.start([&](Writer::Packet&) {
        if (first_call.exchange(false)) {
            entered.set_value();
            release.wait();
        }
        return true;
    }));
    ASSERT_EQ(writer.enqueue(make_packet(0)), sr::MediaQueueResult::Accepted);
    ASSERT_EQ(entered.get_future().wait_for(2s), std::future_status::ready);
    EXPECT_EQ(writer.enqueue(make_packet(1)), sr::MediaQueueResult::Accepted);
    EXPECT_EQ(writer.enqueue(make_packet(2)), sr::MediaQueueResult::Accepted);
    EXPECT_EQ(writer.enqueue(make_packet(3)), sr::MediaQueueResult::PacketLimit);
    const auto blocked = writer.snapshot();
    EXPECT_EQ(blocked.queue.packet_count, 2u);
    EXPECT_LE(blocked.queue.queued_bytes, 8u);
    unblock.set_value();
    EXPECT_TRUE(writer.finish());
    EXPECT_EQ(writer.snapshot().samples_written, 3u);
}

TEST(AsyncMediaWriterTest, ActivePacketCapacityRemainsReservedDuringBlockingWrite) {
    Writer writer({4, 100, 50'000'000, 100});
    std::promise<void> entered;
    std::promise<void> unblock;
    auto release = unblock.get_future().share();
    ASSERT_TRUE(writer.start([&](Writer::Packet&) {
        entered.set_value();
        release.wait();
        return true;
    }));
    Packet active = make_packet(1, 20);
    active.allocated_bytes = 80;
    ASSERT_EQ(writer.enqueue(std::move(active)), sr::MediaQueueResult::Accepted);
    ASSERT_EQ(entered.get_future().wait_for(2s), std::future_status::ready);
    Packet over_budget = make_packet(2, 20);
    over_budget.allocated_bytes = 21;
    EXPECT_EQ(writer.enqueue(std::move(over_budget)), sr::MediaQueueResult::ByteLimit);
    EXPECT_EQ(writer.snapshot().queue.active_allocated_bytes, 80u);
    unblock.set_value();
    EXPECT_TRUE(writer.finish());
}

TEST(AsyncMediaWriterTest, WriteFailureIsTerminalAndAccountsDiscardedPackets) {
    Writer writer({4, 64, 50'000'000});
    std::promise<void> entered;
    std::promise<void> unblock;
    auto release = unblock.get_future().share();
    std::atomic<unsigned> calls{0};
    std::atomic<bool> teardown_called{false};
    ASSERT_TRUE(writer.start([&](Writer::Packet&) {
        const unsigned call = calls.fetch_add(1);
        if (call == 0) {
            entered.set_value();
            release.wait();
            return false;
        }
        return true;
    }, {}, [&] { teardown_called.store(true); }));
    ASSERT_EQ(writer.enqueue(make_packet(0)), sr::MediaQueueResult::Accepted);
    ASSERT_EQ(entered.get_future().wait_for(2s), std::future_status::ready);
    ASSERT_EQ(writer.enqueue(make_packet(1)), sr::MediaQueueResult::Accepted);
    ASSERT_EQ(writer.enqueue(make_packet(2)), sr::MediaQueueResult::Accepted);
    unblock.set_value();
    EXPECT_FALSE(writer.finish());
    const auto snapshot = writer.snapshot();
    EXPECT_TRUE(snapshot.failed);
    EXPECT_EQ(snapshot.write_failures, 1u);
    EXPECT_EQ(snapshot.samples_accepted, 3u);
    EXPECT_EQ(snapshot.samples_written, 0u);
    EXPECT_EQ(snapshot.queue.discarded_packets, 2u);
    EXPECT_TRUE(teardown_called.load());
}

TEST(AsyncMediaWriterTest, ConcurrentFinishAndAbortSerializeWorkerJoin) {
    Writer writer({4, 64, 50'000'000});
    std::promise<void> entered;
    std::promise<void> unblock;
    auto release = unblock.get_future().share();
    ASSERT_TRUE(writer.start([&](Writer::Packet&) {
        entered.set_value();
        release.wait();
        return true;
    }));
    ASSERT_EQ(writer.enqueue(make_packet(1)), sr::MediaQueueResult::Accepted);
    ASSERT_EQ(entered.get_future().wait_for(2s), std::future_status::ready);
    auto finish = std::async(std::launch::async, [&] { return writer.finish(); });
    auto abort = std::async(std::launch::async, [&] { writer.abort(); });
    unblock.set_value();
    EXPECT_EQ(finish.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(abort.wait_for(2s), std::future_status::ready);
    (void)finish.get();
    abort.get();
}

TEST(AsyncMediaWriterTest, WorkerSetupFailureDiscardsQueuedMedia) {
    Writer writer({4, 64, 50'000'000});
    std::atomic<bool> teardown_called{false};
    EXPECT_FALSE(writer.start([](Writer::Packet&) { return true; }, [] { return false; },
                              [&] { teardown_called.store(true); }));
    EXPECT_FALSE(writer.finish());
    const auto snapshot = writer.snapshot();
    EXPECT_TRUE(snapshot.failed);
    EXPECT_TRUE(teardown_called.load());
    EXPECT_EQ(snapshot.samples_accepted, 0u);
    EXPECT_EQ(snapshot.samples_written, 0u);
}

TEST(AsyncMediaWriterTest, DrainDeadlineDiscardsQueuedPacketsButWaitsForActiveWriteOwnership) {
    Writer writer({4, 64, 50'000'000});
    std::promise<void> entered;
    std::promise<void> unblock;
    auto release = unblock.get_future().share();
    std::atomic<unsigned> calls{0};
    ASSERT_TRUE(writer.start([&](Writer::Packet&) {
        if (calls.fetch_add(1) == 0) {
            entered.set_value();
            release.wait();
        }
        return true;
    }));
    ASSERT_EQ(writer.enqueue(make_packet(0)), sr::MediaQueueResult::Accepted);
    ASSERT_EQ(entered.get_future().wait_for(2s), std::future_status::ready);
    ASSERT_EQ(writer.enqueue(make_packet(1)), sr::MediaQueueResult::Accepted);
    ASSERT_EQ(writer.enqueue(make_packet(2)), sr::MediaQueueResult::Accepted);

    auto finish = std::async(std::launch::async, [&] {
        return writer.finish(20ms);
    });
    const auto deadline = std::chrono::steady_clock::now() + 2s;
    while (!writer.snapshot().drain_timed_out && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(1ms);
    }
    ASSERT_TRUE(writer.snapshot().drain_timed_out);
    const auto timed_out = writer.snapshot();
    EXPECT_TRUE(timed_out.queue.closed);
    EXPECT_EQ(timed_out.queue.packet_count, 0u);
    EXPECT_EQ(timed_out.queue.discarded_packets, 2u);
    EXPECT_EQ(finish.wait_for(0ms), std::future_status::timeout);

    unblock.set_value();
    EXPECT_EQ(finish.wait_for(2s), std::future_status::ready);
    EXPECT_FALSE(finish.get());
    const auto final = writer.snapshot();
    EXPECT_EQ(final.samples_written, 1u);
    EXPECT_EQ(final.queue.discarded_packets, 2u);
    EXPECT_EQ(final.samples_accepted, 3u);
}

