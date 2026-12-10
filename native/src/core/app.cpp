#include "app.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <algorithm>
#include <exception>
#include <future>
#include <limits>
#include <regex>
#include <set>
#include <stdexcept>
#include <system_error>

namespace cr {
namespace {
using Lock = std::lock_guard<std::recursive_mutex>;

std::string clean_string(const json& value, const std::string& field, bool optional = false) {
    if (!value.is_string()) throw std::invalid_argument(field + " must be a string");
    auto text = value.get<std::string>();
    if (text.find_first_of("\r\n") != std::string::npos || text.find('\0') != std::string::npos)
        throw std::invalid_argument(field + " contains a control character");
    const auto start = text.find_first_not_of(" \t");
    if (start == std::string::npos) {
        if (optional) return {};
        throw std::invalid_argument(field + " is required");
    }
    return text.substr(start, text.find_last_not_of(" \t") - start + 1);
}
std::string field(const json& object, const char* key, const std::string& fallback = {}, bool optional = true) {
    const auto value = object.find(key);
    return clean_string(value == object.end() ? json(fallback) : *value, key, optional);
}
bool boolean(const json& value, const std::string& key) {
    if (!value.is_boolean()) throw std::invalid_argument(key + " must be boolean");
    return value.get<bool>();
}
void choice(const std::string& value, std::initializer_list<const char*> allowed, const char* message) {
    if (std::find(allowed.begin(), allowed.end(), value) == allowed.end()) throw std::invalid_argument(message);
}
std::wstring identity(const std::string& value) {
    if (value.empty()) return {};
    auto result = utf8_to_wide(value);
    std::replace(result.begin(), result.end(), L'/', L'\\');
    while (result.size() > 1 && result.back() == L'\\') result.pop_back();
    CharLowerBuffW(result.data(), result.size());
    return result;
}
std::string upper(std::string input) {
    for (auto& c : input) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
    return input;
}
std::string url_key(const std::string& url) {
    auto key = url.substr(0, url.find('#'));
    const auto start = key.find("://");
    if (start == std::string::npos) return key;
    const auto resource = key.find_first_of("/?", start + 3);
    auto authority = key.substr(0, resource);
    for (auto& c : authority) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    if (authority.compare(0, 7, "http://") == 0 && authority.size() >= 3 &&
        authority.substr(authority.size() - 3) == ":80") authority.resize(authority.size() - 3);
    if (authority.compare(0, 8, "https://") == 0 && authority.size() >= 4 &&
        authority.substr(authority.size() - 4) == ":443") authority.resize(authority.size() - 4);
    if (resource == std::string::npos) return authority + "/";
    return authority + (key[resource] == '?' ? "/" : "") + key.substr(resource);
}
json array_file(const std::string& path) {
    auto value = read_json_file(path, json::array());
    if (!value.is_array()) throw std::runtime_error("Expected a JSON array in " + path);
    return value;
}
auto by_id(json& rows, const std::string& id) {
    auto row = std::find_if(rows.begin(), rows.end(), [&](const json& item) { return item.at("id") == id; });
    if (row == rows.end()) throw std::out_of_range("Unknown item: " + id);
    return row;
}
std::string profile_name(const json& profiles, const std::string& base) {
    std::set<std::wstring> used;
    for (const auto& profile : profiles) used.insert(identity(profile.at("name").get<std::string>()));
    auto name = base;
    for (unsigned suffix = 2; used.count(identity(name)); ++suffix)
        name = base + " (" + std::to_string(suffix) + ")";
    return name;
}
json download_metadata(const SubscriptionDownload& item) {
    return {{"format", item.format}, {"url", item.url}, {"userinfo", item.userinfo},
            {"filename", item.filename}};
}
bool has_profile_target(const ProfileSummary& profile, const std::string& target) {
    static const std::set<std::string> builtins{"DIRECT", "REJECT", "REJECT-DROP", "PASS", "COMPATIBLE", "GLOBAL"};
    return builtins.count(target) ||
        std::find(profile.proxy_groups.begin(), profile.proxy_groups.end(), target) != profile.proxy_groups.end() ||
        std::find(profile.nodes.begin(), profile.nodes.end(), target) != profile.nodes.end();
}
json rules_for_profile(json rules, const ProfileSummary& profile) {
    for (auto& rule : rules)
        if (rule.value("enabled", true) && !has_profile_target(profile, rule.at("target").get<std::string>()))
            rule["enabled"] = false;
    return rules;
}
std::string text_value(const json& value) {
    return value.is_string() ? value.get<std::string>() : value.is_number_integer() ? value.dump() : "";
}
std::uint64_t counter(const json& data, const char* key) {
    const auto value = data.find(key);
    if (value == data.end()) return 0;
    if (value->is_number_unsigned()) return value->get<std::uint64_t>();
    if (value->is_number_integer()) return static_cast<std::uint64_t>(std::max<std::int64_t>(0, value->get<std::int64_t>()));
    return 0;
}
std::uint64_t rate(std::uint64_t current, std::uint64_t previous, double seconds) {
    if (current < previous || seconds <= 0) return 0;
    const auto speed = static_cast<long double>(current - previous) / seconds;
    const auto limit = std::numeric_limits<std::uint64_t>::max();
    return speed >= limit ? limit : static_cast<std::uint64_t>(speed + 0.5L);
}
std::uint64_t sum(std::uint64_t a, std::uint64_t b) {
    return a + std::min(b, std::numeric_limits<std::uint64_t>::max() - a);
}
bool wildcard_match(const std::wstring& candidate, const std::wstring& app) {
    if (candidate.empty() || app.empty()) return false;
    const auto candidate_slash = candidate.find_last_of(L'\\'), app_slash = app.find_last_of(L'\\');
    if (candidate_slash == std::wstring::npos) return candidate == app.substr(app_slash + 1);
    if (candidate == app) return true;
    const bool executable = candidate.size() >= 4 && candidate.substr(candidate.size() - 4) == L".exe";
    if (app_slash == std::wstring::npos) return executable && candidate.substr(candidate_slash + 1) == app;
    return !executable && app.compare(0, candidate.size() + 1, candidate + L"\\") == 0;
}

void validate_mcp_match(const json& rule, const std::string& source) {
    const auto kind = rule.at("type").get<std::string>();
    const auto value = rule.at("value").get<std::string>();
    static const std::set<std::string> allowed{"DOMAIN", "DOMAIN-SUFFIX", "DOMAIN-KEYWORD",
        "DOMAIN-WILDCARD", "GEOSITE", "GEOIP", "IP-CIDR", "IP-CIDR6", "SRC-IP-CIDR", "IP-ASN",
        "DST-PORT", "SRC-PORT", "PROCESS-NAME", "PROCESS-PATH", "NETWORK", "RULE-SET"};
    if (!allowed.count(kind) || value.find(',') != std::string::npos)
        throw std::invalid_argument("A supported, scoped rule type and single match value are required");
    if (kind == "IP-CIDR" || kind == "IP-CIDR6" || kind == "SRC-IP-CIDR") {
        const auto slash = value.find('/');
        if (slash == std::string::npos) throw std::invalid_argument("Expected a scoped CIDR");
        const auto address = utf8_to_wide(value.substr(0, slash));
        const auto prefix = value.substr(slash + 1);
        IN_ADDR v4{};
        IN6_ADDR v6{};
        const bool ipv4 = InetPtonW(AF_INET, address.c_str(), &v4) == 1;
        const bool ipv6 = InetPtonW(AF_INET6, address.c_str(), &v6) == 1;
        if ((!ipv4 && !ipv6) || (kind == "IP-CIDR" && !ipv4) || (kind == "IP-CIDR6" && !ipv6) ||
            prefix.empty() || prefix.size() > 3 || prefix.find_first_not_of("0123456789") != std::string::npos ||
            std::stoi(prefix) < 1 || std::stoi(prefix) > (ipv4 ? 32 : 128))
            throw std::invalid_argument("Expected a scoped CIDR of the matching IP version");
    } else if (kind == "DST-PORT" || kind == "SRC-PORT" || kind == "IP-ASN") {
        if (value.empty() || value.size() > (kind == "IP-ASN" ? 10u : 5u) ||
            value.find_first_not_of("0123456789") != std::string::npos || std::stoull(value) == 0 ||
            std::stoull(value) > (kind == "IP-ASN" ? 4294967295ULL : 65535ULL))
            throw std::invalid_argument("Invalid numeric rule match");
    } else if (kind == "NETWORK") {
        choice(upper(value), {"TCP", "UDP"}, "Network must be TCP or UDP");
    } else if (kind.find("DOMAIN") == 0) {
        auto domain = value;
        if (kind == "DOMAIN-WILDCARD") std::replace(domain.begin(), domain.end(), '*', 'a');
        static const std::regex domain_pattern(R"([a-z0-9_-]+(?:\.[a-z0-9_-]+)*)", std::regex::icase);
        if (value.find_first_not_of("*.-_") == std::string::npos ||
            (!std::regex_match(domain, domain_pattern) &&
             (domain.find_first_of("/\\: \t?#") != std::string::npos ||
              std::all_of(domain.begin(), domain.end(), [](unsigned char c) { return c < 128; }))))
            throw std::invalid_argument("Expected a scoped domain or domain keyword");
    } else if (kind == "GEOIP" || kind == "GEOSITE") {
        if (value.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_@-") != std::string::npos)
            throw std::invalid_argument("Invalid geo database identifier");
    } else if (kind == "RULE-SET") {
        const auto providers = profile_rule_providers(source);
        if (std::find(providers.begin(), providers.end(), value) == providers.end())
            throw std::invalid_argument("Rule set must exist in the active profile");
    }
}
} // namespace

class ClearRouteApp::FileChanges {
public:
    void write(const std::string& path, const std::string& text) {
        const auto before = files_.find(path);
        if (before == files_.end())
            files_.emplace(path, file_exists(path) ? std::optional<std::string>(read_file_utf8(path)) : std::nullopt);
        atomic_write_text(path, text);
    }
    void write_json(const std::string& path, const json& value) { write(path, value.dump(2) + "\n"); }
    void restore() {
        std::string failures;
        for (const auto& entry : files_) {
            try {
                if (entry.second) atomic_write_text(entry.first, *entry.second);
                else remove_file(entry.first);
            } catch (const std::exception& error) { failures += std::string("\n") + error.what(); }
        }
        if (!failures.empty()) throw std::runtime_error("Restore files:" + failures);
    }
private:
    std::map<std::string, std::optional<std::string>> files_;
};

ClearRouteApp::ClearRouteApp(const std::string& base_dir)
    : paths_(base_dir), profiles_(paths_), engine_(paths_) {}
ClearRouteApp::~ClearRouteApp() {
    try { shutdown(); } catch (...) {} // Explicit shutdown reports integration failures.
}

json ClearRouteApp::settings() const {
    Lock lock(mutex_);
    return paths_.load_settings();
}
HybridPlan ClearRouteApp::plan(const json& config, const json& whitelist, const json& rules,
                               const std::map<std::string, std::string>& replacements) const {
    return compile_hybrid_plan(config, [&](const std::string& id) {
        const auto item = replacements.find(id);
        return item == replacements.end() ? profiles_.get_yaml(id) : item->second;
    }, whitelist, rules);
}
void ClearRouteApp::release_proxy() {
    if (!previous_proxy_) return;
    restore_windows_system_proxy(*previous_proxy_);
    previous_proxy_.reset();
    proxy_endpoint_.clear();
}
bool ClearRouteApp::release_proxifyre() {
    if (proxifyre_dir_.empty()) return false;
    const bool stopped = proxifyre_.stop();
    proxifyre_dir_.clear();
    deployed_proxifyre_ = nullptr;
    proxifyre_sampled_ = {};
    return stopped;
}

const char* ClearRouteApp::sync(const json& config, const HybridPlan& compiled, bool run, bool restart,
                              FileChanges& files) {
    const auto mode = config.at("takeover_mode").get<std::string>();
    if (run && mode == "tun" && !is_admin()) throw std::runtime_error("TUN mode requires administrator access");
    const bool whitelist_mode = mode == "whitelist";
    auto directory = whitelist_mode ? detect_proxifyre_dir(config.at("proxifyre_dir").get<std::string>(), paths_.bin_dir) : "";
    const bool deploy = run && whitelist_mode && !compiled.proxifyre_config.at("proxies").empty();
    if (deploy && directory.empty()) throw std::runtime_error("ProxiFyre.exe was not found");
    if (!run || mode != "sysproxy") release_proxy();
    const bool stopped = (!deploy || directory != proxifyre_dir_) && release_proxifyre();
    const char* action = stopped ? "stopped" : "unchanged";
    files.write_json(paths_.proxifyre_config_path, compiled.proxifyre_config);
    if (!run) {
        engine_.stop_all();
        return action;
    }
    engine_.apply(config, compiled, restart);
    if (mode == "sysproxy") {
        const auto endpoint = "127.0.0.1:" + config.at("mixed_port").dump();
        if (endpoint != proxy_endpoint_) {
            if (!previous_proxy_) previous_proxy_ = read_windows_system_proxy();
            proxy_endpoint_.clear();
            set_windows_system_proxy(true, endpoint);
            proxy_endpoint_ = endpoint;
        }
    }
    if (deploy) {
        const auto target = join_path(directory, "app-config.json");
        if (deployed_proxifyre_ != compiled.proxifyre_config || !proxifyre_.running() ||
            read_json_file(target, nullptr) != compiled.proxifyre_config) {
            files.write_json(target, compiled.proxifyre_config);
            proxifyre_dir_ = directory;
            deployed_proxifyre_ = nullptr;
            const auto started = proxifyre_.start(directory);
            action = stopped ? "restarted" : started;
            deployed_proxifyre_ = compiled.proxifyre_config;
            proxifyre_sampled_ = {};
        }
    }
    return action;
}

const char* ClearRouteApp::transition(const json& config, const HybridPlan& compiled, bool run, bool restart,
                                    const Persist& persist) {
    const auto old_config = applied_settings_;
    const auto old_plan = applied_plan_;
    FileChanges files;
    try {
        const auto action = sync(config, compiled, run, restart, files);
        if (persist) persist(files);
        applied_settings_ = run ? config : json();
        applied_plan_ = run ? compiled : HybridPlan{};
        return action;
    } catch (const std::exception& failure) {
        std::string errors;
        try { files.restore(); } catch (const std::exception& error) { errors += "\n" + std::string(error.what()); }
        bool recovered = false;
        if (!old_config.is_null() && errors.empty()) {
            try {
                FileChanges rollback;
                sync(old_config, old_plan, true, false, rollback);
                recovered = true;
            } catch (const std::exception& error) { errors += "\n" + std::string(error.what()); }
        }
        if (!recovered) {
            try { shutdown(); }
            catch (const std::exception& cleanup) { errors += "\n" + std::string(cleanup.what()); }
        }
        if (!errors.empty()) throw std::runtime_error(std::string(failure.what()) + "\nRestore ClearRoute state:" + errors);
        throw;
    }
}

void ClearRouteApp::startup() {
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    const auto config = settings();
    if (engine_.find_mihomo(config).empty()) return;
    transition(config, plan(config, list_whitelist(), list_custom_rules()), true, false);
}
void ClearRouteApp::shutdown() {
    Lock lock(mutex_);
    std::string failures;
    const auto stop = [&](const auto& action) {
        try { action(); }
        catch (const std::exception& error) { failures += "\n" + std::string(error.what()); }
    };
    stop([&] { release_proxy(); });
    stop([&] { release_proxifyre(); });
    stop([&] { engine_.stop_all(); });
    traffic_samples_.clear();
    applied_settings_ = nullptr;
    applied_plan_ = {};
    if (!failures.empty()) throw std::runtime_error("ClearRoute shutdown failed:" + failures);
}
void ClearRouteApp::restart_engine() {
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    const auto config = settings();
    transition(config, plan(config, list_whitelist(), list_custom_rules()), true, true);
}

json ClearRouteApp::update_settings(const json& patch) {
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    if (!patch.is_object()) throw std::invalid_argument("Settings patch must be an object");
    const auto previous = settings();
    auto config = previous;
    const auto defaults = default_settings();
    bool runtime = false;
    for (auto item = patch.begin(); item != patch.end(); ++item) {
        const auto& key = item.key();
        if (!defaults.contains(key)) throw std::invalid_argument("Unknown setting: " + key);
        const auto& value = item.value();
        if (defaults.at(key).is_boolean()) boolean(value, key);
        else if (defaults.at(key).is_number_integer()) {
            if (!value.is_number_integer() || value < 1 || value > 65535)
                throw std::invalid_argument(key + " must be a port from 1 to 65535");
        } else clean_string(value, key, true);
        if (key == "takeover_mode")
            choice(value.get<std::string>(), {"off", "whitelist", "sysproxy", "tun"}, "Invalid takeover mode");
        if (key == "proxy_mode")
            choice(value.get<std::string>(), {"rule", "global", "direct"}, "Invalid proxy mode");
        if (key == "log_level") choice(value.get<std::string>(),
            {"debug", "info", "warning", "error", "silent"}, "Invalid log level");
        if (config.at(key) != value && key != "auto_start" && key != "mcp_allow_write" && key != "mcp_allow_reload")
            runtime = true;
        config[key] = value;
    }
    if (config == previous) return config;
    if (config.at("controller_secret") == "") config["controller_secret"] = generate_uuid_hex();
    auto rules = list_custom_rules();
    const auto original_rules = rules;
    if (config.at("active_profile_id") != previous.at("active_profile_id")) {
        const auto id = config.at("active_profile_id").get<std::string>();
        rules = rules_for_profile(std::move(rules), id.empty() ? ProfileSummary{} : profiles_.get_summary(id));
    }
    const bool autostart = config.at("auto_start") != previous.at("auto_start");
    bool auto_attempted = false;
    const auto persist = [&](FileChanges& files) {
        if (autostart) {
            auto_attempted = true;
            set_windows_autostart(config.at("auto_start").get<bool>(), quote_windows_argument(module_path()));
        }
        if (rules != original_rules) files.write_json(paths_.custom_rules_path, rules);
        files.write_json(paths_.settings_path, config);
    };
    try {
        if (runtime) {
            const bool run = engine_.running() ||
                (previous.at("takeover_mode") != config.at("takeover_mode") && config.at("takeover_mode") != "off");
            transition(config, plan(config, list_whitelist(), rules), run, false, persist);
        } else {
            FileChanges files;
            persist(files);
        }
    } catch (const std::exception& failure) {
        if (auto_attempted) {
            try { set_windows_autostart(previous.at("auto_start").get<bool>(), quote_windows_argument(module_path())); }
            catch (const std::exception& recovery) {
                throw std::runtime_error(std::string(failure.what()) + "\nRestore autostart: " + recovery.what());
            }
        }
        throw;
    }
    return config;
}
json ClearRouteApp::set_takeover_mode(const std::string& mode) {
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    const auto config = settings();
    if (config.at("takeover_mode") == mode && !engine_.running()) {
        if (mode == "off") shutdown();
        else transition(config, plan(config, list_whitelist(), list_custom_rules()), true, false);
        return config;
    }
    return update_settings({{"takeover_mode", mode}});
}
json ClearRouteApp::set_proxy_mode(const std::string& mode) { return update_settings({{"proxy_mode", mode}}); }

json ClearRouteApp::profile_details(const json& profile) const {
    auto data = profile;
    const auto id = profile.at("id").get<std::string>();
    try { data["file_path"] = profiles_.file_path(id); } catch (...) {}
    try {
        const auto summary = profiles_.get_summary(id);
        data["proxy_groups"] = summary.proxy_groups;
        data["nodes"] = summary.nodes;
        data["rule_count"] = summary.rule_count;
        data["missing_file"] = false;
    } catch (...) {
        data["proxy_groups"] = json::array();
        data["nodes"] = json::array();
        data["rule_count"] = 0;
        data["missing_file"] = true;
    }
    return data;
}
json ClearRouteApp::list_profiles() const {
    Lock lock(mutex_);
    auto entries = profiles_.list();
    for (auto& entry : entries) entry = profile_details(entry);
    return entries;
}
SubscriptionDownload ClearRouteApp::fetch_profile(const std::string& url, const ProgressFn& progress_cb) const {
    std::string proxy;
    {
        Lock lock(mutex_);
        if (engine_.running())
            proxy = "http://127.0.0.1:" + settings().at("mixed_port").dump();
    }
    try { return cr::download_subscription(url, {}, progress_cb); }
    catch (const std::runtime_error& direct) {
        if (proxy.empty()) throw;
        try { return cr::download_subscription(url, proxy, progress_cb); }
        catch (const std::exception& proxied) {
            throw std::runtime_error(std::string(direct.what()) + "\nMihomo proxy: " + proxied.what());
        }
    }
}
json ClearRouteApp::download_profile(const std::string& url, const ProgressFn& progress_cb) {
    const auto address = clean_string(url, "URL");
    const auto source = fetch_profile(address, progress_cb);
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    const auto profiles = profiles_.list();
    for (const auto& entry : profiles) {
        const auto saved = entry.value("url", std::string{});
        if (!saved.empty() && url_key(saved) == url_key(address)) {
            auto result = replace_profile(entry.at("id").get<std::string>(), source.yaml_text, download_metadata(source));
            result["updated_existing"] = true;
            return result;
        }
    }
    const auto entry = profiles_.add(profile_name(profiles, source.name), source.yaml_text, download_metadata(source));
    return profile_details(entry);
}
json ClearRouteApp::import_profile(const std::string& path) {
    const auto local = clean_string(path, "path");
    const auto name = filename(local);
    auto label = name;
    const auto dot = label.rfind('.');
    if (dot != std::string::npos && dot > 0) label.resize(dot);
    const auto parsed = parse_subscription_content(read_file_utf8(local), name);
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    const auto profiles = profiles_.list();
    json entry;
    for (const auto& candidate : profiles) {
        const auto source_name = candidate.value("source_name", candidate.at("name").get<std::string>());
        const auto source_file = candidate.value("source_filename", candidate.value("filename", std::string{}));
        if (candidate.value("url", std::string{}).empty() && identity(source_file) == identity(name) &&
            identity(source_name) == identity(label)) {
            entry = replace_profile(candidate.at("id").get<std::string>(), parsed.second, {{"format", parsed.first}});
            entry["updated_existing"] = true;
            break;
        }
    }
    if (entry.is_null())
        entry = profiles_.add(profile_name(profiles, label), parsed.second,
                              {{"format", parsed.first}, {"filename", name}, {"source_name", label}});
    return profile_details(entry);
}
json ClearRouteApp::activate_profile(const std::string& id) {
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    const auto profile = profiles_.find(id);
    auto config = settings();
    config["active_profile_id"] = id;
    const auto previous = list_custom_rules();
    const auto rules = rules_for_profile(previous, profiles_.get_summary(id));
    transition(config, plan(config, list_whitelist(), rules), !engine_.find_mihomo(config).empty(), false,
               [&](FileChanges& files) {
                   if (rules != previous) files.write_json(paths_.custom_rules_path, rules);
                   files.write_json(paths_.settings_path, config);
               });
    return profile_details(profile);
}
json ClearRouteApp::rename_profile(const std::string& id, const std::string& new_name) {
    Lock lock(mutex_);
    return profile_details(profiles_.rename(id, new_name));
}
json ClearRouteApp::replace_profile(const std::string& id, const std::string& yaml, const json& metadata) {
    const auto config = settings();
    auto rules = list_custom_rules();
    const auto before = rules;
    if (config.at("active_profile_id") == id) rules = rules_for_profile(std::move(rules), parse_profile_summary(yaml));
    json saved;
    transition(config, plan(config, list_whitelist(), rules, {{id, yaml}}), engine_.running(), false,
               [&](FileChanges& files) {
                   if (rules != before) files.write_json(paths_.custom_rules_path, rules);
                   saved = profiles_.update(id, yaml, metadata);
               });
    subscription_rules_.erase(id);
    return profile_details(saved);
}
json ClearRouteApp::update_profile(const std::string& id) {
    std::string url;
    {
        Lock lock(mutex_);
        url = profiles_.find(id).value("url", std::string{});
    }
    if (url.empty()) throw std::invalid_argument("Profile has no update URL");
    const auto result = fetch_profile(url);
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    if (profiles_.find(id).value("url", std::string{}) != url)
        throw std::runtime_error("Profile URL changed while the update was downloading");
    return replace_profile(id, result.yaml_text, download_metadata(result));
}
json ClearRouteApp::update_all_profiles() {
    json updated = json::array(), errors = json::array();
    json profiles;
    { Lock lock(mutex_); profiles = profiles_.list(); }
    for (const auto& profile : profiles) {
        if (profile.value("url", std::string{}).empty()) continue;
        const auto id = profile.at("id").get<std::string>();
        try { updated.push_back(update_profile(id)); }
        catch (const std::exception& error) { errors.push_back({{"id", id}, {"error", error.what()}}); }
    }
    return {{"updated", updated}, {"errors", errors}};
}
void ClearRouteApp::delete_profile(const std::string& id) {
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    profiles_.find(id);
    const auto whitelist = list_whitelist();
    for (const auto& item : whitelist) {
        const auto route = item.value("route", json());
        if (route.is_object() && route.value("custom", false) && route.value("profile_id", std::string{}) == id)
            throw std::invalid_argument("Profile is referenced by a whitelist route");
    }
    auto config = settings();
    const bool active = config.at("active_profile_id") == id;
    const auto previous = list_custom_rules();
    auto rules = previous;
    if (active) {
        config["active_profile_id"] = "";
        rules = rules_for_profile(std::move(rules), {});
    }
    transition(config, plan(config, whitelist, rules), engine_.running(), false,
               [&](FileChanges& files) {
                   if (active) files.write_json(paths_.settings_path, config);
                   if (rules != previous) files.write_json(paths_.custom_rules_path, rules);
                   profiles_.remove(id);
               });
    subscription_rules_.erase(id);
}

json ClearRouteApp::list_whitelist() const {
    Lock lock(mutex_);
    return array_file(paths_.whitelist_path);
}
json ClearRouteApp::whitelist_entry(const json& patch, const json& previous) const {
    if (!patch.is_object()) throw std::invalid_argument("Whitelist item must be an object");
    auto data = previous;
    data.update(patch);
    const auto path = field(data, "path");
    auto name = field(data, "name");
    auto route = previous.value("route", json::object());
    if (route.is_null()) route = json::object();
    if (patch.contains("route")) route.update(patch.at("route"));
    const auto custom = boolean(route.value("custom", json(false)), "custom");
    auto mode = field(route, "mode", "rule");
    if (mode.empty()) mode = "rule";
    choice(mode, {"rule", "direct", "global"}, "Invalid whitelist proxy mode");
    auto profile = field(route, "profile_id");
    if (custom) {
        if (profile.empty()) profile = settings().at("active_profile_id").get<std::string>();
        if (profile.empty()) throw std::invalid_argument("Custom whitelist route requires a profile");
        profiles_.find(profile);
    }
    auto names = patch.value("app_names", patch.value("appNames",
        previous.value("app_names", previous.value("appNames", json::array()))));
    if (!names.is_array()) throw std::invalid_argument("App names must be an array");
    for (auto& entry : names) entry = clean_string(entry, "App name");
    if (name.empty() && !path.empty()) name = resolve_app_display_name(path);
    if (path.empty() && name.empty() && names.empty()) throw std::invalid_argument("App path or name is required");
    json result{{"id", previous.value("id", std::string{})}, {"name", name}, {"path", path},
                {"enabled", boolean(data.value("enabled", json(true)), "enabled")},
                {"protocols", normalize_protocols(data.value("protocols", json()))},
                {"route", {{"custom", custom}, {"mode", mode}, {"profile_id", profile}, {"node", field(route, "node")}}}};
    if (result.at("id") == "") result["id"] = generate_uuid_hex();
    if (!names.empty()) result["app_names"] = std::move(names);
    return result;
}
json ClearRouteApp::add_whitelist_entries(const json& entries) {
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    if (!entries.is_array()) throw std::invalid_argument("Whitelist entries must be an array");
    const auto config = settings();
    auto result = json{{"entries", json::array()}, {"takeover_mode", config.at("takeover_mode")},
                       {"proxifyre_action", "unchanged"}};
    if (entries.empty()) return result;
    auto& added = result.at("entries");
    auto whitelist = list_whitelist();
    for (const auto& patch : entries) {
        added.push_back(whitelist_entry(patch));
        whitelist.push_back(added.back());
    }
    auto rules = list_custom_rules();
    auto dry = config;
    dry["takeover_mode"] = "whitelist";
    auto compiled = plan(dry, whitelist, rules);
    if (config.at("takeover_mode") != "whitelist") compiled = plan(config, whitelist, rules);
    result["proxifyre_action"] = transition(config, compiled, engine_.running(), false,
        [&](FileChanges& files) { files.write_json(paths_.whitelist_path, whitelist); });
    return result;
}
json ClearRouteApp::update_whitelist_item(const std::string& id, const json& patch) {
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    auto whitelist = list_whitelist();
    auto row = by_id(whitelist, id);
    auto result = whitelist_entry(patch, *row);
    *row = result;
    const auto config = settings();
    const auto rules = list_custom_rules();
    auto dry = config;
    dry["takeover_mode"] = "whitelist";
    auto compiled = plan(dry, whitelist, rules);
    if (config.at("takeover_mode") != "whitelist") compiled = plan(config, whitelist, rules);
    result["proxifyre_action"] = transition(config, compiled, engine_.running(), false,
        [&](FileChanges& files) { files.write_json(paths_.whitelist_path, whitelist); });
    result["takeover_mode"] = config.at("takeover_mode");
    return result;
}
json ClearRouteApp::delete_whitelist_item(const std::string& id) {
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    auto whitelist = list_whitelist();
    whitelist.erase(by_id(whitelist, id));
    const auto config = settings();
    const auto action = transition(config, plan(config, whitelist, list_custom_rules()), engine_.running(), false,
        [&](FileChanges& files) { files.write_json(paths_.whitelist_path, whitelist); });
    return {{"id", id}, {"takeover_mode", config.at("takeover_mode")}, {"proxifyre_action", action}};
}

json ClearRouteApp::list_custom_rules() const {
    Lock lock(mutex_);
    auto rules = array_file(paths_.custom_rules_path);
    for (auto& rule : rules) if (!rule.contains("source")) rule["source"] = "custom";
    return rules;
}
std::vector<RuleEntry> ClearRouteApp::list_subscription_rules(const std::string& profile_id) const {
    Lock lock(mutex_);
    const auto id = profile_id.empty() ? settings().at("active_profile_id").get<std::string>() : profile_id;
    if (id.empty()) return {};
    const auto signature = profiles_.signature(id);
    auto entry = subscription_rules_.find(id);
    if (entry == subscription_rules_.end() || entry->second.first != signature)
        entry = subscription_rules_.insert_or_assign(id, std::make_pair(signature,
            extract_subscription_rules(profiles_.get_yaml(id)))).first;
    return entry->second.second;
}
json ClearRouteApp::new_rule(const json& patch) const {
    const auto type = upper(field(patch, "type", "", false));
    if (type.front() < 'A' || type.front() > 'Z' ||
        type.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-") != std::string::npos)
        throw std::invalid_argument("Invalid rule type");
    const auto target = field(patch, "target", "", false);
    if (target.find(',') != std::string::npos) throw std::invalid_argument("Rule target cannot contain a comma");
    const auto source = field(patch, "source", "custom");
    choice(source, {"custom", "mcp"}, "Invalid rule source");
    return {{"id", generate_uuid_hex()}, {"type", type}, {"target", target},
            {"value", type == "MATCH" || type == "FINAL" ? "" : field(patch, "value", "", false)},
            {"enabled", boolean(patch.value("enabled", json(true)), "enabled")}, {"source", source}};
}
json ClearRouteApp::change_rules(const json& patch, const std::optional<std::string>& remove, bool mcp) {
    StateFileLock state(paths_.data_dir);
    const auto config = settings();
    if (mcp && config.at("mcp_allow_write") != true)
        throw std::invalid_argument("Permission denied. Enable mcp_allow_write in ClearRoute settings.");
    auto rules = list_custom_rules();
    auto result = json::object();
    if (remove) rules.erase(by_id(rules, *remove));
    else {
        result = new_rule(patch);
        if (mcp) {
            const auto active = config.at("active_profile_id").get<std::string>();
            const auto source = active.empty() ? "" : profiles_.get_yaml(active);
            validate_mcp_match(result, source);
            const auto summary = active.empty() ? ProfileSummary{} : profiles_.get_summary(active);
            if (!has_profile_target(summary, result.at("target").get<std::string>()))
                throw std::invalid_argument("Rule target must be a built-in policy or an active profile node/group");
            for (const auto& existing : rules)
                if (upper(existing.at("type").get<std::string>()) == result.at("type") &&
                    identity(existing.at("value").get<std::string>()) == identity(result.at("value").get<std::string>()))
                    throw std::invalid_argument("A custom rule already matches this value");
        }
        rules.insert(rules.begin(), result);
    }
    const auto whitelist = list_whitelist();
    const auto compiled = plan(config, whitelist, rules);
    const bool reloaded = engine_.running() && (!mcp || config.at("mcp_allow_reload") == true);
    const auto persist = [&](FileChanges& files) {
        files.write_json(paths_.custom_rules_path, rules);
        if (mcp) append_audit(files, "add_custom_rule", result.at("id").get<std::string>(), reloaded);
    };
    if (!mcp || reloaded) transition(config, compiled, engine_.running(), false, persist);
    else {
        FileChanges files;
        try { persist(files); }
        catch (...) { files.restore(); throw; }
    }
    if (mcp) result["reloaded"] = reloaded;
    return result;
}
json ClearRouteApp::add_custom_rule(const json& rule) {
    Lock lock(mutex_);
    return change_rules(rule, std::nullopt, false);
}
void ClearRouteApp::delete_custom_rule(const std::string& id) {
    Lock lock(mutex_);
    change_rules(json::object(), id, false);
}

json ClearRouteApp::get_proxies() const {
    Lock lock(mutex_);
    return MihomoProcessManager::client(settings()).get_proxies();
}
json ClearRouteApp::select_proxy(const std::string& group, const std::string& node) {
    Lock lock(mutex_);
    return MihomoProcessManager::client(settings()).select_proxy(group, node);
}
json ClearRouteApp::delay_test_proxy(const std::string& name) const {
    MihomoClient client = MihomoProcessManager::client(settings());
    return client.delay_test_proxy(name);
}

void ClearRouteApp::enrich_connections(json& connections) const {
    Lock lock(mutex_);
    enrich_connections(connections, list_whitelist(), settings());
}
void ClearRouteApp::enrich_connections(json& connections, const json& whitelist, const json& config) const {
    if (!connections.is_array()) throw std::invalid_argument("Connections must be an array");
    std::map<std::string, const json*> inbound;
    for (const auto& app : whitelist) {
        const auto id = app.value("id", std::string{});
        if (!id.empty()) inbound.emplace("wl-" + id, &app);
    }
    std::optional<std::map<TcpEndpoint, TcpOwner>> owners;
    std::map<std::string, std::string> names;
    const auto display = [&](const std::string& path) {
        auto found = names.find(path);
        if (found == names.end()) found = names.emplace(path, resolve_app_display_name(path)).first;
        return found->second;
    };
    const auto assign = [&](json& meta, const std::string& fallback, const std::string& path) {
        const auto resolved = display(path);
        meta["resolvedProcess"] = resolved.empty() ? fallback : resolved;
        meta["resolvedProcessPath"] = path;
    };
    for (auto& connection : connections) {
        auto& meta = connection["metadata"];
        if (meta.is_null()) meta = json::object();
        const auto get = [&](const char* field_name) { return text_value(meta.value(field_name, json())); };
        const auto found = inbound.find(get("inboundName"));
        if (found != inbound.end()) {
            const auto path = found->second->value("path", std::string{});
            const auto name = found->second->value("name", std::string{});
            meta["resolvedProcess"] = name.empty() ? display(path) : name;
            meta["resolvedProcessPath"] = path;
            continue;
        }
        const auto process = get("process"), path = get("processPath");
        const bool proxifyre = identity(process) == L"proxifyre.exe" || identity(filename(path)) == L"proxifyre.exe";
        const auto ip = get("destinationIP"), port = get("destinationPort");
        if (!ip.empty() && !port.empty() && port.size() <= 5 && port.find_first_not_of("0123456789") == std::string::npos) {
            if (!owners) owners = lookup_tcp_owners();
            const auto owner = owners->find({canonical_ip(ip), std::stoi(port)});
            if (owner != owners->end()) {
                assign(meta, owner->second.exe_name, owner->second.exe_path);
                continue;
            }
        }
        if (!proxifyre && !path.empty()) {
            assign(meta, process, path);
            continue;
        }
        const auto remote = get("sourceIP");
        const auto listen = get("inboundPort");
        const bool local = remote == "127.0.0.1" || remote == "::1" || remote == "::ffff:127.0.0.1";
        const bool mixed = listen.empty() || listen == config.at("mixed_port").dump();
        if (config.at("takeover_mode") == "whitelist" &&
            (proxifyre || (process.empty() && local && mixed) || get("inboundName").compare(0, 3, "wl-") == 0))
            meta["resolvedProcess"] = u8"ProxiFyre (白名单)";
    }
}

json ClearRouteApp::get_dashboard(bool include_connections) {
    Lock lock(mutex_);
    const auto config = settings();
    const auto main = config.at("controller_port").get<int>();
    const auto secret = config.at("controller_secret").get<std::string>();
    const auto whitelist = list_whitelist();
    const auto rules = list_custom_rules();
    const auto started = engine_.started_at();
    struct Poll { int port; json data; std::string error; };
    const auto poll = [&](int port) {
        try {
            auto data = MihomoClient(port, secret, 650).get_connections(include_connections);
            if (!data.is_object() || !data.contains("uploadTotal") || !data.contains("downloadTotal"))
                throw std::runtime_error("Mihomo returned invalid traffic counters");
            return Poll{port, std::move(data), {}};
        }
        catch (const std::exception& error) { return Poll{port, {}, error.what()}; }
    };
    std::vector<std::future<Poll>> pending;
    for (const auto& instance : engine_.secondary_instances())
        pending.push_back(std::async(std::launch::async, poll, instance.controller_port));
    std::vector<Poll> samples;
    samples.push_back(poll(main));
    for (auto& task : pending) samples.push_back(task.get());
    if (traffic_generation_ != engine_.generation()) {
        traffic_samples_.clear();
        traffic_generation_ = engine_.generation();
    }
    auto now = Clock::now();
    std::map<int, Sample> next;
    std::uint64_t upload = 0, download = 0, upload_total = 0, download_total = 0;
    auto connections = json::array(), unavailable = json::array();
    for (const auto& sample : samples) {
        if (!sample.error.empty()) {
            if (sample.port != main) unavailable.push_back(sample.port);
            continue;
        }
        const auto sent = counter(sample.data, "uploadTotal"), received = counter(sample.data, "downloadTotal");
        upload_total = sum(upload_total, sent);
        download_total = sum(download_total, received);
        const auto previous = traffic_samples_.find(sample.port);
        if (previous != traffic_samples_.end()) {
            const double elapsed = std::chrono::duration<double>(now - previous->second.time).count();
            upload = sum(upload, rate(sent, previous->second.upload, elapsed));
            download = sum(download, rate(received, previous->second.download, elapsed));
        }
        next.emplace(sample.port, Sample{now, sent, received});
        if (include_connections) {
            for (auto row : sample.data.value("connections", json::array())) {
                row["controller_port"] = sample.port;
                connections.push_back(std::move(row));
            }
        }
    }
    traffic_samples_ = std::move(next);
    if (now - proxifyre_sampled_ > std::chrono::seconds(3)) {
        try { proxifyre_status_ = detect_proxifyre_runtime(); }
        catch (const std::exception& error) { proxifyre_status_ = {{"error", error.what()}}; }
        proxifyre_sampled_ = Clock::now();
    }
    const auto active = config.at("active_profile_id").get<std::string>();
    auto result = json{
        {"settings", config},
        {"engine", {{"running", started != 0 || samples.front().error.empty()},
                    {"installed", !engine_.find_mihomo(config).empty()},
                    {"started_at", started ? json(started) : json()},
                    {"error", started && !samples.front().error.empty() ? json(samples.front().error) : json()}}},
        {"uptime", started ? std::max<std::time_t>(0, std::time(nullptr) - started) : 0},
        {"active_profile", active.empty() ? json() : profile_details(profiles_.find(active))},
        {"traffic", {{"upload", upload}, {"download", download}, {"upload_total", upload_total},
                     {"download_total", download_total}}},
        {"whitelist_count", whitelist.size()}, {"custom_rules_count", rules.size()},
        {"proxifyre", proxifyre_status_}
    };
    if (include_connections) {
        if (!connections.empty()) enrich_connections(connections, whitelist, config);
        result["connections"] = std::move(connections);
        if (!unavailable.empty()) result["unavailable_controllers"] = std::move(unavailable);
    }
    return result;
}

void ClearRouteApp::close_connection(int port, const std::string& id) {
    Lock lock(mutex_);
    const auto config = settings();
    const auto main = config.at("controller_port").get<int>();
    const auto& secondary = engine_.secondary_instances();
    if (port != 0 && port != main && std::none_of(secondary.begin(), secondary.end(),
        [&](const SecondaryPlan& instance) { return instance.controller_port == port; }))
        throw std::invalid_argument("Unknown Mihomo controller port");
    MihomoClient(port == 0 ? main : port, config.at("controller_secret").get<std::string>()).close_connection(id);
}
void ClearRouteApp::close_all_connections() {
    Lock lock(mutex_);
    const auto config = settings();
    std::string failures;
    const auto close = [&](int port) {
        try { MihomoClient(port, config.at("controller_secret").get<std::string>()).close_all_connections(); }
        catch (const std::exception& error) { failures += "\n" + std::string(error.what()); }
    };
    close(config.at("controller_port").get<int>());
    for (const auto& instance : engine_.secondary_instances()) close(instance.controller_port);
    if (!failures.empty()) throw std::runtime_error("Close connections:" + failures);
}

UpdateOutcome ClearRouteApp::download_engine(const ProgressFn& progress_cb, std::atomic<bool>* cancel_flag) {
    std::lock_guard<std::mutex> update_lock(update_mutex_);
    if (cancel_flag && cancel_flag->load()) return UpdateOutcome::Cancelled;
    const auto config = settings();
    const auto current = engine_.find_mihomo(config);
    const auto version = read_mihomo_version(current);
    const auto dest = join_path(paths_.bin_dir, "mihomo.exe");
    const auto staging = dest + "." + generate_uuid_hex() + ".new";
    KernelStagingFiles files{staging};
    UpdateOutcome outcome;
    try {
        outcome = download_latest_mihomo(paths_.bin_dir, progress_cb, cancel_flag, version, staging);
        if (outcome == UpdateOutcome::Installed) outcome = install_engine(staging, dest, cancel_flag, progress_cb);
    } catch (const std::exception& failure) {
        files.cleanup_after_failure(failure);
        throw;
    }
    files.cleanup();
    return outcome;
}

UpdateOutcome ClearRouteApp::install_engine(const std::string& staging, const std::string& dest,
                                           const std::atomic<bool>* cancel_flag, const ProgressFn& progress_cb) {
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    const auto live = settings();
    const auto dest_identity = identity(absolute_path(dest));
    const bool uses_default = live.at("mihomo_path") == "" || identity(engine_.find_mihomo(live)) == dest_identity;
    const bool replacing_owned = identity(engine_.owned_executable()) == dest_identity;
    const bool start_new = uses_default || replacing_owned;
    const auto backup = dest + "." + generate_uuid_hex() + ".bak";
    bool backed_up = false, installed = false;
    const auto move = [](const std::string& from, const std::string& to) {
        if (!MoveFileExW(utf8_to_wide(from).c_str(), utf8_to_wide(to).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            throw std::system_error(GetLastError(), std::system_category(), "Replace " + to);
    };
    if (cancel_flag && cancel_flag->load()) return UpdateOutcome::Cancelled;
    if (progress_cb) progress_cb(0, KERNEL_UPDATE_COMMITTING);
    try {
        if (replacing_owned) shutdown();
        if (file_exists(dest)) { move(dest, backup); backed_up = true; }
        move(staging, dest);
        installed = true;
        if (start_new) startup();
    } catch (const std::exception& failure) {
        std::string errors;
        if (installed && start_new) {
            try { shutdown(); }
            catch (const std::exception& cleanup) { errors += "\nStop new Mihomo: " + std::string(cleanup.what()); }
        }
        bool restored = false;
        try {
            if (backed_up) move(backup, dest);
            else if (installed) remove_file(dest);
            restored = true;
        } catch (const std::exception& recovery) {
            errors += "\nRestore executable: " + std::string(recovery.what());
            if (backed_up) errors += "\nRetained backup: " + backup;
        }
        if (restored && replacing_owned) {
            try { startup(); }
            catch (const std::exception& recovery) { errors += "\nRestart previous Mihomo: " + std::string(recovery.what()); }
        }
        if (!errors.empty())
            throw std::runtime_error(std::string(failure.what()) + "\nRestore Mihomo installation:" + errors);
        throw;
    }
    if (backed_up) remove_file(backup);
    return UpdateOutcome::Installed;
}

void ClearRouteApp::append_audit(FileChanges& files, const std::string& tool,
                                const std::string& id, bool reloaded) {
    auto log = file_exists(paths_.mcp_audit_log_path) ? read_file_utf8(paths_.mcp_audit_log_path) : "";
    if (!log.empty() && log.back() != '\n') log += '\n';
    log += json{{"timestamp", utc_timestamp()}, {"tool", tool}, {"id", id}, {"reloaded", reloaded}}.dump() + "\n";
    files.write(paths_.mcp_audit_log_path, log);
}
json ClearRouteApp::mcp_add_whitelist_app(const json& entry, bool apply) {
    Lock lock(mutex_);
    StateFileLock state(paths_.data_dir);
    const auto config = settings();
    if (config.at("mcp_allow_write") != true)
        throw std::invalid_argument("Permission denied. Enable mcp_allow_write in ClearRoute settings.");
    const auto name = field(entry, "name", "", false);
    auto path = field(entry, "path", "", false);
    std::replace(path.begin(), path.end(), '/', '\\');
    const auto norm = identity(path);
    const bool absolute = path.size() > 3 && path[1] == ':' && path[2] == '\\' &&
                          ((path[0] >= 'A' && path[0] <= 'Z') || (path[0] >= 'a' && path[0] <= 'z'));
    if (path.find_first_of("<>\"|?*") != std::string::npos ||
        path.find(':', absolute ? 2 : 0) != std::string::npos ||
        (!absolute && (path.find('\\') != std::string::npos || norm.size() < 5 || norm.substr(norm.size() - 4) != L".exe")) ||
        (absolute && identity(absolute_path(path)) != norm))
        throw std::invalid_argument("Use an executable name or an absolute local application path");
    std::string subpath = absolute ? path.substr(3) : path;
    for (size_t start = 0, end; start < subpath.size(); start = end + 1) {
        end = subpath.find('\\', start);
        const auto part = subpath.substr(start, end - start);
        if (part.empty() || part.back() == '.' || part.back() == ' ')
            throw std::invalid_argument("Invalid Windows application path component");
        if (end == std::string::npos) break;
    }
    if (absolute && norm.size() <= 2) throw std::invalid_argument("Whitelist path must be scoped to an application");
    auto entries = list_whitelist();
    for (const auto& existing : entries) {
        auto keys = existing.value("app_names", existing.value("appNames", json::array()));
        if (!keys.is_array()) throw std::runtime_error("Whitelist app names must be an array");
        auto saved = existing.value("path", std::string{});
        keys.push_back(saved.empty() ? existing.value("name", std::string{}) : saved);
        for (const auto& key : keys) {
            const auto comparison = identity(key.get<std::string>());
            if (wildcard_match(comparison, norm) || wildcard_match(norm, comparison))
                throw std::invalid_argument("Application overlaps an existing whitelist entry");
        }
    }
    auto added = whitelist_entry({{"name", name}, {"path", path}});
    entries.push_back(added);
    const auto rules = list_custom_rules();
    auto dry = config;
    dry["takeover_mode"] = "whitelist";
    const auto compiled = plan(dry, entries, rules);
    const bool reloaded = apply && config.at("mcp_allow_reload") == true &&
        config.at("takeover_mode") == "whitelist" && engine_.running();
    const auto persist = [&](FileChanges& files) {
        files.write_json(paths_.whitelist_path, entries);
        if (!reloaded) files.write_json(paths_.proxifyre_config_path,
            (config.at("takeover_mode") == "whitelist" ? compiled : plan(config, entries, rules)).proxifyre_config);
        append_audit(files, "add_whitelist_app", added.at("id").get<std::string>(), reloaded);
    };
    const char* action = "unchanged";
    if (reloaded) action = transition(config, compiled, true, false, persist);
    else {
        FileChanges files;
        try { persist(files); }
        catch (...) { files.restore(); throw; }
    }
    added["reloaded"] = reloaded;
    added["proxifyre_action"] = action;
    added["takeover_mode"] = config.at("takeover_mode");
    return added;
}
json ClearRouteApp::mcp_add_custom_rule(const json& rule) {
    Lock lock(mutex_);
    auto patch = rule;
    patch["source"] = "mcp";
    return change_rules(patch, std::nullopt, true);
}
} // namespace cr
