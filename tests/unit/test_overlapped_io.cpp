#include "streaming/overlapped_io.h"

#include <atomic>
#include <string>

#include <gtest/gtest.h>

namespace sr {
namespace {

class OverlappedPipeReadTest : public ::testing::Test {
protected:
    void SetUp() override {
        static std::atomic<unsigned long> sequence{0};
        pipe_name_ = L"\\\\.\\pipe\\ScreenRecorder-OverlappedTest-" +
            std::to_wstring(GetCurrentProcessId()) + L"-" +
            std::to_wstring(sequence.fetch_add(1, std::memory_order_relaxed));

        server_ = CreateNamedPipeW(pipe_name_.c_str(),
            PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
            1, 4096, 4096, 0, nullptr);
        ASSERT_NE(server_, INVALID_HANDLE_VALUE);

        connect_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ASSERT_NE(connect_event_, nullptr);
        OVERLAPPED connect{};
        connect.hEvent = connect_event_;
        const BOOL connect_started = ConnectNamedPipe(server_, &connect);
        const DWORD connect_error = connect_started ? ERROR_SUCCESS : GetLastError();
        ASSERT_TRUE(connect_started || connect_error == ERROR_IO_PENDING ||
                    connect_error == ERROR_PIPE_CONNECTED);

        client_ = CreateFileW(pipe_name_.c_str(), GENERIC_WRITE, 0, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(client_, INVALID_HANDLE_VALUE);
        if (!connect_started && connect_error == ERROR_IO_PENDING) {
            ASSERT_EQ(WaitForSingleObject(connect_event_, 3000), WAIT_OBJECT_0);
            DWORD ignored = 0;
            ASSERT_TRUE(GetOverlappedResult(server_, &connect, &ignored, FALSE));
        }
        CloseHandle(connect_event_);
        connect_event_ = nullptr;
    }

    void TearDown() override {
        if (client_ != INVALID_HANDLE_VALUE) CloseHandle(client_);
        if (server_ != INVALID_HANDLE_VALUE) CloseHandle(server_);
        if (connect_event_) CloseHandle(connect_event_);
    }

    std::wstring pipe_name_;
    HANDLE server_ = INVALID_HANDLE_VALUE;
    HANDLE client_ = INVALID_HANDLE_VALUE;
    HANDLE connect_event_ = nullptr;
};

TEST_F(OverlappedPipeReadTest, CancellationWaitsUntilPendingReadIsReaped) {
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ASSERT_NE(event, nullptr);
    char buffer{};
    OVERLAPPED operation{};
    operation.hEvent = event;
    DWORD immediate_bytes = 0;
    EXPECT_FALSE(ReadFile(server_, &buffer, 1, &immediate_bytes, &operation));
    ASSERT_EQ(GetLastError(), ERROR_IO_PENDING);

    const auto completion = detail::cancel_and_reap(server_, operation);
    EXPECT_EQ(completion.kind, detail::OverlappedCompletionKind::Cancelled);
    EXPECT_EQ(completion.error, ERROR_OPERATION_ABORTED);
    EXPECT_EQ(WaitForSingleObject(event, 0), WAIT_OBJECT_0);
    CloseHandle(event);
}

TEST_F(OverlappedPipeReadTest, CompletionRaceReturnsCompletedReadInsteadOfAssumingCancellation) {
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    ASSERT_NE(event, nullptr);
    char buffer{};
    OVERLAPPED operation{};
    operation.hEvent = event;
    DWORD immediate_bytes = 0;
    EXPECT_FALSE(ReadFile(server_, &buffer, 1, &immediate_bytes, &operation));
    ASSERT_EQ(GetLastError(), ERROR_IO_PENDING);

    constexpr char marker = 'x';
    DWORD written = 0;
    ASSERT_TRUE(WriteFile(client_, &marker, 1, &written, nullptr));
    ASSERT_EQ(written, 1u);

    const auto completion = detail::cancel_and_reap(server_, operation);
    EXPECT_EQ(completion.kind, detail::OverlappedCompletionKind::Completed);
    EXPECT_EQ(completion.bytes, 1u);
    EXPECT_EQ(buffer, marker);
    CloseHandle(event);
}

} // namespace
} // namespace sr
