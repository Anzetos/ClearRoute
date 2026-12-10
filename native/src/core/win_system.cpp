#include "win_system.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <wininet.h>
#include <winver.h>
#include <algorithm>
#include <array>
#include <cwchar>
#include <cstring>
#include <type_traits>
#include <limits>
#include <set>
#include <stdexcept>
#include <system_error>
#include <tuple>

namespace cr {
namespace {
[[noreturn]] void fail(const std::string& operation, DWORD error = GetLastError()) {
    throw std::system_error(static_cast<int>(error), std::system_category(), operation);
}

struct CloseHandleFn {
    void operator()(void* handle) const { if (handle && handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, CloseHandleFn>;

struct RegistryCloser {
    void operator()(HKEY key) const { RegCloseKey(key); }
};
using RegistryKey = std::unique_ptr<std::remove_pointer<HKEY>::type, RegistryCloser>;
constexpr wchar_t InternetKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Internet Settings";
constexpr wchar_t RunKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

RegistryKey registry(const wchar_t* path, REGSAM access, bool create = false) {
    HKEY key = nullptr;
    const auto error = create
        ? RegCreateKeyExW(HKEY_CURRENT_USER, path, 0, nullptr, 0, access, nullptr, &key, nullptr)
        : RegOpenKeyExW(HKEY_CURRENT_USER, path, 0, access, &key);
    if (error != ERROR_SUCCESS && (create || error != ERROR_FILE_NOT_FOUND)) fail("Open registry key", error);
    return RegistryKey(key);
}
void set_string(HKEY key, const wchar_t* name, const std::string& value) {
    const auto wide = utf8_to_wide(value);
    const auto error = RegSetValueExW(key, name, 0, REG_SZ,
        reinterpret_cast<const BYTE*>(wide.c_str()), (wide.size() + 1) * sizeof(wchar_t));
    if (error != ERROR_SUCCESS) fail("Write registry string", error);
}
std::optional<std::string> reg_string(HKEY key, const wchar_t* name) {
    for (;;) {
        DWORD bytes = 0;
        auto status = RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, nullptr, &bytes);
        if (status == ERROR_FILE_NOT_FOUND) return {};
        if (status != ERROR_SUCCESS) fail("Read registry string length", status);
        std::wstring value(bytes / sizeof(wchar_t), L'\0');
        status = RegGetValueW(key, nullptr, name, RRF_RT_REG_SZ, nullptr, value.data(), &bytes);
        if (status == ERROR_MORE_DATA) continue;
        if (status == ERROR_FILE_NOT_FOUND) return {};
        if (status != ERROR_SUCCESS) fail("Read registry string", status);
        const auto terminator = value.find(L'\0');
        if (terminator != std::wstring::npos) value.resize(terminator);
        return wide_to_utf8(value);
    }
}
void set_proxy_enable(HKEY key, DWORD value) {
    const auto status = RegSetValueExW(key, L"ProxyEnable", 0, REG_DWORD,
                                      reinterpret_cast<const BYTE*>(&value), sizeof(value));
    if (status != ERROR_SUCCESS) fail("Write ProxyEnable", status);
}
void delete_proxy_value(HKEY key, const wchar_t* name) {
    const auto status = RegDeleteValueW(key, name);
    if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND)
        fail("Delete " + wide_to_utf8(name), status);
}
void notify_proxy() {
    const auto path = utf8_to_wide(join_path(windows_system_directory(), "wininet.dll"));
    HMODULE dll = LoadLibraryW(path.c_str());
    if (!dll) fail("Load WinINet");
    using Notify = BOOL (WINAPI*)(HINTERNET, DWORD, LPVOID, DWORD);
    const auto address = GetProcAddress(dll, "InternetSetOptionW");
    Notify notify = nullptr;
    static_assert(sizeof(notify) == sizeof(address), "Unexpected Windows function pointer size");
    std::memcpy(&notify, &address, sizeof(notify));
    DWORD error = ERROR_SUCCESS;
    if (!notify) error = GetLastError();
    else {
        if (!notify(nullptr, INTERNET_OPTION_SETTINGS_CHANGED, nullptr, 0)) error = GetLastError();
        if (!notify(nullptr, INTERNET_OPTION_REFRESH, nullptr, 0) && error == ERROR_SUCCESS)
            error = GetLastError();
    }
    FreeLibrary(dll);
    if (error != ERROR_SUCCESS) fail("Broadcast Windows proxy settings", error);
}

std::wstring lower(std::wstring value) {
    if (!value.empty()) CharLowerBuffW(value.data(), value.size());
    return value;
}
std::string stem(const std::string& name) {
    auto base = filename(name);
    if (base.size() > 4 && lower(utf8_to_wide(base.substr(base.size() - 4))) == L".exe")
        base.resize(base.size() - 4);
    return base;
}
bool meaningful(const std::string& name) {
    static const std::set<std::wstring> generic{L"application", L"app", L"apps", L"bin", L"win64",
        L"x64", L"x86", L"release", L"current", L"resources", L"program", L"client",
        L"host process", L"executable"};
    const auto value = lower(utf8_to_wide(name));
    return !value.empty() && !generic.count(value) && value.compare(0, 4, L"app-") != 0;
}

struct ProcessEntry { DWORD pid; std::wstring name; };
std::vector<ProcessEntry> processes() {
    HANDLE snapshot;
    do { snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); }
    while (snapshot == INVALID_HANDLE_VALUE && GetLastError() == ERROR_BAD_LENGTH);
    Handle handle(snapshot);
    if (handle.get() == INVALID_HANDLE_VALUE) fail("Enumerate processes");
    PROCESSENTRY32W process{};
    process.dwSize = sizeof(process);
    std::vector<ProcessEntry> result;
    if (!Process32FirstW(handle.get(), &process)) {
        if (GetLastError() == ERROR_NO_MORE_FILES) return result;
        fail("Read process snapshot");
    }
    do {
        if (process.th32ProcessID) result.push_back({process.th32ProcessID, process.szExeFile});
    } while (Process32NextW(handle.get(), &process));
    if (GetLastError() != ERROR_NO_MORE_FILES) fail("Read next process snapshot entry");
    return result;
}
std::string process_path(DWORD pid) {
    Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (!process) return {};
    std::wstring path(32768, L'\0');
    DWORD size = path.size();
    if (!QueryFullProcessImageNameW(process.get(), 0, path.data(), &size)) return {};
    path.resize(size);
    return wide_to_utf8(path);
}
std::vector<DWORD> proxifyre_processes() {
    std::vector<DWORD> result;
    for (const auto& item : processes()) if (lower(item.name) == L"proxifyre.exe") result.push_back(item.pid);
    return result;
}
std::string service_state() {
    const auto query = capture_command(join_path(windows_system_directory(), "sc.exe"),
                                       {"query", "ProxiFyreService"}, 4000);
    if (query.exit_code == ERROR_SERVICE_DOES_NOT_EXIST) return "NOT_INSTALLED";
    if (query.exit_code != 0) throw std::runtime_error("Query ProxiFyre service: " + query.output);
    // STATE is followed by a numeric SC status, including in localized output.
    const auto state = query.output.find("STATE");
    if (state != std::string::npos) {
        const auto colon = query.output.find(':', state);
        const auto digit = colon == std::string::npos ? colon : query.output.find_first_not_of(" \t", colon + 1);
        if (digit != std::string::npos && query.output[digit] >= '1' && query.output[digit] <= '7') {
            static const char* names[] = {"STOPPED", "START_PENDING", "STOP_PENDING", "RUNNING",
                                          "CONTINUE_PENDING", "PAUSE_PENDING", "PAUSED"};
            return names[query.output[digit] - '1'];
        }
    }
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) fail("Open service manager");
    SC_HANDLE service = OpenServiceW(scm, L"ProxiFyreService", SERVICE_QUERY_STATUS);
    const DWORD open_error = GetLastError();
    CloseServiceHandle(scm);
    if (!service) fail("Open ProxiFyre service", open_error);
    SERVICE_STATUS info{};
    const BOOL ok = QueryServiceStatus(service, &info);
    const DWORD status_error = GetLastError();
    CloseServiceHandle(service);
    if (!ok) fail("Query ProxiFyre service", status_error);
    switch (info.dwCurrentState) {
    case SERVICE_STOPPED: return "STOPPED";
    case SERVICE_START_PENDING: return "START_PENDING";
    case SERVICE_STOP_PENDING: return "STOP_PENDING";
    case SERVICE_RUNNING: return "RUNNING";
    case SERVICE_CONTINUE_PENDING: return "CONTINUE_PENDING";
    case SERVICE_PAUSE_PENDING: return "PAUSE_PENDING";
    case SERVICE_PAUSED: return "PAUSED";
    default: throw std::runtime_error("Unknown ProxiFyre service state");
    }
}
std::string temporary_path() {
    std::wstring path(MAX_PATH + 1, L'\0');
    const DWORD length = GetTempPathW(path.size(), path.data());
    if (!length || length >= path.size()) fail("Get temporary directory");
    path.resize(length);
    return join_path(wide_to_utf8(path), "clearroute-" + generate_uuid_hex() + ".log");
}

struct Search {
    HANDLE handle;
    ~Search() { if (handle != INVALID_HANDLE_VALUE) FindClose(handle); }
};

bool helper_executable(const std::string& path) {
    static const wchar_t* helpers[] = {L"helper", L"update", L"crash", L"unins", L"setup",
        L"install", L"service", L"daemon", L"proxy", L"server", L"elevation", L"handler", L"reporter"};
    const auto name = lower(utf8_to_wide(stem(path)));
    return std::any_of(std::begin(helpers), std::end(helpers), [&](const wchar_t* token) {
        return name.find(token) != std::wstring::npos;
    });
}
std::string version_name(const std::string& path) {
    const auto wide = utf8_to_wide(path);
    DWORD unused = 0;
    const DWORD size = GetFileVersionInfoSizeW(wide.c_str(), &unused);
    if (!size) return {};
    std::vector<char> buffer(size);
    if (!GetFileVersionInfoW(wide.c_str(), 0, size, buffer.data())) return {};
    void* raw = nullptr;
    UINT count = 0;
    std::vector<std::pair<WORD, WORD>> translations;
    if (VerQueryValueW(buffer.data(), L"\\VarFileInfo\\Translation", &raw, &count)) {
        const auto* data = static_cast<const WORD*>(raw);
        for (UINT i = 0; i + 1 < count / sizeof(WORD); i += 2)
            translations.emplace_back(data[i], data[i + 1]);
    }
    translations.insert(translations.end(), {{0x0804, 0x04b0}, {0x0409, 0x04b0}, {0x0409, 0x04e4}});
    for (const auto* field : {L"FileDescription", L"ProductName"}) {
        for (const auto& translation : translations) {
            wchar_t key[72];
            std::swprintf(key, 72, L"\\StringFileInfo\\%04x%04x\\%ls",
                          translation.first, translation.second, field);
            if (!VerQueryValueW(buffer.data(), key, &raw, &count) || !count) continue;
            std::wstring name(static_cast<const wchar_t*>(raw), count);
            name.resize(name.find(L'\0') == std::wstring::npos ? name.size() : name.find(L'\0'));
            const auto first = name.find_first_not_of(L" \t\r\n");
            if (first == std::wstring::npos) continue;
            const auto text = wide_to_utf8(name.substr(first, name.find_last_not_of(L" \t\r\n") - first + 1));
            if (meaningful(text)) return text;
        }
    }
    return {};
}

template<class Table, class Fn>
void tcp_table(ULONG family, Fn fn) {
    std::vector<unsigned char> buffer;
    DWORD size = 0;
    for (int attempt = 0; attempt != 8; ++attempt) {
        const DWORD status = GetExtendedTcpTable(buffer.empty() ? nullptr : buffer.data(), &size,
                                                FALSE, family, TCP_TABLE_OWNER_PID_ALL, 0);
        if (status == ERROR_INSUFFICIENT_BUFFER) { buffer.resize(size); continue; }
        if (status != NO_ERROR) fail("Read TCP owner table", status);
        if (buffer.size() < sizeof(DWORD)) throw std::runtime_error("Truncated TCP owner table");
        const auto& table = *reinterpret_cast<const Table*>(buffer.data());
        if (table.dwNumEntries > (buffer.size() - offsetof(Table, table)) / sizeof(table.table[0]))
            throw std::runtime_error("Invalid TCP owner table length");
        for (DWORD i = 0; i < table.dwNumEntries; ++i) fn(table.table[i]);
        return;
    }
    throw std::runtime_error("TCP owner table changed repeatedly");
}

std::string printable_ip(int family, const void* pointer) {
    wchar_t value[INET6_ADDRSTRLEN]{};
    if (!InetNtopW(family, const_cast<void*>(pointer), value, INET6_ADDRSTRLEN))
        fail("Format IP address", WSAGetLastError());
    return wide_to_utf8(value);
}
} // namespace

bool is_admin() {
    SID_IDENTIFIER_AUTHORITY nt = SECURITY_NT_AUTHORITY;
    PSID sid = nullptr;
    if (!AllocateAndInitializeSid(&nt, 2, SECURITY_BUILTIN_DOMAIN_RID, DOMAIN_ALIAS_RID_ADMINS,
                                  0, 0, 0, 0, 0, 0, &sid))
        fail("Allocate administrators SID");
    BOOL member = FALSE;
    const BOOL success = CheckTokenMembership(nullptr, sid, &member);
    const DWORD error = GetLastError();
    FreeSid(sid);
    if (!success) fail("Check administrator membership", error);
    return member != FALSE;
}

void elevate_self(const std::string& cmd_line) {
    const auto executable = utf8_to_wide(module_path());
    const auto args = utf8_to_wide(cmd_line);
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.lpVerb = L"runas";
    info.lpFile = executable.c_str();
    info.lpParameters = args.empty() ? nullptr : args.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&info)) fail("Elevate ClearRoute");
}

SystemProxy read_windows_system_proxy() {
    const auto key = registry(InternetKey, KEY_QUERY_VALUE);
    if (!key) return {};
    DWORD enabled = 0, size = sizeof(enabled);
    const auto status = RegGetValueW(key.get(), nullptr, L"ProxyEnable", RRF_RT_REG_DWORD, nullptr, &enabled, &size);
    if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) fail("Read ProxyEnable", status);
    const auto server = reg_string(key.get(), L"ProxyServer");
    const auto bypass = reg_string(key.get(), L"ProxyOverride");
    return {enabled, server.value_or(""), bypass.value_or(""), status == ERROR_SUCCESS,
            server.has_value(), bypass.has_value()};
}
SystemProxyRestoreValues proxy_restore_values(const SystemProxy& snapshot) {
    SystemProxyRestoreValues values;
    if (snapshot.has_enable) values.enable = snapshot.enabled;
    if (snapshot.has_server) values.server = snapshot.server;
    if (snapshot.has_override) values.bypass = snapshot.bypass;
    return values;
}
void restore_windows_system_proxy(const SystemProxy& snapshot) {
    const auto values = proxy_restore_values(snapshot);
    const auto key = registry(InternetKey, KEY_SET_VALUE, values.enable || values.server || values.bypass);
    std::string failures;
    const auto restore = [&](const auto& operation) {
        try { operation(); }
        catch (const std::exception& error) { failures += "\n" + std::string(error.what()); }
    };
    if (key) {
        restore([&] {
            if (values.server) set_string(key.get(), L"ProxyServer", *values.server);
            else delete_proxy_value(key.get(), L"ProxyServer");
        });
        restore([&] {
            if (values.bypass) set_string(key.get(), L"ProxyOverride", *values.bypass);
            else delete_proxy_value(key.get(), L"ProxyOverride");
        });
        restore([&] {
            if (values.enable) set_proxy_enable(key.get(), *values.enable);
            else delete_proxy_value(key.get(), L"ProxyEnable");
        });
    }
    restore(notify_proxy);
    if (!failures.empty()) throw std::runtime_error("Restore Windows proxy settings:" + failures);
}
void set_windows_system_proxy(bool enabled, const std::string& server, const std::string& bypass) {
    const auto key = registry(InternetKey, KEY_SET_VALUE, true);
    set_string(key.get(), L"ProxyServer", server);
    set_string(key.get(), L"ProxyOverride", bypass);
    set_proxy_enable(key.get(), enabled);
    notify_proxy();
}
void set_windows_autostart(bool enabled, const std::string& command) {
    const auto key = registry(RunKey, KEY_SET_VALUE, enabled);
    if (enabled) {
        if (command.empty()) throw std::invalid_argument("Empty autostart command");
        set_string(key.get(), L"ClearRoute", command);
    } else if (key) {
        const auto status = RegDeleteValueW(key.get(), L"ClearRoute");
        if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND) fail("Remove autostart entry", status);
    }
}

std::string resolve_app_display_name(const std::string& path) {
    if (path.empty()) return {};
    if (stem(path) != filename(path)) {
        auto name = version_name(path);
        return name.empty() ? stem(path) : name;
    }
    if (dir_exists(path)) {
        WIN32_FIND_DATAW item{};
        Search files{FindFirstFileW(utf8_to_wide(join_path(path, "*.exe")).c_str(), &item)};
        std::string primary;
        const auto rank = [&](const std::string& exe) {
            const auto name = lower(utf8_to_wide(stem(exe)));
            return std::make_tuple(helper_executable(exe), name != lower(utf8_to_wide(filename(path))), name);
        };
        if (files.handle != INVALID_HANDLE_VALUE) do {
            if (item.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            const auto candidate = join_path(path, wide_to_utf8(item.cFileName));
            if (primary.empty() || rank(candidate) < rank(primary)) primary = candidate;
        } while (FindNextFileW(files.handle, &item));
        if (!primary.empty()) {
            const auto name = version_name(primary);
            if (!name.empty()) return name;
        }
    }
    for (auto folder = path; !folder.empty();) {
        const auto name = filename(folder);
        if (meaningful(name)) return name;
        const auto parent = parent_path(folder);
        if (parent == folder) break;
        folder = parent;
    }
    return filename(path);
}

std::vector<RunningApp> scan_grouped_running_apps() {
    std::wstring windows(MAX_PATH, L'\0');
    const auto size = GetWindowsDirectoryW(windows.data(), windows.size());
    if (!size || size >= windows.size()) fail("Get Windows directory");
    windows.resize(size);
    windows = lower(windows) + L"\\";
    std::set<std::wstring> shared;
    for (const auto* variable : {L"USERPROFILE", L"LOCALAPPDATA", L"APPDATA", L"ProgramFiles",
                                 L"ProgramFiles(x86)", L"ProgramData", L"PUBLIC"}) {
        DWORD count = GetEnvironmentVariableW(variable, nullptr, 0);
        if (!count) continue;
        std::wstring value(count, L'\0');
        const auto n = GetEnvironmentVariableW(variable, value.data(), count);
        if (n && n < count) { value.resize(n); shared.insert(lower(value)); }
    }
    struct Group {
        RunningApp app;
        std::map<std::wstring, std::pair<std::string, int>> counts;
    };
    std::map<std::wstring, Group> groups;
    for (const auto& item : processes()) {
        const auto path = process_path(item.pid);
        if (path.empty() || lower(utf8_to_wide(path)).compare(0, windows.size(), windows) == 0) continue;
        const auto dir = parent_path(path);
        const auto key = lower(utf8_to_wide(dir));
        const auto group_path = parent_path(dir) == dir || shared.count(key) ? path : dir;
        auto& group = groups[lower(utf8_to_wide(group_path))];
        group.app.path = group_path;
        ++group.app.process_count;
        auto& exe = group.counts[lower(utf8_to_wide(path))];
        exe.first = path;
        ++exe.second;
    }
    std::vector<RunningApp> result;
    for (auto& entry : groups) {
        auto& group = entry.second;
        const auto rank = [&](const auto& exe) {
            const auto name = lower(utf8_to_wide(stem(exe.second.first)));
            return std::make_tuple(helper_executable(exe.second.first),
                name != lower(utf8_to_wide(filename(group.app.path))), -exe.second.second, exe.first);
        };
        auto best = group.counts.begin();
        for (auto it = group.counts.begin(); it != group.counts.end(); ++it) {
            group.app.executables.push_back(it->second.first);
            if (rank(*it) < rank(*best)) best = it;
        }
        group.app.primary_exe = best->second.first;
        group.app.name = version_name(group.app.primary_exe);
        if (group.app.name.empty()) group.app.name = resolve_app_display_name(group.app.path);
        result.push_back(std::move(group.app));
    }
    std::sort(result.begin(), result.end(), [](const RunningApp& a, const RunningApp& b) {
        return std::make_pair(lower(utf8_to_wide(a.name)), lower(utf8_to_wide(a.path))) <
               std::make_pair(lower(utf8_to_wide(b.name)), lower(utf8_to_wide(b.path)));
    });
    return result;
}

std::string canonical_ip(const std::string& address) {
    const auto input = utf8_to_wide(address.substr(0, address.find('%')));
    IN_ADDR ipv4{};
    if (InetPtonW(AF_INET, input.c_str(), &ipv4) == 1) return printable_ip(AF_INET, &ipv4);
    IN6_ADDR ipv6{};
    if (InetPtonW(AF_INET6, input.c_str(), &ipv6) == 1) {
        if (IN6_IS_ADDR_V4MAPPED(&ipv6)) return printable_ip(AF_INET, ipv6.u.Byte + 12);
        return printable_ip(AF_INET6, &ipv6);
    }
    return address;
}

std::map<TcpEndpoint, TcpOwner> lookup_tcp_owners() {
    std::map<TcpEndpoint, TcpOwner> owners;
    std::set<TcpEndpoint> ambiguous;
    std::map<DWORD, TcpOwner> cache;
    const auto add = [&](const std::string& address, DWORD port, DWORD pid) {
        if (!pid || !port) return;
        auto entry = cache.find(pid);
        if (entry == cache.end()) {
            const auto path = process_path(pid);
            entry = cache.emplace(pid, TcpOwner{pid, filename(path), path}).first;
        }
        const auto& owner = entry->second;
        const auto name = lower(utf8_to_wide(owner.exe_name));
        if (name.empty() || name == L"mihomo.exe" || name == L"proxifyre.exe" ||
            (name.compare(0, 7, L"mihomo-") == 0 && name.size() > 4 && name.substr(name.size() - 4) == L".exe")) return;
        const TcpEndpoint key{address, ntohs(static_cast<u_short>(port))};
        const auto inserted = owners.emplace(key, owner);
        if (!inserted.second && inserted.first->second.pid != pid) ambiguous.insert(key);
    };
    tcp_table<MIB_TCPTABLE_OWNER_PID>(AF_INET, [&](const MIB_TCPROW_OWNER_PID& row) {
        if (row.dwState != MIB_TCP_STATE_LISTEN && row.dwRemoteAddr && row.dwRemotePort)
            add(printable_ip(AF_INET, &row.dwRemoteAddr), row.dwRemotePort, row.dwOwningPid);
    });
    tcp_table<MIB_TCP6TABLE_OWNER_PID>(AF_INET6, [&](const MIB_TCP6ROW_OWNER_PID& row) {
        if (row.dwState != MIB_TCP_STATE_LISTEN && row.dwRemotePort &&
            std::any_of(std::begin(row.ucRemoteAddr), std::end(row.ucRemoteAddr), [](UCHAR n) { return n != 0; }))
            add(canonical_ip(printable_ip(AF_INET6, row.ucRemoteAddr)), row.dwRemotePort, row.dwOwningPid);
    });
    for (const auto& key : ambiguous) owners.erase(key);
    return owners;
}

std::string detect_proxifyre_dir(const std::string& configured, const std::string& bin_dir) {
    std::vector<std::string> candidates;
    if (!configured.empty()) candidates.push_back(configured);
    candidates.push_back(join_path(bin_dir, "proxifyre"));
    candidates.push_back(bin_dir);
    const auto sibling = parent_path(parent_path(absolute_path(bin_dir)));
    WIN32_FIND_DATAW item{};
    Search search{FindFirstFileW(utf8_to_wide(join_path(sibling, "ProxiFyre*")).c_str(), &item)};
    std::set<std::string, std::greater<std::string>> siblings;
    if (search.handle != INVALID_HANDLE_VALUE) do {
        if (item.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            siblings.insert(join_path(sibling, wide_to_utf8(item.cFileName)));
    } while (FindNextFileW(search.handle, &item));
    candidates.insert(candidates.end(), siblings.begin(), siblings.end());
    for (const auto& directory : candidates) if (file_exists(join_path(directory, "ProxiFyre.exe")))
        return absolute_path(directory);
    return {};
}
json detect_proxifyre_runtime() {
    return {{"process_running", !proxifyre_processes().empty()}, {"service_state", service_state()},
            {"is_admin", is_admin()}};
}

namespace {
struct ServiceCloser {
    void operator()(SC_HANDLE service) const { CloseServiceHandle(service); }
};
using ServiceHandle = std::unique_ptr<std::remove_pointer<SC_HANDLE>::type, ServiceCloser>;

ServiceHandle open_proxifyre_service(DWORD access) {
    const ServiceHandle scm(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    if (!scm) fail("Open service manager");
    ServiceHandle service(OpenServiceW(scm.get(), L"ProxiFyreService",
                                      access | SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS));
    if (!service && GetLastError() != ERROR_SERVICE_DOES_NOT_EXIST) fail("Open ProxiFyre service");
    return service;
}

void require_owned_service(SC_HANDLE service, const std::string& exe) {
    DWORD size = 0;
    if (QueryServiceConfigW(service, nullptr, 0, &size) || GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        fail("Size ProxiFyre service config");
    std::vector<unsigned char> buffer(size);
    auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer.data());
    if (!QueryServiceConfigW(service, config, size, &size)) fail("Read ProxiFyre service config");
    const std::wstring command = config->lpBinaryPathName;
    const auto first = command.find_first_not_of(L" \t");
    const auto expected = utf8_to_wide(absolute_path(exe));
    std::wstring binary;
    if (first != std::wstring::npos && command[first] == L'"') {
        const auto end = command.find(L'"', first + 1);
        if (end != std::wstring::npos &&
            (end + 1 == command.size() || command.find_first_of(L" \t", end + 1) == end + 1))
            binary = command.substr(first + 1, end - first - 1);
    } else if (first != std::wstring::npos) {
        // Reject ambiguous unquoted paths that Windows could resolve to another executable.
        binary = command.substr(first, command.find_first_of(L" \t", first) - first);
    }
    std::replace(binary.begin(), binary.end(), L'/', L'\\');
    // Service environment variables may resolve differently from this process's environment.
    if (binary.find(L'%') != std::wstring::npos ||
        CompareStringOrdinal(binary.c_str(), -1, expected.c_str(), -1, TRUE) != CSTR_EQUAL)
        throw std::runtime_error("ProxiFyre service does not point to " + exe);
}

DWORD query_service_status(SC_HANDLE service) {
    SERVICE_STATUS status{};
    if (!QueryServiceStatus(service, &status)) fail("Query ProxiFyre service");
    return status.dwCurrentState;
}

DWORD settled_service_status(SC_HANDLE service) {
    const auto deadline = GetTickCount64() + 45000;
    for (;;) {
        const auto state = query_service_status(service);
        if (state != SERVICE_START_PENDING && state != SERVICE_STOP_PENDING &&
            state != SERVICE_CONTINUE_PENDING && state != SERVICE_PAUSE_PENDING) return state;
        if (GetTickCount64() >= deadline) throw std::runtime_error("ProxiFyre service timed out");
        Sleep(100);
    }
}

void stop_proxifyre_service(SC_HANDLE service) {
    SERVICE_STATUS status{};
    if (!ControlService(service, SERVICE_CONTROL_STOP, &status) &&
        GetLastError() != ERROR_SERVICE_NOT_ACTIVE) fail("Stop ProxiFyre service");
    if (settled_service_status(service) != SERVICE_STOPPED)
        throw std::runtime_error("ProxiFyre service failed to stop");
}
} // namespace

bool ProxiFyreController::running() const {
    if (process_.running()) return true;
    if (service_exe_.empty()) return false;
    const auto service = open_proxifyre_service(0);
    if (!service) return false;
    require_owned_service(service.get(), service_exe_);
    return query_service_status(service.get()) == SERVICE_RUNNING;
}

const char* ProxiFyreController::start(const std::string& dir) {
    bool restarted = stop();
    const auto exe = absolute_path(join_path(dir, "ProxiFyre.exe"));
    const auto service = open_proxifyre_service(SERVICE_START | SERVICE_STOP);
    if (service) {
        require_owned_service(service.get(), exe);
        service_exe_ = exe;
        if (settled_service_status(service.get()) != SERVICE_STOPPED) {
            require_owned_service(service.get(), exe);
            stop_proxifyre_service(service.get());
            restarted = true;
        }
        require_owned_service(service.get(), exe);
        if (!StartServiceW(service.get(), 0, nullptr)) fail("Start ProxiFyre service");
        if (settled_service_status(service.get()) != SERVICE_RUNNING)
            throw std::runtime_error("ProxiFyre service failed to start");
        return restarted ? "restarted" : "started";
    }
    if (!file_exists(exe)) throw std::runtime_error("ProxiFyre.exe was not found");
    const auto log = join_path(join_path(dir, "logs"), "logfile.txt");
    const auto last = file_exists(log) ? get_file_mtime_size(log).second : 0;
    process_ = ChildProcess(exe, {}, dir);
    if (process_.wait(650)) {
        const auto detail = read_log_tail(log, last);
        throw std::runtime_error("ProxiFyre exited during startup (" + std::to_string(process_.exit_code()) +
                                 ")" + (detail.empty() ? "" : "\n" + detail));
    }
    return restarted ? "restarted" : "started";
}

bool ProxiFyreController::stop() {
    std::string failures;
    bool changed = false;
    try {
        if (!service_exe_.empty()) {
            const auto service = open_proxifyre_service(SERVICE_STOP);
            if (service) {
                require_owned_service(service.get(), service_exe_);
                if (settled_service_status(service.get()) != SERVICE_STOPPED) {
                    require_owned_service(service.get(), service_exe_);
                    stop_proxifyre_service(service.get());
                    changed = true;
                }
            }
            service_exe_.clear();
        }
    } catch (const std::exception& error) { failures += "\n" + std::string(error.what()); }
    try {
        if (process_.running()) {
            process_.stop();
            changed = true;
        }
        process_ = ChildProcess();
    } catch (const std::exception& error) { failures += "\n" + std::string(error.what()); }
    if (!failures.empty()) throw std::runtime_error("ProxiFyre shutdown failed:" + failures);
    return changed;
}
void open_directory_in_explorer(const std::string& path) {
    if (!dir_exists(path)) throw std::invalid_argument("Directory does not exist: " + path);
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.lpVerb = L"explore";
    const auto wide = utf8_to_wide(absolute_path(path));
    info.lpFile = wide.c_str();
    info.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&info)) fail("Open directory in Explorer");
}

std::string quote_windows_argument(const std::string& value) {
    std::string result = "\"";
    size_t slashes = 0;
    for (char c : value) {
        if (c == '\\') { ++slashes; continue; }
        result.append(slashes * (c == '"' ? 2 : 1), '\\');
        if (c == '"') result += '\\';
        result += c;
        slashes = 0;
    }
    result.append(slashes * 2, '\\');
    return result + '"';
}

void ChildProcess::close(void* handle) { CloseHandle(handle); }
ChildProcess::ChildProcess(const std::string& exe, const std::vector<std::string>& args,
                           const std::string& cwd, const std::string& output, bool append, bool merge_stderr) {
    SECURITY_ATTRIBUTES access{sizeof(access), nullptr, TRUE};
    Handle input(CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                             &access, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (input.get() == INVALID_HANDLE_VALUE) fail("Open child stdin");
    const auto target = output.empty() ? L"NUL" : utf8_to_wide(output);
    Handle out(CreateFileW(target.c_str(), append ? FILE_APPEND_DATA : GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, &access,
        output.empty() ? OPEN_EXISTING : append ? OPEN_ALWAYS : CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (out.get() == INVALID_HANDLE_VALUE) fail("Open child output");
    Handle err;
    if (!merge_stderr) {
        err.reset(CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              &access, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (err.get() == INVALID_HANDLE_VALUE) fail("Open child stderr");
    }
    HANDLE inherit[] = {input.get(), out.get(), err.get()};
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    if (!size) fail("Size child process attributes");
    std::vector<unsigned char> attributes(size);
    auto* list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
    if (!InitializeProcThreadAttributeList(list, 1, 0, &size)) fail("Initialize child process attributes");
    struct AttributeCleanup {
        LPPROC_THREAD_ATTRIBUTE_LIST list;
        ~AttributeCleanup() { DeleteProcThreadAttributeList(list); }
    } cleanup{list};
    if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                   sizeof(HANDLE) * (err ? 3 : 2), nullptr, nullptr))
        fail("Set child handle list");
    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    startup.StartupInfo.hStdInput = input.get();
    startup.StartupInfo.hStdOutput = out.get();
    startup.StartupInfo.hStdError = merge_stderr ? out.get() : err.get();
    startup.lpAttributeList = list;
    std::string command = quote_windows_argument(exe);
    for (const auto& arg : args) command += " " + quote_windows_argument(arg);
    auto wide_command = utf8_to_wide(command);
    const auto wide_exe = utf8_to_wide(exe), wide_cwd = utf8_to_wide(cwd);
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(wide_exe.c_str(), wide_command.data(), nullptr, nullptr, TRUE,
                        CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, nullptr,
                        cwd.empty() ? nullptr : wide_cwd.c_str(), &startup.StartupInfo, &info))
        fail("Start " + exe);
    process_.reset(info.hProcess);
    CloseHandle(info.hThread);
}
bool ChildProcess::wait(unsigned timeout_ms) const {
    if (!process_) return true;
    const auto status = WaitForSingleObject(process_.get(), timeout_ms);
    if (status == WAIT_OBJECT_0) return true;
    if (status == WAIT_TIMEOUT) return false;
    fail("Wait for child process");
}
bool ChildProcess::running() const { return !wait(0); }
unsigned ChildProcess::exit_code() const {
    DWORD result = 0;
    if (process_ && !GetExitCodeProcess(process_.get(), &result)) fail("Read child exit code");
    return result;
}
void ChildProcess::stop() const {
    if (!running()) return;
    if (!TerminateProcess(process_.get(), 1) && running()) fail("Terminate child process");
    if (!wait(5000)) throw std::runtime_error("Timed out terminating child process");
}
CommandResult capture_command(const std::string& exe, const std::vector<std::string>& args,
                              unsigned timeout_ms, const std::string& cwd) {
    const auto output = temporary_path();
    try {
        ChildProcess child(exe, args, cwd, output);
        if (!child.wait(timeout_ms)) {
            child.stop();
            throw std::runtime_error("Timed out running " + exe);
        }
        const auto result = CommandResult{child.exit_code(), read_file_utf8(output)};
        remove_file(output);
        return result;
    } catch (...) {
        remove_file(output);
        throw;
    }
}
std::string windows_system_directory() {
    std::wstring path(MAX_PATH, L'\0');
    const auto size = GetSystemDirectoryW(path.data(), path.size());
    if (!size || size >= path.size()) fail("Get Windows system directory");
    path.resize(size);
    return wide_to_utf8(path);
}
std::string read_log_tail(const std::string& path, std::uint64_t after) {
    Handle file(CreateFileW(utf8_to_wide(path).c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL, nullptr));
    if (file.get() == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND) return {};
        fail("Open log " + path);
    }
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file.get(), &length)) fail("Read log size");
    const auto size = static_cast<std::uint64_t>(length.QuadPart);
    const auto offset = std::max(after > size ? 0 : after, size > 4096 ? size - 4096 : 0);
    LARGE_INTEGER seek{};
    seek.QuadPart = offset;
    if (!SetFilePointerEx(file.get(), seek, nullptr, FILE_BEGIN)) fail("Seek log");
    std::string result(static_cast<size_t>(size - offset), '\0');
    DWORD read = 0;
    if (!ReadFile(file.get(), result.data(), result.size(), &read, nullptr)) fail("Read log");
    result.resize(read);
    // Ensure log text can be passed through the UTF-8 JSON API.
    std::string decoded = json(result).dump(-1, ' ', false, json::error_handler_t::replace);
    return json::parse(decoded).get<std::string>();
}
} // namespace cr
