#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

namespace sr::fedora {

bool is_valid_portal_restore_token(std::string_view token);
std::optional<std::string> load_portal_restore_token(const std::filesystem::path& path);
bool save_portal_restore_token(const std::filesystem::path& path, std::string_view token);
void clear_portal_restore_token(const std::filesystem::path& path) noexcept;

}  // namespace sr::fedora
