#include "portal_restore_token.h"

#include <gtest/gtest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <sys/stat.h>
#include <unistd.h>

namespace {

class TemporaryDirectory {
public:
    TemporaryDirectory() {
        std::string pattern = (std::filesystem::temp_directory_path() /
                               "fedora-portal-token-test-XXXXXX").string();
        std::vector<char> buffer(pattern.begin(), pattern.end());
        buffer.push_back('\0');
        const char* created = ::mkdtemp(buffer.data());
        if (created) path_ = created;
    }

    ~TemporaryDirectory() {
        std::error_code error;
        if (!path_.empty()) std::filesystem::remove_all(path_, error);
    }

    [[nodiscard]] const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

}  // namespace

TEST(PortalRestoreToken, SavesPrivateTokenAndLoadsItBack) {
    TemporaryDirectory directory;
    ASSERT_FALSE(directory.path().empty());
    const auto token_path = directory.path() / "app" / "restore.token";
    constexpr std::string_view token = "portal_token_123";

    ASSERT_TRUE(sr::fedora::save_portal_restore_token(token_path, token));
    const auto loaded = sr::fedora::load_portal_restore_token(token_path);
    ASSERT_TRUE(loaded.has_value());
    EXPECT_EQ(*loaded, token);

    struct stat directory_info {};
    ASSERT_EQ(::stat(token_path.parent_path().c_str(), &directory_info), 0);
    EXPECT_EQ(directory_info.st_mode & 0777, 0700);

    struct stat file_info {};
    ASSERT_EQ(::stat(token_path.c_str(), &file_info), 0);
    EXPECT_EQ(file_info.st_mode & 0777, 0600);
}

TEST(PortalRestoreToken, RejectsEmptyWhitespaceAndOversizedTokens) {
    EXPECT_FALSE(sr::fedora::is_valid_portal_restore_token(""));
    EXPECT_FALSE(sr::fedora::is_valid_portal_restore_token("has spaces"));
    EXPECT_FALSE(sr::fedora::is_valid_portal_restore_token("line\nbreak"));
    EXPECT_FALSE(sr::fedora::is_valid_portal_restore_token(std::string(4097, 'x')));
    EXPECT_TRUE(sr::fedora::is_valid_portal_restore_token("safe-token_42"));
}

TEST(PortalRestoreToken, RefusesGroupReadableTokenFiles) {
    TemporaryDirectory directory;
    ASSERT_FALSE(directory.path().empty());
    const auto token_path = directory.path() / "restore.token";
    {
        std::ofstream file(token_path);
        ASSERT_TRUE(file.good());
        file << "portal_token_123";
    }
    ASSERT_EQ(::chmod(token_path.c_str(), 0644), 0);

    EXPECT_FALSE(sr::fedora::load_portal_restore_token(token_path).has_value());
}

TEST(PortalRestoreToken, ClearsSavedToken) {
    TemporaryDirectory directory;
    ASSERT_FALSE(directory.path().empty());
    const auto token_path = directory.path() / "restore.token";
    ASSERT_TRUE(sr::fedora::save_portal_restore_token(token_path, "portal_token_123"));

    sr::fedora::clear_portal_restore_token(token_path);
    EXPECT_FALSE(std::filesystem::exists(token_path));
}
