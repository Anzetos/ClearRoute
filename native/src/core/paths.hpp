#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <json.hpp>

namespace cr {
inline constexpr const char* CR_VERSION = "1.0.0";
using json = nlohmann::json;
std::wstring utf8_to_wide(const std::string& text);
std::string wide_to_utf8(const std::wstring& text);
std::string absolute_path(const std::string& path);
std::string module_path();
std::string join_path(const std::string& dir, const std::string& name);
std::string parent_path(const std::string& path);
std::string filename(const std::string& path);
bool file_exists(const std::string& path);
bool dir_exists(const std::string& path);
void ensure_dir(const std::string& path);
void remove_file(const std::string& path);
std::string read_file_utf8(const std::string& path);
void atomic_write_text(const std::string& path, const std::string& text);
json read_json_file(const std::string& path, const json& fallback = nullptr);
void atomic_write_json(const std::string& path, const json& value);
using FileSignature = std::pair<std::uint64_t, std::uint64_t>;
FileSignature get_file_mtime_size(const std::string& path);
std::string generate_uuid_hex();
std::string utc_timestamp();

class StateFileLock {
public:
    explicit StateFileLock(const std::string& data_dir);
private:
    std::shared_ptr<void> handle_;
};

struct AppPaths {
    explicit AppPaths(const std::string& base = {});
    std::string base_dir, data_dir, bin_dir, runtime_dir, profiles_dir;
    std::string settings_path, whitelist_path, custom_rules_path;
    std::string proxifyre_config_path, mcp_audit_log_path;
    json load_settings() const;
    json save_settings(const json& settings) const;
};
json default_settings();
} // namespace cr
