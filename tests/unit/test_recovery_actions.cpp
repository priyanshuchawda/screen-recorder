#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#include "app/recovery_actions.h"

namespace {

std::wstring make_temp_dir() {
    wchar_t temp_path[MAX_PATH]{};
    const DWORD temp_path_length = GetTempPathW(MAX_PATH, temp_path);
    if (temp_path_length == 0 || temp_path_length >= MAX_PATH) {
        throw std::runtime_error("GetTempPathW failed while preparing a recovery test");
    }

    wchar_t guid_text[64]{};
    GUID guid{};
    const HRESULT create_guid_hr = CoCreateGuid(&guid);
    if (FAILED(create_guid_hr)) {
        throw std::runtime_error("CoCreateGuid failed while preparing a recovery test: " +
                                 std::to_string(static_cast<unsigned long>(create_guid_hr)));
    }
    const int guid_chars = StringFromGUID2(guid, guid_text, static_cast<int>(_countof(guid_text)));
    if (guid_chars == 0) {
        throw std::runtime_error("StringFromGUID2 failed while preparing a recovery test");
    }

    std::wstring dir = std::wstring(temp_path) + L"sr_recovery_" + guid_text;
    std::filesystem::create_directories(dir);
    return dir;
}

void write_file(const std::wstring& path, const std::string& content) {
    std::ofstream out(std::filesystem::path(path), std::ios::binary);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
}

std::string read_file(const std::wstring& path) {
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

} // namespace

TEST(RecoveryActionsTest, UnvalidatedRecoveryNeverPromotesPartialOrOverwritesFinal) {
    const std::wstring dir = make_temp_dir();
    const std::wstring partial = dir + L"\\ScreenRec.partial.mp4";
    const std::wstring final_path = dir + L"\\ScreenRec.mp4";
    write_file(partial, "partial bytes");
    write_file(final_path, "existing finalized recording");

    const auto result = sr::recover_orphan_partial(partial);

    EXPECT_FALSE(result.succeeded);
    EXPECT_EQ(result.error_code, ERROR_NOT_SUPPORTED);
    EXPECT_EQ(result.final_path, final_path);
    EXPECT_EQ(read_file(partial), "partial bytes");
    EXPECT_EQ(read_file(final_path), "existing finalized recording");

    std::filesystem::remove_all(dir);
}

TEST(RecoveryActionsTest, InspectEmptyPartialIsReadOnlyAndNotValidated) {
    const std::wstring dir = make_temp_dir();
    const std::wstring partial = dir + L"\\Empty.partial.mp4";
    write_file(partial, "");

    const auto result = sr::inspect_orphan_partial(partial);

    EXPECT_TRUE(result.succeeded);
    EXPECT_TRUE(result.regular_file);
    EXPECT_EQ(result.file_size_bytes, 0u);
    EXPECT_FALSE(result.media_validated);
    EXPECT_TRUE(std::filesystem::exists(partial));

    std::filesystem::remove_all(dir);
}

TEST(RecoveryActionsTest, InspectCorruptPartialDoesNotClaimItIsMedia) {
    const std::wstring dir = make_temp_dir();
    const std::wstring partial = dir + L"\\Corrupt.partial.mp4";
    write_file(partial, "not an mp4 container");

    const auto result = sr::inspect_orphan_partial(partial);

    EXPECT_TRUE(result.succeeded);
    EXPECT_EQ(result.file_size_bytes, 20u);
    EXPECT_FALSE(result.media_validated);
    EXPECT_EQ(read_file(partial), "not an mp4 container");

    std::filesystem::remove_all(dir);
}

TEST(RecoveryActionsTest, InspectRejectsMissingAndUnrelatedPaths) {
    const std::wstring dir = make_temp_dir();
    const auto missing = sr::inspect_orphan_partial(dir + L"\\Missing.partial.mp4");
    const auto unrelated = sr::inspect_orphan_partial(dir + L"\\ordinary.mp4");

    EXPECT_FALSE(missing.succeeded);
    EXPECT_NE(missing.error_code, ERROR_SUCCESS);
    EXPECT_FALSE(unrelated.succeeded);
    EXPECT_EQ(unrelated.error_code, ERROR_INVALID_NAME);

    std::filesystem::remove_all(dir);
}

TEST(RecoveryActionsTest, InspectRejectsDirectoryNamedAsPartial) {
    const std::wstring dir = make_temp_dir();
    const std::wstring partial_dir = dir + L"\\Folder.partial.mp4";
    std::filesystem::create_directory(partial_dir);

    const auto result = sr::inspect_orphan_partial(partial_dir);

    EXPECT_FALSE(result.succeeded);
    EXPECT_FALSE(result.regular_file);
    EXPECT_EQ(result.error_code, ERROR_INVALID_DATA);

    std::filesystem::remove_all(dir);
}

TEST(RecoveryActionsTest, DeleteRejectsUnrelatedPathAndDirectory) {
    const std::wstring dir = make_temp_dir();
    const std::wstring ordinary = dir + L"\\ordinary.mp4";
    const std::wstring partial_dir = dir + L"\\Folder.partial.mp4";
    write_file(ordinary, "keep me");
    std::filesystem::create_directory(partial_dir);

    const auto wrong_name = sr::delete_orphan_partial(ordinary, true);
    const auto directory = sr::delete_orphan_partial(partial_dir, true);

    EXPECT_FALSE(wrong_name.succeeded);
    EXPECT_EQ(read_file(ordinary), "keep me");
    EXPECT_FALSE(directory.succeeded);
    EXPECT_TRUE(std::filesystem::is_directory(partial_dir));

    std::filesystem::remove_all(dir);
}

TEST(RecoveryActionsTest, DeleteRequiresExplicitConfirmation) {
    const std::wstring dir = make_temp_dir();
    const std::wstring partial = dir + L"\\Keep.partial.mp4";
    write_file(partial, "preserve until confirmed");

    const auto result = sr::delete_orphan_partial(partial);

    EXPECT_FALSE(result.succeeded);
    EXPECT_EQ(result.error_code, ERROR_CANCELLED);
    EXPECT_EQ(read_file(partial), "preserve until confirmed");

    std::filesystem::remove_all(dir);
}

TEST(RecoveryActionsTest, DeleteDoesNotRemoveFileOwnedByAnotherOpenHandle) {
    const std::wstring dir = make_temp_dir();
    const std::wstring partial = dir + L"\\Active.partial.mp4";
    write_file(partial, "active recording bytes");
    HANDLE owner = CreateFileW(partial.c_str(), GENERIC_READ, 0, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    ASSERT_NE(owner, INVALID_HANDLE_VALUE);

    const auto result = sr::delete_orphan_partial(partial, true);

    EXPECT_FALSE(result.succeeded);
    EXPECT_TRUE(std::filesystem::exists(partial));
    CloseHandle(owner);
    EXPECT_EQ(read_file(partial), "active recording bytes");

    std::filesystem::remove_all(dir);
}

TEST(RecoveryActionsTest, ExplicitDeleteRemovesOnlyTheSelectedPartial) {
    const std::wstring dir = make_temp_dir();
    const std::wstring partial = dir + L"\\DeleteMe.partial.mp4";
    const std::wstring neighboring_final = dir + L"\\DeleteMe.mp4";
    write_file(partial, "partial bytes");
    write_file(neighboring_final, "completed file");

    const auto result = sr::delete_orphan_partial(partial, true);

    EXPECT_TRUE(result.succeeded);
    EXPECT_FALSE(std::filesystem::exists(partial));
    EXPECT_EQ(read_file(neighboring_final), "completed file");

    std::filesystem::remove_all(dir);
}
