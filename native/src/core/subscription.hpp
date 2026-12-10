#pragma once

#include "http_client.hpp"
#include "yaml_clash.hpp"
#include <mutex>

namespace cr {
struct SubscriptionDownload {
    std::string name, format, yaml_text, url, filename;
    json userinfo;
};
SubscriptionDownload download_subscription(const std::string& url, const std::string& proxy_url = {},
                                           const ProgressFn& progress_cb = {});

class ProfileStore {
public:
    explicit ProfileStore(const std::string& data_dir);
    explicit ProfileStore(const AppPaths& paths) : ProfileStore(paths.data_dir) {}
    json list() const;
    json find(const std::string& id) const;
    std::string get_yaml(const std::string& id) const;
    std::string file_path(const std::string& id) const;
    ProfileSummary get_summary(const std::string& id) const;
    FileSignature signature(const std::string& id) const;
    json add(const std::string& name, const std::string& yaml_text, const json& metadata = json::object());
    json update(const std::string& id, const std::string& yaml_text, const json& metadata = json::object());
    json update(const std::string& id, const std::string& yaml_text, const std::string& name,
                const json& metadata = json::object());
    json save_many(const json& entries);
    json rename(const std::string& id, const std::string& new_name);
    void remove(const std::string& id);
    static SubscriptionDownload download_subscription(const std::string& url, const std::string& proxy_url = {},
                                                       const ProgressFn& progress_cb = {});
private:
    std::string canonical_profile_path(const std::string& id) const;
    std::string profile_path(const json& profile) const;
    std::string data_dir_, directory_, index_;
    mutable std::recursive_mutex mutex_;
    mutable std::map<std::string, std::pair<FileSignature, ProfileSummary>> summaries_;
};
} // namespace cr
