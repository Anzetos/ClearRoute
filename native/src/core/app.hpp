#pragma once

#include "mihomo_manager.hpp"
#include "subscription.hpp"
#include <chrono>
#include <mutex>
#include <optional>

namespace cr {
class ClearRouteApp {
public:
    explicit ClearRouteApp(const std::string& base_dir = {});
    ~ClearRouteApp();
    void startup();
    void shutdown();
    void restart_engine();

    json settings() const;
    json update_settings(const json& patch);
    json set_takeover_mode(const std::string& mode);
    json set_proxy_mode(const std::string& mode);

    json list_profiles() const;
    json download_profile(const std::string& url, const ProgressFn& progress_cb = {});
    json import_profile(const std::string& path);
    json activate_profile(const std::string& id);
    json rename_profile(const std::string& id, const std::string& new_name);
    json update_profile(const std::string& id);
    json update_all_profiles();
    void delete_profile(const std::string& id);

    json list_whitelist() const;
    json add_whitelist_entries(const json& entries);
    json update_whitelist_item(const std::string& id, const json& patch);
    json delete_whitelist_item(const std::string& id);

    json list_custom_rules() const;
    std::vector<RuleEntry> list_subscription_rules(const std::string& profile_id = {}) const;
    json add_custom_rule(const json& rule);
    void delete_custom_rule(const std::string& id);

    json get_proxies() const;
    json select_proxy(const std::string& group, const std::string& node);
    json delay_test_proxy(const std::string& name) const;
    json get_dashboard(bool include_connections = false);
    void enrich_connections(json& connections) const;
    void close_connection(int controller_port, const std::string& id);
    void close_all_connections();
    UpdateOutcome download_engine(const ProgressFn& progress_cb = {}, std::atomic<bool>* cancel_flag = nullptr);

    json mcp_add_whitelist_app(const json& entry, bool apply);
    json mcp_add_custom_rule(const json& rule);
    const AppPaths& paths() const { return paths_; }
private:
    class FileChanges;
    using Persist = std::function<void(FileChanges&)>;
    const char* transition(const json& settings, const HybridPlan& plan, bool run, bool restart,
                           const Persist& persist = {});
    const char* sync(const json& settings, const HybridPlan& plan, bool run, bool restart, FileChanges& files);
    void release_proxy();
    bool release_proxifyre();
    HybridPlan plan(const json& settings, const json& whitelist, const json& rules,
                    const std::map<std::string, std::string>& replacements = {}) const;
    json profile_details(const json& profile) const;
    json replace_profile(const std::string& id, const std::string& yaml, const json& metadata);
    json whitelist_entry(const json& patch, const json& previous = json::object()) const;
    json new_rule(const json& rule) const;
    json change_rules(const json& rule, const std::optional<std::string>& remove, bool mcp);
    SubscriptionDownload fetch_profile(const std::string& url, const ProgressFn& progress_cb = {}) const;
    void enrich_connections(json& connections, const json& whitelist, const json& settings) const;
    void append_audit(FileChanges& files, const std::string& tool, const std::string& id, bool reloaded);
    UpdateOutcome install_engine(const std::string& staging, const std::string& dest,
                                 const std::atomic<bool>* cancel_flag, const ProgressFn& progress_cb);

    AppPaths paths_;
    ProfileStore profiles_;
    MihomoProcessManager engine_;
    ProxiFyreController proxifyre_;
    mutable std::recursive_mutex mutex_;
    std::mutex update_mutex_;
    std::optional<SystemProxy> previous_proxy_;
    std::string proxy_endpoint_, proxifyre_dir_;
    json deployed_proxifyre_;
    json applied_settings_;
    HybridPlan applied_plan_;
    mutable std::map<std::string, std::pair<FileSignature, std::vector<RuleEntry>>> subscription_rules_;
    using Clock = std::chrono::steady_clock;
    struct Sample { Clock::time_point time; std::uint64_t upload, download; };
    std::map<int, Sample> traffic_samples_;
    std::uint64_t traffic_generation_ = 0;
    Clock::time_point proxifyre_sampled_{};
    json proxifyre_status_;
};
} // namespace cr
