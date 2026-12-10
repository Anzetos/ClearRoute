#include "paths.hpp"

#include <windows.h>
#include <objbase.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <limits>
#include <map>
#include <stdexcept>
#include <system_error>

namespace cr {
namespace {
[[noreturn]] void fail(const std::string& operation) {
    const auto error = GetLastError();
    throw std::system_error(static_cast<int>(error), std::system_category(), operation);
}

class File {
public:
    explicit File(HANDLE handle) : handle_(handle) {}
    ~File() { if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_); }
    HANDLE get() const { return handle_; }
    void close() {
        const auto handle = handle_;
        handle_ = INVALID_HANDLE_VALUE;
        if (!CloseHandle(handle)) fail("CloseHandle");
    }
private:
    HANDLE handle_;
};

std::wstring api_path(const std::string& path) {
    auto wide = utf8_to_wide(absolute_path(path));
    if (wide.compare(0, 4, L"\\\\?\\") == 0) return wide;
    if (wide.compare(0, 2, L"\\\\") == 0) return L"\\\\?\\UNC\\" + wide.substr(2);
    return L"\\\\?\\" + wide;
}

std::string read_optional(const std::string& path, bool& exists) {
    File file(CreateFileW(api_path(path).c_str(), GENERIC_READ,
                          FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (file.get() == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) {
            exists = false;
            return {};
        }
        fail("Open " + path);
    }
    exists = true;
    std::string contents;
    std::array<char, 65536> buffer;
    DWORD count = 0;
    do {
        if (!ReadFile(file.get(), buffer.data(), buffer.size(), &count, nullptr))
            fail("Read " + path);
        contents.append(buffer.data(), count);
    } while (count);
    if (contents.compare(0, 3, "\xEF\xBB\xBF") == 0) contents.erase(0, 3);
    return contents;
}
} // namespace

std::wstring utf8_to_wide(const std::string& text) {
    if (text.empty()) return {};
    if (text.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
        throw std::length_error("UTF-8 string too long");
    const int size = static_cast<int>(text.size());
    const int count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, nullptr, 0);
    if (!count) fail("Decode UTF-8");
    std::wstring result(count, L'\0');
    if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, result.data(), count))
        fail("Decode UTF-8");
    return result;
}

std::string wide_to_utf8(const std::wstring& text) {
    if (text.empty()) return {};
    if (text.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
        throw std::length_error("UTF-16 string too long");
    const int size = static_cast<int>(text.size());
    const int count = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), size,
                                          nullptr, 0, nullptr, nullptr);
    if (!count) fail("Encode UTF-8");
    std::string result(count, '\0');
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), size,
                            result.data(), count, nullptr, nullptr))
        fail("Encode UTF-8");
    return result;
}

std::string absolute_path(const std::string& path) {
    auto wide = utf8_to_wide(path.empty() ? "." : path);
    if (wide.find(L'\0') != std::wstring::npos) throw std::invalid_argument("NUL in path");
    const DWORD count = GetFullPathNameW(wide.c_str(), 0, nullptr, nullptr);
    if (!count) fail("Resolve " + path);
    std::wstring result(count, L'\0');
    const DWORD written = GetFullPathNameW(wide.c_str(), count, result.data(), nullptr);
    if (!written || written >= count) fail("Resolve " + path);
    result.resize(written);
    return wide_to_utf8(result);
}

std::string module_path() {
    std::wstring path(512, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, path.data(), path.size());
        if (!n) fail("GetModuleFileNameW");
        if (n < path.size()) {
            path.resize(n);
            return wide_to_utf8(path);
        }
        path.resize(path.size() * 2);
    }
}

std::string join_path(const std::string& dir, const std::string& name) {
    if (dir.empty()) return name;
    return dir + ((dir.back() == '\\' || dir.back() == '/') ? "" : "\\") + name;
}
std::string parent_path(const std::string& path) {
    const auto end = path.find_last_of("\\/");
    if (end == std::string::npos) return {};
    return path.substr(0, end == 0 || path[end - 1] == ':' ? end + 1 : end);
}
std::string filename(const std::string& path) {
    return path.substr(path.find_last_of("\\/") + 1);
}
bool file_exists(const std::string& path) {
    if (path.empty()) return false;
    const DWORD attributes = GetFileAttributesW(api_path(path).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && !(attributes & FILE_ATTRIBUTE_DIRECTORY);
}
bool dir_exists(const std::string& path) {
    if (path.empty()) return false;
    const DWORD attributes = GetFileAttributesW(api_path(path).c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_DIRECTORY);
}
void ensure_dir(const std::string& path) {
    if (path.empty()) return;
    auto full = absolute_path(path);
    while (full.size() > 3 && full.back() == '\\') full.pop_back();
    if (dir_exists(full)) return;
    const auto parent = parent_path(full);
    if (parent != full && !(parent.size() <= 2 && full.compare(0, 2, "\\\\") == 0))
        ensure_dir(parent);
    if (!CreateDirectoryW(api_path(full).c_str(), nullptr) &&
        !(GetLastError() == ERROR_ALREADY_EXISTS && dir_exists(full)))
        fail("Create directory " + full);
}
void remove_file(const std::string& path) {
    if (!DeleteFileW(api_path(path).c_str())) {
        DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
            fail("Delete " + path);
    }
}
std::string read_file_utf8(const std::string& path) {
    bool exists;
    auto contents = read_optional(path, exists);
    if (!exists) throw std::runtime_error("File not found: " + path);
    return contents;
}
void atomic_write_text(const std::string& path, const std::string& text) {
    const auto full = absolute_path(path);
    ensure_dir(parent_path(full));
    const auto temporary = join_path(parent_path(full), "." + generate_uuid_hex() + ".tmp");
    const auto temp_wide = api_path(temporary);
    const auto dest_wide = api_path(full);
    File file(CreateFileW(temp_wide.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                          FILE_ATTRIBUTE_NORMAL, nullptr));
    if (file.get() == INVALID_HANDLE_VALUE) fail("Create temporary file for " + path);
    try {
        size_t offset = 0;
        while (offset < text.size()) {
            const auto chunk = static_cast<DWORD>(std::min<size_t>(65536, text.size() - offset));
            DWORD written = 0;
            if (!WriteFile(file.get(), text.data() + offset, chunk, &written, nullptr))
                fail("Write " + temporary);
            if (!written) throw std::runtime_error("Empty write to " + temporary);
            offset += written;
        }
        if (!FlushFileBuffers(file.get())) fail("Flush " + temporary);
        file.close();
        if (!MoveFileExW(temp_wide.c_str(), dest_wide.c_str(),
                         MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            fail("Replace " + path);
    } catch (...) {
        if (file.get() != INVALID_HANDLE_VALUE) {
            try { file.close(); } catch (...) {}
        }
        DeleteFileW(temp_wide.c_str());
        throw;
    }
}

json read_json_file(const std::string& path, const json& fallback) {
    bool exists;
    const auto contents = read_optional(path, exists);
    return exists ? json::parse(contents) : fallback;
}
void atomic_write_json(const std::string& path, const json& value) {
    atomic_write_text(path, value.dump(2) + "\n");
}
FileSignature get_file_mtime_size(const std::string& path) {
    WIN32_FILE_ATTRIBUTE_DATA info{};
    if (!GetFileAttributesExW(api_path(path).c_str(), GetFileExInfoStandard, &info))
        fail("Stat " + path);
    return {(static_cast<std::uint64_t>(info.ftLastWriteTime.dwHighDateTime) << 32) |
             info.ftLastWriteTime.dwLowDateTime,
            (static_cast<std::uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow};
}
std::string generate_uuid_hex() {
    GUID guid{};
    if (FAILED(CoCreateGuid(&guid))) throw std::runtime_error("CoCreateGuid failed");
    wchar_t value[39]{};
    StringFromGUID2(guid, value, 39);
    std::string result;
    for (wchar_t c : value) {
        if (c >= L'A' && c <= L'F') c += L'a' - L'A';
        if ((c >= L'a' && c <= L'f') || (c >= L'0' && c <= L'9')) result += static_cast<char>(c);
    }
    return result;
}
std::string utc_timestamp() {
    SYSTEMTIME time{};
    GetSystemTime(&time);
    char result[40];
    std::snprintf(result, sizeof(result), "%04u-%02u-%02uT%02u:%02u:%02u.%03u+00:00",
                  time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute,
                  time.wSecond, time.wMilliseconds);
    return result;
}

StateFileLock::StateFileLock(const std::string& data_dir) {
    // Match Python's one-byte lock and share the handle for nested calls on this thread.
    thread_local std::map<std::wstring, std::weak_ptr<void>> locks;
    const auto path = api_path(join_path(data_dir, ".state.lock"));
    auto key = path;
    CharLowerBuffW(key.data(), key.size());
    auto& existing = locks[key];
    handle_ = existing.lock();
    if (handle_) return;
    ensure_dir(data_dir);
    const auto handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) fail("Open ClearRoute state lock");
    auto owned = std::shared_ptr<void>(handle, [](void* file) { CloseHandle(file); });
    const auto started = GetTickCount64();
    OVERLAPPED offset{};
    while (!LockFileEx(handle, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &offset)) {
        if (GetLastError() != ERROR_LOCK_VIOLATION || GetTickCount64() - started >= 60000)
            fail("Acquire ClearRoute state lock");
        Sleep(25);
    }
    handle_ = std::move(owned);
    existing = handle_;
}

AppPaths::AppPaths(const std::string& base)
    : base_dir(base.empty() ? parent_path(module_path()) : absolute_path(base)),
      data_dir(join_path(base_dir, "data")), bin_dir(join_path(base_dir, "bin")),
      runtime_dir(join_path(data_dir, "runtime")), profiles_dir(join_path(data_dir, "profiles")),
      settings_path(join_path(data_dir, "settings.json")),
      whitelist_path(join_path(data_dir, "whitelist.json")),
      custom_rules_path(join_path(data_dir, "custom_rules.json")),
      proxifyre_config_path(join_path(data_dir, "proxifyre_config.json")),
      mcp_audit_log_path(join_path(data_dir, "mcp_audit.log")) {}
json default_settings() {
    return {{"mixed_port", 7890}, {"controller_port", 19090}, {"controller_secret", ""},
            {"allow_lan", false}, {"ipv6", false}, {"log_level", "info"},
            {"takeover_mode", "off"}, {"proxy_mode", "rule"}, {"active_profile_id", ""},
            {"custom_rules_enabled", true}, {"auto_start", false}, {"mihomo_path", ""},
            {"proxifyre_dir", ""}, {"mcp_allow_write", false}, {"mcp_allow_reload", false}};
}
json AppPaths::load_settings() const {
    auto result = default_settings();
    result.update(read_json_file(settings_path, json::object()));
    if (result.at("controller_secret") == "") {
        StateFileLock lock(data_dir);
        result = default_settings();
        result.update(read_json_file(settings_path, json::object()));
        if (result.at("controller_secret") == "") return save_settings(result);
    }
    return result;
}
json AppPaths::save_settings(const json& settings) const {
    StateFileLock lock(data_dir);
    auto result = default_settings();
    result.update(settings);
    if (result.at("controller_secret").get<std::string>().empty())
        result["controller_secret"] = generate_uuid_hex();
    atomic_write_json(settings_path, result);
    return result;
}
} // namespace cr
