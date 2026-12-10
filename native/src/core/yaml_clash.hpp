#pragma once

#include "paths.hpp"
#include <functional>
#include <vector>

namespace cr {
struct RuleEntry { std::string type, value, target, raw_line; };
struct ProfileSummary {
    std::vector<std::string> proxy_groups, nodes;
    int rule_count = 0;
};
ProfileSummary parse_profile_summary(const std::string& yaml_text);
std::vector<std::string> profile_rule_providers(const std::string& yaml_text);
std::vector<RuleEntry> extract_subscription_rules(const std::string& yaml_text);
std::pair<std::string, std::string> parse_subscription_content(
    const std::string& raw_bytes, const std::string& filename_hint = {});

struct ListenerSpec { std::string name; int port; bool udp = true; };
std::vector<std::string> normalize_protocols(const json& protocols);
std::string compile_mihomo_config(const std::string& base_yaml, const json& settings,
    const json& custom_rules, const std::vector<ListenerSpec>& listeners = {},
    bool is_secondary = false, const std::string& secondary_mode = {});
struct SecondaryPlan {
    int port = 0, controller_port = 0;
    std::string profile_id, mode, node, config_yaml, selection_target;
};
struct HybridPlan {
    std::string main_config_yaml;
    std::vector<SecondaryPlan> secondary_instances;
    json proxifyre_config;
};
using GetYamlFn = std::function<std::string(const std::string&)>;
HybridPlan compile_hybrid_plan(const json& settings, const GetYamlFn& get_yaml,
    const json& whitelist, const json& custom_rules);
} // namespace cr
