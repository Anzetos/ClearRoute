#include "core/app.hpp"
#include "core/mcp_server.hpp"

#include <winsock2.h>
#include <windows.h>
#include <chrono>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <thread>

namespace {
using cr::json;

void require(bool condition, const char* description) {
    if (!condition) throw std::runtime_error(description);
}

void remove_fixture(const std::wstring& dir) {
    WIN32_FIND_DATAW child{};
    const auto search = FindFirstFileW((dir + L"\\*").c_str(), &child);
    if (search != INVALID_HANDLE_VALUE) {
        do {
            const std::wstring name = child.cFileName;
            if (name == L"." || name == L"..") continue;
            const auto path = dir + L"\\" + name;
            if ((child.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                !(child.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) remove_fixture(path);
            else if (child.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(path.c_str());
            else DeleteFileW(path.c_str());
        } while (FindNextFileW(search, &child));
        FindClose(search);
    }
    RemoveDirectoryW(dir.c_str());
}

class Fixture {
public:
    Fixture() {
        wchar_t buffer[MAX_PATH + 1]{};
        const auto length = GetTempPathW(MAX_PATH + 1, buffer);
        require(length && length <= MAX_PATH, "temporary directory");
        path = cr::join_path(cr::wide_to_utf8(buffer), u8"ClearRoute-测试-" + cr::generate_uuid_hex());
        require(CreateDirectoryW(cr::utf8_to_wide(path).c_str(), nullptr), "create test workspace");
    }
    ~Fixture() { remove_fixture(cr::utf8_to_wide(path)); }
    std::string path;
};

const std::string sample = u8R"yaml(port: 1234
listeners:
  - {name: former, port: 17901}
proxy-groups:
- name: "Group #1"
  type: select
  proxies:
    - Node A
- {type: select, name: 'Group, ''two''', proxies: ['Node A']}
proxies:
  - {name: Node A, type: ss, server: example.com, port: 443, cipher: aes-128-gcm, password: sample}
  - type: direct
    name: 直连节点
dns:
  enable: true
  listen: ":1053"
rules:
  - DOMAIN-SUFFIX,example.com,Group #1
  - 'IP-CIDR,10.0.0.0/8,DIRECT,no-resolve,src'
  - 'AND,((DOMAIN,example.org),(NETWORK,tcp)),REJECT'
  - MATCH,DIRECT
)yaml";

void test_paths() {
    Fixture temp;
    cr::AppPaths paths(temp.path);
    const auto values = paths.load_settings();
    auto expected = cr::default_settings();
    expected["controller_secret"] = values.at("controller_secret");
    require(values == expected, "default settings schema");
    require(values.at("controller_secret").get<std::string>().size() == 32, "generated controller secret");
    require(values == paths.load_settings(), "stable controller secret");
    auto updated = values;
    updated["mixed_port"] = 8123;
    paths.save_settings(updated);
    require(paths.load_settings() == updated, "settings round trip");
    const auto path = cr::join_path(paths.data_dir, u8"目录\\状态.json");
    const auto data = json{{"name", u8"应用"}, {"array", json::array({1, 2})}};
    cr::atomic_write_json(path, data);
    require(cr::read_json_file(path) == data, "Unicode path and JSON round trip");
    const auto signature = cr::get_file_mtime_size(path);
    cr::atomic_write_json(path, json::array());
    require(cr::read_json_file(path) == json::array(), "atomic replacement");
    require(cr::get_file_mtime_size(path) != signature, "file signature changed");
}

void test_yaml() {
    const auto profile = cr::parse_profile_summary(sample);
    require(profile.proxy_groups == std::vector<std::string>({"Group #1", "Group, 'two'"}), "block and flow groups in order");
    require(profile.nodes == std::vector<std::string>({"Node A", u8"直连节点"}), "nodes and name after type");
    require(profile.rule_count == 4, "block rule count");
    const auto rules = cr::extract_subscription_rules(sample);
    require(rules.at(1).target == "DIRECT" && rules.at(1).value == "10.0.0.0/8", "ignore trailing rule flags");
    require(rules.at(2).value == "((DOMAIN,example.org),(NETWORK,tcp))" && rules.at(2).target == "REJECT",
            "logical rule with nested commas");
    require(rules.at(3).type == "MATCH" && rules.at(3).value.empty(), "MATCH rule");
    const auto flow = cr::parse_profile_summary("proxies: [{name: Foo}, {name: \"Bar, Baz\"}]\n"
        "proxy-groups: [{name: A}, {name: B}]\nrules: [\"DOMAIN,a,DIRECT\", \"MATCH,REJECT\"]\n");
    require(flow.nodes == std::vector<std::string>({"Foo", "Bar, Baz"}) && flow.rule_count == 2,
            "flow arrays");
    std::string large = "proxies: []\nrules:\n";
    for (int i = 0; i < 10000; ++i) large += "  - IP-CIDR,10.0.0.0/8,DIRECT,no-resolve\n";
    const auto started = std::chrono::steady_clock::now();
    const auto summary = cr::parse_profile_summary(large);
    const auto extracted = cr::extract_subscription_rules(large);
    const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
    require(summary.rule_count == 10000 && extracted.size() == 10000, "10,000 rules parsed");
    require(elapsed < 50.0, "10,000 rules in under 50 ms");
    std::cout << "10,000-rule summary and extraction: " << elapsed << " ms\n";

    const auto base64 = cr::parse_subscription_content("dHJvamFuOi8vcGFzc0BleGFtcGxlLmNvbTo0NDMjVHJvamFu", "links.txt");
    require(base64.first == "v2rayn", "base64 format");
    require(cr::parse_profile_summary(base64.second).nodes == std::vector<std::string>{"Trojan"}, "base64 share node");
    const auto plain = cr::parse_subscription_content(
        "vless://8fe0fc2e-3dc0-454e-b43b-cc6c00e9bcad@[2001:db8::2]:443?security=tls&type=ws&path=%2Fws#Example%20VLESS\n"
        "ss://YWVzLTEyOC1nY206cGFzcw@example.com:443#Example%20SS\n");
    require(cr::parse_profile_summary(plain.second).nodes == std::vector<std::string>({"Example VLESS", "Example SS"}),
            "plain VLESS and Shadowsocks links");
    require(cr::parse_subscription_content(sample).first == "clash", "Clash subscription");

    auto settings = cr::default_settings();
    settings["takeover_mode"] = "tun";
    const auto overrides = json::array({{{"type", "DOMAIN"}, {"value", "example.net"}, {"target", "REJECT"}},
        {{"type", "DOMAIN"}, {"value", "ignored.test"}, {"target", "DIRECT"}, {"enabled", false}}});
    const auto compiled = cr::compile_mihomo_config(sample, settings, overrides, {{"wl-one", 17902, false}});
    require(compiled.find("find-process-mode: always") != std::string::npos, "managed process detection");
    require(compiled.find("sniffer:\n") != std::string::npos && compiled.find("parse-pure-ip: true") != std::string::npos &&
            compiled.find("QUIC:") != std::string::npos, "managed sniffer");
    require(compiled.find("tun:\n  enable: true") != std::string::npos, "managed TUN");
    require(compiled.find("listeners:\n  - name: \"wl-one\"") != std::string::npos &&
            compiled.find("udp: false") != std::string::npos, "managed listener");
    require(compiled.find("former") == std::string::npos && compiled.find("port: 1234") == std::string::npos &&
            compiled.find("dns:\n  enable: true") != std::string::npos, "strip conflicting keys and keep DNS");
    require(cr::extract_subscription_rules(compiled).front().value == "example.net", "prepend enabled rules");
    require(compiled.find("ignored.test") == std::string::npos, "skip disabled rule");
}

void test_hybrid() {
    auto settings = cr::default_settings();
    settings["takeover_mode"] = "whitelist";
    settings["active_profile_id"] = "primary";
    const auto entries = json::array({
        {{"id", "one"}, {"name", "Alpha"}, {"path", "Alpha.exe"}, {"protocols", json::array({"TCP"})}},
        {{"id", "two"}, {"name", "Bravo"}, {"path", "Bravo.exe"}, {"protocols", json::array({"TCP", "UDP"})},
         {"route", {{"custom", true}, {"profile_id", "secondary"}, {"mode", "global"}, {"node", "Node A"}}}},
        {{"id", "three"}, {"name", "Charlie"}, {"path", "Charlie.exe"}, {"enabled", false}}
    });
    const auto plan = cr::compile_hybrid_plan(settings, [](const std::string& id) {
        require(id == "primary" || id == "secondary", "known profile");
        return sample;
    }, entries, json::array());
    require(plan.secondary_instances.size() == 1, "one secondary instance");
    const auto& secondary = plan.secondary_instances.front();
    require(secondary.port == 7891 && secondary.controller_port == 19091 && secondary.selection_target == "Node A",
            "secondary ports and node");
    require(secondary.config_yaml.find("wl-two") != std::string::npos &&
            secondary.config_yaml.find("udp: true") != std::string::npos &&
            secondary.config_yaml.find(":1053") == std::string::npos, "secondary listener and DNS isolation");
    require(plan.main_config_yaml.find("wl-one") != std::string::npos && plan.main_config_yaml.find("udp: false") != std::string::npos,
            "main listener");
    const auto& proxies = plan.proxifyre_config.at("proxies");
    require(proxies.size() == 2 && proxies.at(0).at("supportedProtocols") == json::array({"TCP"}) &&
            proxies.at(1).at("supportedProtocols") == json::array({"TCP", "UDP"}), "per-app protocols");
    require(proxies.at(0).at("socks5ProxyEndpoint") == "127.0.0.1:17902" &&
            proxies.at(1).at("socks5ProxyEndpoint") == "127.0.0.1:17903", "distinct endpoints skip reserved port");
}

void test_profiles() {
    Fixture temp;
    cr::AppPaths paths(temp.path);
    cr::ProfileStore profiles(paths);
    const auto added = profiles.add("First", sample);
    const auto id = added.at("id").get<std::string>();
    require(profiles.list().size() == 1 && profiles.get_yaml(id) == sample &&
            added.at("filename") == id + ".yaml", "add and list profile");
    require(profiles.get_summary(id).rule_count == 4 && profiles.get_summary(id).rule_count == 4, "cached profile summary");
    const auto local = cr::join_path(paths.profiles_dir, added.at("filename").get<std::string>());
    cr::atomic_write_text(local, "proxies: []\nrules: [\"MATCH,DIRECT\"]\n");
    require(profiles.get_summary(id).rule_count == 1, "invalidate summary after file changes");
    profiles.update(id, sample);
    require(profiles.get_summary(id).rule_count == 4, "invalidate summary after store update");
    profiles.remove(id);
    require(profiles.list().empty() && !cr::file_exists(local), "delete profile");

    cr::atomic_write_json(cr::join_path(paths.profiles_dir, "index.json"), json::array({{{"id", "legacy"}, {"name", "Legacy"}}}));
    cr::atomic_write_text(cr::join_path(paths.profiles_dir, "legacy.yaml"), sample);
    require(profiles.get_summary("legacy").nodes.size() == 2, "Python index without filename");
    profiles.remove("legacy");
    cr::atomic_write_json(cr::join_path(paths.profiles_dir, "index.json"),
        json::array({{{"id", "legacy"}, {"name", "Legacy"}, {"filename", "original-download.yaml"}}}));
    cr::atomic_write_text(cr::join_path(paths.profiles_dir, "legacy.yaml"), sample);
    require(profiles.get_yaml("legacy") == sample && profiles.get_summary("legacy").rule_count == 4,
            "Python filename is source metadata");
    profiles.remove("legacy");
}

class ControllerFixture {
public:
    ControllerFixture() {
        WSADATA version{};
        require(WSAStartup(MAKEWORD(2, 2), &version) == 0, "Winsock fixture startup");
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener_ == INVALID_SOCKET) {
            WSACleanup();
            throw std::runtime_error("controller fixture socket");
        }
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        int length = sizeof(local);
        if (bind(listener_, reinterpret_cast<sockaddr*>(&local), sizeof(local)) != 0 ||
            getsockname(listener_, reinterpret_cast<sockaddr*>(&local), &length) != 0 ||
            listen(listener_, 2) != 0) {
            closesocket(listener_);
            WSACleanup();
            throw std::runtime_error("bind controller fixture socket");
        }
        port = ntohs(local.sin_port);
        worker_ = std::thread([this] { serve(); });
    }
    ~ControllerFixture() {
        closesocket(listener_);
        worker_.join();
        WSACleanup();
    }
    int port = 0;
private:
    void serve() const {
        int bytes = 0;
        for (;;) {
            const auto client = accept(listener_, nullptr, nullptr);
            if (client == INVALID_SOCKET) return;
            DWORD timeout = 1000;
            setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout));
            std::string request;
            char buffer[2048];
            while (request.find("\r\n\r\n") == std::string::npos) {
                const auto amount = recv(client, buffer, sizeof(buffer), 0);
                if (amount <= 0) break;
                request.append(buffer, amount);
            }
            bytes += 200;
            const auto body = json{{"uploadTotal", bytes}, {"downloadTotal", 2 * bytes},
                {"connections", json::array({{{"id", "fixture"}, {"metadata", {{"inboundName", "wl-demo"},
                    {"process", "ProxiFyre.exe"}}}}})}}.dump();
            const auto response = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " +
                                  std::to_string(body.size()) + "\r\n\r\n" + body;
            size_t written = 0;
            while (written < response.size()) {
                const auto count = send(client, response.data() + written, static_cast<int>(response.size() - written), 0);
                if (count <= 0) break;
                written += count;
            }
            shutdown(client, SD_BOTH);
            closesocket(client);
        }
    }
    SOCKET listener_ = INVALID_SOCKET;
    std::thread worker_;
};

void test_app() {
    Fixture temp;
    ControllerFixture controller;
    cr::ClearRouteApp app(temp.path);
    auto settings = app.settings();
    settings["controller_port"] = controller.port;
    settings["takeover_mode"] = "whitelist";
    app.paths().save_settings(settings);
    const std::string path = u8"D:\\示例\\App.exe";
    cr::atomic_write_json(app.paths().whitelist_path,
        json::array({{{"id", "demo"}, {"name", u8"应用 精确名称"}, {"path", path}, {"enabled", true}}}));
    const auto initial = app.get_dashboard(false);
    require(!initial.contains("connections") && initial.at("traffic").at("upload_total") == 200,
            "traffic totals without returning connection rows");
    const auto subsequent = app.get_dashboard(false);
    require(subsequent.at("traffic").at("download_total") == 800 && subsequent.at("traffic").at("upload") > 0,
            "live rates without returning connection rows");
    const auto details = app.get_dashboard(true);
    const auto& metadata = details.at("connections").at(0).at("metadata");
    require(metadata.at("resolvedProcess") == u8"应用 精确名称" && metadata.at("resolvedProcessPath") == path,
            "inbound listener resolves exact app name and path");
}

void test_whitelist_mutation_outcomes() {
    Fixture temp;
    cr::ClearRouteApp app(temp.path);
    auto settings = app.settings();
    settings["takeover_mode"] = "whitelist";
    app.paths().save_settings(settings);
    const auto added = app.add_whitelist_entries(json::array({
        {{"name", "Audit fixture"}, {"path", "C:\\AuditFixture\\app.exe"}}
    }));
    require(added.at("entries").size() == 1 && added.at("takeover_mode") == "whitelist" &&
            added.at("proxifyre_action") == "unchanged", "Adding an entry with the engine stopped leaves ProxiFyre in standby");
    const auto id = added.at("entries").at(0).at("id").get<std::string>();
    const auto disabled = app.update_whitelist_item(id, {{"enabled", false}});
    require(disabled.at("enabled") == false && disabled.at("takeover_mode") == "whitelist" &&
            disabled.at("proxifyre_action") == "unchanged", "Disabling an entry in standby does not report a stop");
    require(cr::read_json_file(app.paths().proxifyre_config_path).at("proxies").empty(),
            "Disabling the last entry produces an empty ProxiFyre configuration");
    const auto deleted = app.delete_whitelist_item(id);
    require(deleted.at("id") == id && deleted.at("takeover_mode") == "whitelist" &&
            deleted.at("proxifyre_action") == "unchanged" && app.list_whitelist().empty(),
            "Deleting a disabled entry reports the actual standby outcome");
    app.set_takeover_mode("off");
    const auto empty = app.add_whitelist_entries(json::array());
    require(empty.at("entries").empty() && empty.at("takeover_mode") == "off" &&
            empty.at("proxifyre_action") == "unchanged", "An empty batch reports the current mode");
}

void test_proxy_restore_values() {
    cr::SystemProxy snapshot;
    auto values = cr::proxy_restore_values(snapshot);
    require(!values.enable && !values.server && !values.bypass, "Absent proxy values are deleted on restore");
    snapshot.has_enable = true;
    snapshot.has_server = true;
    values = cr::proxy_restore_values(snapshot);
    require(values.enable == 0 && values.server == "" && !values.bypass,
            "Present disabled and empty values differ from absent values");
    snapshot.enabled = 2;
    snapshot.has_server = false;
    snapshot.has_override = true;
    snapshot.bypass = "<local>";
    values = cr::proxy_restore_values(snapshot);
    require(values.enable == 2 && !values.server && values.bypass == "<local>",
            "Restore preserves the original DWORD and each independent presence flag");
}

void test_kernel_staging_cleanup() {
    Fixture temp;
    const auto archive = cr::join_path(temp.path, "mihomo.zip");
    const auto staging = cr::join_path(temp.path, "mihomo.new");
    const auto backup = cr::join_path(temp.path, "mihomo.bak");
    cr::atomic_write_text(backup, "previous executable");
    try {
        cr::KernelStagingFiles files{archive, staging};
        cr::atomic_write_text(archive, "archive");
        cr::atomic_write_text(staging, "candidate");
        throw std::runtime_error("installation lock failed");
    } catch (const std::runtime_error& failure) {
        require(std::string(failure.what()) == "installation lock failed", "Unexpected staging fixture failure");
    }
    require(!cr::file_exists(archive) && !cr::file_exists(staging) &&
            cr::read_file_utf8(backup) == "previous executable", "Unwinding removes staging and preserves rollback backup");
}

void test_mcp() {
    Fixture temp;
    cr::ClearRouteApp app(temp.path);
    app.settings();
    std::istringstream input(
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2025-03-26\"}}\n"
        "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/initialized\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/list\"}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"add_custom_rule\","
        "\"arguments\":{\"type\":\"DOMAIN\",\"value\":\"example.com\",\"target\":\"DIRECT\"}}}\n");
    std::ostringstream output;
    cr::run_mcp_server(app, input, output);
    std::istringstream responses(output.str());
    std::string response;
    std::getline(responses, response);
    const auto initialized = json::parse(response).at("result");
    require(initialized.at("protocolVersion") == "2025-03-26", "initialize MCP protocol");
    require(std::string(cr::CR_VERSION) == "1.0.0" && initialized.at("serverInfo").at("version") == cr::CR_VERSION,
            "MCP reports the shared ClearRoute version");
    std::getline(responses, response);
    const auto tools = json::parse(response).at("result").at("tools");
    require(tools.size() == 8 && tools.at(0).at("name") == "get_status" &&
            tools.at(7).at("name") == "add_custom_rule", "list eight MCP tools");
    std::getline(responses, response);
    const auto denied = json::parse(response);
    require(denied.at("id") == 3 && denied.at("result").at("isError") == true &&
            response.find("Permission denied") != std::string::npos, "deny MCP write");
    require(app.list_custom_rules().empty() && !cr::file_exists(app.paths().mcp_audit_log_path),
            "denied write leaves rules and audit log untouched");

    app.update_settings({{"mcp_allow_write", true}});
    const auto accepted = app.mcp_add_custom_rule({{"type", "DOMAIN"}, {"value", "example.com"}, {"target", "DIRECT"}});
    const auto audit = json::parse(cr::read_file_utf8(app.paths().mcp_audit_log_path));
    require(audit.at("id") == accepted.at("id") && audit.at("tool") == "add_custom_rule" &&
            app.list_custom_rules().size() == 1, "accepted MCP write compiles, persists and is audited");
}

void test_profile_rename_and_missing_yaml() {
    Fixture temp;
    cr::ClearRouteApp app(temp.path);
    const auto p1 = cr::join_path(temp.path, "one.yaml");
    const auto p2 = cr::join_path(temp.path, "two.yaml");
    cr::atomic_write_text(p1, sample);
    cr::atomic_write_text(p2, sample);
    const auto first = app.import_profile(p1);
    const auto second = app.import_profile(p2);
    require(app.settings().at("active_profile_id") == "", "importing does not auto-activate");

    const auto id1 = first.at("id").get<std::string>();
    const auto renamed = app.rename_profile(id1, "My Custom Sub");
    require(renamed.at("name") == "My Custom Sub", "rename succeeds");

    bool dup_threw = false;
    try { app.rename_profile(id1, second.at("name").get<std::string>()); }
    catch (const std::invalid_argument&) { dup_threw = true; }
    require(dup_threw, "rename rejects duplicate name");

    bool sep_threw = false;
    try { app.rename_profile(id1, "---"); }
    catch (const std::invalid_argument&) { sep_threw = true; }
    require(sep_threw, "rename rejects menu separator name");

    // Missing YAML file should not break list_profiles() and should self-heal on re-import
    cr::remove_file(renamed.at("file_path").get<std::string>());
    const auto listed = app.list_profiles();
    require(listed.size() == 2 && listed.at(0).at("missing_file") == true, "missing YAML degrades gracefully");
    const auto healed = app.import_profile(p1);
    require(healed.at("id") == id1 && healed.at("missing_file") == false &&
            healed.at("name") == "My Custom Sub", "re-import heals missing YAML and keeps renamed display name");
}
} // namespace

int main() {
    try {
        test_paths();
        test_yaml();
        test_hybrid();
        test_profiles();
        test_app();
        test_whitelist_mutation_outcomes();
        test_proxy_restore_values();
        test_kernel_staging_cleanup();
        test_profile_rename_and_missing_yaml();
        test_mcp();
        std::cout << "All core tests passed.\n";
        return 0;
    } catch (const std::exception& failure) {
        std::cerr << "test_core: " << failure.what() << '\n';
        return 1;
    }
}

