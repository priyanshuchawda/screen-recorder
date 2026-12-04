// test_fault_tolerance.cpp — Phase 7 unit tests
// Covers: T028 (disk space polling), T029 (exclusive file lock), T030 (orphan detection)

#include <gtest/gtest.h>
#include <windows.h>
#include <filesystem>
#include <atomic>
#include <chrono>
#include <cstring>
#include <thread>
#include <string>
#include <vector>

#include "storage/storage_manager.h"

namespace fs = std::filesystem;

// ============================================================================
// Helpers
// ============================================================================

static std::wstring make_temp_dir(const wchar_t* suffix) {
    wchar_t temp_base[MAX_PATH];
    GetTempPathW(MAX_PATH, temp_base);
    DWORD pid = GetCurrentProcessId();
    wchar_t dir[MAX_PATH];
    _snwprintf_s(dir, _countof(dir), _TRUNCATE, L"%s\\sr_ft_%u_%s", temp_base, pid, suffix);
    std::error_code ec;
    fs::create_directories(dir, ec);
    return dir;
}

static void remove_temp_dir(const std::wstring& dir) {
    std::error_code ec;
    fs::remove_all(dir, ec);
}

// ============================================================================
// T028 — Async disk space polling
// ============================================================================

// Test: callback fires when threshold is set above current free space (always-low)
TEST(DiskSpacePollingTest, CallbackFiresWhenBelowThreshold) {
    sr::StorageManager sm;

    std::atomic<int> call_count{ 0 };
    // Use UINT64_MAX as threshold — guaranteed to be "low" on any machine
    sm.startDiskSpacePolling(
        [&]() { call_count.fetch_add(1, std::memory_order_relaxed); },
        std::chrono::milliseconds(100),   // fast polling for test
        UINT64_MAX                         // always-low threshold
    );

    // Wait up to 2 seconds for at least 1 callback
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (call_count.load() == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    sm.stopDiskSpacePolling();
    EXPECT_GE(call_count.load(), 1) << "Low-disk callback should have fired at least once";
}

// Test: callback does NOT fire when threshold is 0 (never-low)
TEST(DiskSpacePollingTest, CallbackDoesNotFireWhenAboveThreshold) {
    sr::StorageManager sm;

    std::atomic<int> call_count{ 0 };
    // threshold = 0 bytes — disk space will never be below 0
    sm.startDiskSpacePolling(
        [&]() { call_count.fetch_add(1, std::memory_order_relaxed); },
        std::chrono::milliseconds(100),
        0  // never fires
    );

    // Wait 500ms — callback should NOT fire
    std::this_thread::sleep_for(std::chrono::milliseconds(500));

    sm.stopDiskSpacePolling();
    EXPECT_EQ(call_count.load(), 0) << "Callback should not fire when disk is not low";
}

// The configured deadline controls subsequent checks; they must not inherit
// the old 500 ms stop-polling cadence.
TEST(DiskSpacePollingTest, UsesConfiguredPollingDeadline) {
    sr::StorageManager sm;
    const auto started = std::chrono::steady_clock::now();
    std::atomic<int> call_count{0};
    std::atomic<int64_t> second_callback_us{0};

    sm.startDiskSpacePolling([&]() {
        const int index = call_count.fetch_add(1, std::memory_order_seq_cst);
        if (index == 1) {
            second_callback_us.store(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - started).count(), std::memory_order_release);
        }
    }, std::chrono::milliseconds(200), UINT64_MAX);

    const auto deadline = started + std::chrono::seconds(2);
    while (call_count.load(std::memory_order_acquire) < 2 &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    sm.stopDiskSpacePolling();

    ASSERT_GE(call_count.load(), 2) << "The low-space callback should repeat";
    EXPECT_GE(second_callback_us.load(std::memory_order_acquire), 150'000);
    EXPECT_LT(second_callback_us.load(std::memory_order_acquire), 450'000)
        << "The second check should follow the configured 200 ms interval";
}

// Test: stopDiskSpacePolling returns cleanly; a second stop is a no-op
TEST(DiskSpacePollingTest, StopIsIdempotent) {
    sr::StorageManager sm;
    sm.startDiskSpacePolling([]() {}, std::chrono::milliseconds(500), 0);
    sm.stopDiskSpacePolling(); // first stop
    EXPECT_NO_FATAL_FAILURE(sm.stopDiskSpacePolling()); // second stop — no-op
}

TEST(DiskSpacePollingTest, StopDuringWaitEntryDoesNotMissNotification) {
    for (int attempt = 0; attempt < 20; ++attempt) {
        sr::StorageManager sm;
        sm.startDiskSpacePolling([]() {}, std::chrono::seconds(30), 0);
        const auto stop_started = std::chrono::steady_clock::now();
        sm.stopDiskSpacePolling();
        EXPECT_LT(std::chrono::steady_clock::now() - stop_started,
                  std::chrono::seconds(1)) << "attempt=" << attempt;
    }
}

TEST(DiskSpacePollingTest, StopInterruptsLongPollingWaitPromptly) {
    sr::StorageManager sm;
    std::atomic<int> callbacks{0};
    sm.startDiskSpacePolling([&]() {
        callbacks.fetch_add(1, std::memory_order_release);
    }, std::chrono::seconds(30), UINT64_MAX);

    const auto callback_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (callbacks.load(std::memory_order_acquire) == 0 &&
           std::chrono::steady_clock::now() < callback_deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    ASSERT_GE(callbacks.load(std::memory_order_acquire), 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const auto stop_started = std::chrono::steady_clock::now();
    sm.stopDiskSpacePolling();
    EXPECT_LT(std::chrono::steady_clock::now() - stop_started,
              std::chrono::milliseconds(400));
}

TEST(DiskSpacePollingTest, DestructionInterruptsLongPollingWait) {
    const auto stop_started = std::chrono::steady_clock::now();
    {
        sr::StorageManager sm;
        sm.startDiskSpacePolling([]() {}, std::chrono::seconds(30), 0);
    }
    EXPECT_LT(std::chrono::steady_clock::now() - stop_started,
              std::chrono::seconds(1));
}

TEST(DiskSpacePollingTest, ConcurrentStopCallsJoinWorkerAtMostOnce) {
    sr::StorageManager sm;
    sm.startDiskSpacePolling([]() {}, std::chrono::seconds(30), 0);

    std::thread first_stop([&]() { sm.stopDiskSpacePolling(); });
    std::thread second_stop([&]() { sm.stopDiskSpacePolling(); });
    first_stop.join();
    second_stop.join();

    EXPECT_NO_FATAL_FAILURE(sm.stopDiskSpacePolling());
}

TEST(DiskSpacePollingTest, CallbackCanStopItsOwnPoller) {
    sr::StorageManager sm;
    std::atomic<bool> callback_returned{false};
    sm.startDiskSpacePolling([&]() {
        sm.stopDiskSpacePolling();
        callback_returned.store(true, std::memory_order_release);
    }, std::chrono::seconds(10), UINT64_MAX);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!callback_returned.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    EXPECT_TRUE(callback_returned.load(std::memory_order_acquire));
}

// Test: polling restarts correctly after stop+start
TEST(DiskSpacePollingTest, CanRestartPolling) {
    sr::StorageManager sm;
    std::atomic<int> count1{ 0 }, count2{ 0 };

    sm.startDiskSpacePolling([&]() { count1++; },
                              std::chrono::milliseconds(100), UINT64_MAX);
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    sm.stopDiskSpacePolling();
    int first_count = count1.load();
    EXPECT_GE(first_count, 1);

    sm.startDiskSpacePolling([&]() { count2++; },
                              std::chrono::milliseconds(100), UINT64_MAX);
    std::this_thread::sleep_for(std::chrono::milliseconds(350));
    sm.stopDiskSpacePolling();
    EXPECT_GE(count2.load(), 1);
}

// ============================================================================
// Windows file-sharing semantics used by the former redundant second-handle lock.
// MuxWriter now relies on its Sink Writer handle and does not open this extra handle.
// ============================================================================

// Verify that a file opened with GENERIC_WRITE / FILE_SHARE_READ
// allows reads but blocks writes from other handles.
TEST(WindowsFileSharingTest, ShareReadBlocksExternalWrite) {
    std::wstring tmp_dir = make_temp_dir(L"lock");
    std::wstring test_file = tmp_dir + L"\\test.partial.mp4";

    // Simulate MuxWriter's lock: open for write, share only read
    HANDLE lock_handle = CreateFileW(
        test_file.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ,    // allow readers, deny writers
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    ASSERT_NE(lock_handle, INVALID_HANDLE_VALUE)
        << "Failed to create test file: " << GetLastError();

    // Reading from another handle should SUCCEED (FILE_SHARE_READ allows it)
    HANDLE read_handle = CreateFileW(
        test_file.c_str(),
        GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE,  // we're just reading
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    // Note: read_handle might fail if MFSinkWriter isn't holding FILE_SHARE_WRITE,
    // but our own process held FILE_SHARE_READ only. Since same process opens it's 
    // implementation-defined, we test from a process-level perspective via access modes.
    // The key guarantee is that the outer world cannot write-share:
    HANDLE write_handle = CreateFileW(
        test_file.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_WRITE,   // request write sharing — should fail
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    // Because lock_handle only declared FILE_SHARE_READ, a second opener requiring
    // GENERIC_WRITE without FILE_SHARE_READ granted by us should fail:
    // (Our lock_handle holds FILE_SHARE_READ — so new openers can READ, not WRITE)
    EXPECT_EQ(write_handle, INVALID_HANDLE_VALUE)
        << "External write should be blocked by exclusive lock";

    // Cleanup
    if (read_handle != INVALID_HANDLE_VALUE) CloseHandle(read_handle);
    CloseHandle(lock_handle);
    remove_temp_dir(tmp_dir);
}

// Test: lock handle closed before rename (simulates MuxWriter::finalize)
TEST(WindowsFileSharingTest, PartialFileCanBeRenamedAfterHandleClose) {
    std::wstring tmp_dir  = make_temp_dir(L"rename");
    std::wstring partial  = tmp_dir + L"\\ScreenRec.partial.mp4";
    std::wstring final_p  = tmp_dir + L"\\ScreenRec.mp4";

    // Create and lock file
    HANDLE h = CreateFileW(partial.c_str(), GENERIC_WRITE, FILE_SHARE_READ,
                           nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(h, INVALID_HANDLE_VALUE);

    // Close lock
    CloseHandle(h);

    // Should rename OK now
    BOOL ok = MoveFileW(partial.c_str(), final_p.c_str());
    EXPECT_TRUE(ok) << "Rename should succeed after lock is released: " << GetLastError();
    EXPECT_TRUE(fs::exists(final_p));
    EXPECT_FALSE(fs::exists(partial));

    remove_temp_dir(tmp_dir);
}

TEST(WindowsFileSharingTest, FinalPromotionRefusesExistingDestinationAndKeepsPartial) {
    const std::wstring tmp_dir = make_temp_dir(L"rename_collision");
    const std::wstring partial = tmp_dir + L"\\ScreenRec.partial.mp4";
    const std::wstring final_p = tmp_dir + L"\\ScreenRec.mp4";
    auto write_bytes = [](const std::wstring& path, const char* text) {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                                  CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return false;
        const DWORD size = static_cast<DWORD>(strlen(text));
        DWORD written = 0;
        const BOOL ok = WriteFile(file, text, size, &written, nullptr);
        CloseHandle(file);
        return ok && written == size;
    };
    auto read_bytes = [](const std::wstring& path) {
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return std::string{};
        char buffer[64]{};
        DWORD read = 0;
        const BOOL ok = ReadFile(file, buffer, sizeof(buffer), &read, nullptr);
        CloseHandle(file);
        return ok ? std::string(buffer, read) : std::string{};
    };

    ASSERT_TRUE(write_bytes(partial, "partial media"));
    ASSERT_TRUE(write_bytes(final_p, "existing recording"));

    EXPECT_FALSE(MoveFileW(partial.c_str(), final_p.c_str()));
    const DWORD error = GetLastError();
    EXPECT_TRUE(error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS) << error;
    EXPECT_TRUE(fs::exists(partial));
    EXPECT_TRUE(fs::exists(final_p));
    EXPECT_EQ(read_bytes(partial), "partial media");
    EXPECT_EQ(read_bytes(final_p), "existing recording");

    remove_temp_dir(tmp_dir);
}

// ============================================================================
// T030 — Orphan detection (findOrphanedFiles already tested in StorageManagerTest)
// Additional: verify partial -> final rename logic works correctly
// ============================================================================

TEST(OrphanDetectionTest, PartialToFinalConversion) {
    EXPECT_EQ(
        sr::StorageManager::partialToFinal(L"C:\\Recs\\ScreenRec_2026-02-28.partial.mp4"),
        L"C:\\Recs\\ScreenRec_2026-02-28.mp4");
    EXPECT_EQ(
        sr::StorageManager::partialToFinal(L"ScreenRec_001.partial.mp4"),
        L"ScreenRec_001.mp4");
}

TEST(OrphanDetectionTest, FindsOrphanedFilesInDirectory) {
    std::wstring tmp_dir = make_temp_dir(L"orphan");

    // Create some orphaned partial files and a normal mp4
    std::wstring p1     = tmp_dir + L"\\ScreenRec_2026-02-28_10-00-00.partial.mp4";
    std::wstring p2     = tmp_dir + L"\\ScreenRec_2026-02-28_11-00-00.partial.mp4";
    std::wstring normal = tmp_dir + L"\\ScreenRec_2026-02-28_09-00-00.mp4";

    for (const auto& f : { p1, p2, normal }) {
        HANDLE h = CreateFileW(f.c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }

    sr::StorageManager sm;
    sm.setOutputDirectory(tmp_dir);

    auto orphans = sm.findOrphanedFiles();
    EXPECT_EQ(orphans.size(), 2u) << "Should find exactly 2 orphaned partial files";

    remove_temp_dir(tmp_dir);
}

TEST(OrphanDetectionTest, NoOrphansInCleanDirectory) {
    std::wstring tmp_dir = make_temp_dir(L"clean");

    std::wstring normal = tmp_dir + L"\\ScreenRec_2026-02-28.mp4";
    HANDLE h = CreateFileW(normal.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) CloseHandle(h);

    sr::StorageManager sm;
    sm.setOutputDirectory(tmp_dir);

    auto orphans = sm.findOrphanedFiles();
    EXPECT_EQ(orphans.size(), 0u) << "No orphans should be found in a clean directory";

    remove_temp_dir(tmp_dir);
}
