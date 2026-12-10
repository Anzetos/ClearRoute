#pragma once

#include "http_client.hpp"
#include "win_system.hpp"
#include "yaml_clash.hpp"
#include <ctime>
#include <exception>
#include <initializer_list>
#include <set>

namespace cr {
class MihomoClient {
public:
    explicit MihomoClient(int controller_port, std::string secret = {}, int timeout_ms = 5000);
    explicit MihomoClient(std::string controller_url, std::string secret = {}, int timeout_ms = 5000);
    json get_version() const;
    json get_proxies() const;
    json select_proxy(const std::string& group, const std::string& node) const;
    json delay_test_proxy(const std::string& name, int timeout_ms = 5000) const;
    json reload_config(const std::string& path) const;
    json get_connections(bool include_details = true) const;
    json close_connection(const std::string& id) const;
    json close_all_connections() const;
private:
    json request(const std::string& method, const std::string& path,
                 const json& payload = nullptr, int timeout_ms = 0,
                 bool counters_only = false) const;
    std::string base_, secret_;
    int timeout_;
};

class MihomoProcessManager {
public:
    explicit MihomoProcessManager(AppPaths paths);
    ~MihomoProcessManager();
    std::string find_mihomo(const json& settings) const;
    bool running() const;
    const std::string& owned_executable() const { return executable_; }
    std::time_t started_at() const;
    void apply(const json& settings, const HybridPlan& plan, bool restart = false);
    void stop_all();
    static std::string read_mihomo_version(const std::string& exe);
    static MihomoClient client(const json& settings, int timeout_ms = 5000);
    const std::vector<SecondaryPlan>& secondary_instances() const { return current_plan_.secondary_instances; }
    std::uint64_t generation() const { return generation_; }
private:
    void apply_impl(const json& settings, const HybridPlan& plan, bool restart);
    AppPaths paths_;
    ChildProcess main_;
    std::map<int, ChildProcess> secondary_;
    std::set<int> live_ports_;
    std::string executable_;
    json current_settings_;
    HybridPlan current_plan_;
    std::time_t started_ = 0;
    std::uint64_t generation_ = 0;
};

std::string read_mihomo_version(const std::string& exe);
enum class UpdateOutcome { Installed, UpToDate, Cancelled };
// A ProgressFn total of this value signals that executable replacement has begun.
inline constexpr std::uint64_t KERNEL_UPDATE_COMMITTING = UINT64_MAX;

class KernelStagingFiles {
public:
    explicit KernelStagingFiles(std::initializer_list<std::string> paths);
    ~KernelStagingFiles();
    KernelStagingFiles(const KernelStagingFiles&) = delete;
    KernelStagingFiles& operator=(const KernelStagingFiles&) = delete;
    void cleanup();
    void cleanup_after_failure(const std::exception& failure);
private:
    std::vector<std::string> paths_;
};

UpdateOutcome download_latest_mihomo(const std::string& bin_dir, const ProgressFn& progress_cb = {},
                                     std::atomic<bool>* cancel_flag = nullptr,
                                     const std::string& current_version = {},
                                     const std::string& destination = {},
                                     const std::function<void()>& before_install = {});
} // namespace cr
