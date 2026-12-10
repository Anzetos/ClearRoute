#pragma once

#include "paths.hpp"
#include <map>
#include <memory>
#include <optional>
#include <vector>

namespace cr {
bool is_admin();
void elevate_self(const std::string& cmd_line = {});
struct SystemProxy {
    std::uint32_t enabled = 0;
    std::string server, bypass;
    bool has_enable = false, has_server = false, has_override = false;
};
struct SystemProxyRestoreValues {
    std::optional<std::uint32_t> enable;
    std::optional<std::string> server, bypass;
};
SystemProxyRestoreValues proxy_restore_values(const SystemProxy& snapshot);
SystemProxy read_windows_system_proxy();
void restore_windows_system_proxy(const SystemProxy& snapshot);
void set_windows_system_proxy(bool enabled, const std::string& server = "127.0.0.1:7890",
                              const std::string& bypass = "<local>");
void set_windows_autostart(bool enabled, const std::string& command = {});
std::string resolve_app_display_name(const std::string& path);
struct RunningApp {
    std::string name, path, primary_exe;
    int process_count = 0;
    std::vector<std::string> executables;
};
std::vector<RunningApp> scan_grouped_running_apps();
struct TcpOwner { std::uint32_t pid; std::string exe_name, exe_path; };
using TcpEndpoint = std::pair<std::string, int>;
std::map<TcpEndpoint, TcpOwner> lookup_tcp_owners();
std::string canonical_ip(const std::string& address);
std::string detect_proxifyre_dir(const std::string& configured, const std::string& bin_dir);
json detect_proxifyre_runtime();
void open_directory_in_explorer(const std::string& path);

class ChildProcess {
public:
    ChildProcess() = default;
    ChildProcess(const std::string& exe, const std::vector<std::string>& args,
                 const std::string& cwd = {}, const std::string& output = {}, bool append = false,
                 bool merge_stderr = true);
    bool running() const;
    bool wait(unsigned timeout_ms) const;
    unsigned exit_code() const;
    void stop() const;
private:
    std::unique_ptr<void, void(*)(void*)> process_{nullptr, close};
    static void close(void* handle);
};

class ProxiFyreController {
public:
    bool running() const;
    const char* start(const std::string& dir);
    bool stop();
private:
    ChildProcess process_;
    std::string service_exe_;
};

struct CommandResult { unsigned exit_code; std::string output; };
CommandResult capture_command(const std::string& exe, const std::vector<std::string>& args,
                              unsigned timeout_ms, const std::string& cwd = {});
std::string windows_system_directory();
std::string read_log_tail(const std::string& path, std::uint64_t after = 0);
std::string quote_windows_argument(const std::string& value);
} // namespace cr
