#include "mcp_server.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <winhttp.h>
#include <algorithm>
#include <cmath>
#include <future>
#include <iostream>
#include <regex>
#include <set>
#include <stdexcept>

namespace cr {
namespace {
struct Tool {
    const char* name;
    const char* description;
    std::map<std::string, std::string> properties;
    std::vector<std::string> required;
    bool read_only;
};
const std::vector<Tool>& tools() {
    static const std::vector<Tool> definitions{
        {"get_status", "Show engine, takeover and MCP permission status", {}, {}, true},
        {"get_whitelist_coverage", "Check which whitelist entries cover an application",
            {{"process_name_or_path", "string"}}, {}, true},
        {"list_connections", "List active connections and resolved applications",
            {{"limit", "integer"}, {"process_filter", "string"}, {"host_filter", "string"}}, {}, true},
        {"get_rules_summary", "Count subscription rules and list custom overrides",
            {{"profile_id", "string"}}, {}, true},
        {"test_url_connectivity", "Compare direct and Mihomo connectivity to a public HTTP(S) URL",
            {{"url", "string"}, {"timeout", "number"}}, {"url"}, true},
        {"get_diagnostics", "Show local routing diagnostics and configuration counts", {}, {}, true},
        {"add_whitelist_app", "Save one whitelist application after compiling the proposed configuration",
            {{"name", "string"}, {"path", "string"}, {"apply", "boolean"}}, {"name", "path"}, false},
        {"add_custom_rule", "Save one scoped custom rule after compiling the proposed configuration",
            {{"type", "string"}, {"rule_type", "string"}, {"value", "string"}, {"target", "string"}},
            {"value", "target"}, false},
    };
    return definitions;
}
const Tool& find_tool(const std::string& name) {
    const auto match = std::find_if(tools().begin(), tools().end(), [&](const Tool& tool) { return name == tool.name; });
    if (match == tools().end()) throw std::invalid_argument("Unknown tool: " + name);
    return *match;
}
json describe_tools() {
    auto output = json::array();
    for (const auto& tool : tools()) {
        auto properties = json::object();
        for (const auto& field : tool.properties) properties[field.first] = {{"type", field.second}};
        json schema{{"type", "object"}, {"properties", properties}, {"required", tool.required},
                    {"additionalProperties", false}};
        if (std::string(tool.name) == "add_custom_rule")
            schema["oneOf"] = json::array({{{"required", json::array({"type"})}},
                                          {{"required", json::array({"rule_type"})}}});
        output.push_back({{"name", tool.name}, {"description", tool.description},
                          {"inputSchema", schema},
                          {"annotations", {{"readOnlyHint", tool.read_only}, {"destructiveHint", false}}}});
    }
    return {{"tools", output}};
}
void validate_arguments(const Tool& tool, const json& arguments) {
    if (!arguments.is_object()) throw std::invalid_argument("Tool arguments must be an object");
    for (const auto& key : tool.required)
        if (!arguments.contains(key)) throw std::invalid_argument("Missing tool argument: " + key);
    for (auto entry = arguments.begin(); entry != arguments.end(); ++entry) {
        const auto found = tool.properties.find(entry.key());
        if (found == tool.properties.end()) throw std::invalid_argument("Unknown tool argument: " + entry.key());
        const auto& type = found->second;
        if ((type == "string" && !entry->is_string()) || (type == "boolean" && !entry->is_boolean()) ||
            (type == "integer" && !entry->is_number_integer()) || (type == "number" && !entry->is_number()))
            throw std::invalid_argument("Invalid argument type: " + entry.key());
    }
}
std::wstring identity(const std::string& value) {
    auto wide = utf8_to_wide(value);
    std::replace(wide.begin(), wide.end(), L'/', L'\\');
    while (!wide.empty() && wide.back() == L'\\') wide.pop_back();
    if (!wide.empty()) CharLowerBuffW(wide.data(), wide.size());
    return wide;
}
bool matches(const std::string& pattern, const std::string& application) {
    const auto key = identity(pattern), value = identity(application);
    if (key.empty() || value.empty()) return false;
    if (key == value) return true;
    const auto slash = key.find_last_of(L'\\');
    const bool exe = key.size() > 4 && key.substr(key.size() - 4) == L".exe";
    if (slash == std::wstring::npos) return key == value.substr(value.find_last_of(L'\\') + 1);
    if (value.find(L'\\') == std::wstring::npos) return exe && key.substr(slash + 1) == value;
    return !exe && value.compare(0, key.size() + 1, key + L"\\") == 0;
}
json coverage(ClearRouteApp& app, const std::string& process) {
    auto rows = json::array();
    bool covered = false;
    const auto settings = app.settings();
    for (const auto& item : app.list_whitelist()) {
        auto paths = item.value("app_names", item.value("appNames", json::array()));
        const auto path = item.value("path", std::string{});
        paths.push_back(path.empty() ? item.value("name", std::string{}) : path);
        if (!process.empty() && std::none_of(paths.begin(), paths.end(), [&](const json& candidate) {
                return matches(candidate.get<std::string>(), process);
            })) continue;
        const bool enabled = item.value("enabled", true);
        covered |= enabled;
        rows.push_back({{"id", item.at("id")}, {"name", item.value("name", std::string{})},
                        {"path", path}, {"enabled", enabled}, {"protocols", normalize_protocols(item.value("protocols", json()))},
                        {"route", item.value("route", json::object())}});
    }
    return {{"entries", rows}, {"covered", covered}, {"takeover_mode", settings.at("takeover_mode")},
            {"whitelist_active", settings.at("takeover_mode") == "whitelist"}, {"application", process}};
}
json status(ClearRouteApp& app) {
    auto data = app.get_dashboard(false);
    const auto& configuration = data.at("settings");
    json settings = json::object();
    for (const char* key : {"takeover_mode", "proxy_mode", "mixed_port", "controller_port",
                             "custom_rules_enabled", "mcp_allow_write", "mcp_allow_reload"})
        settings[key] = configuration.at(key);
    data["settings"] = std::move(settings);
    if (data.at("active_profile").is_object()) {
        const auto current = data.at("active_profile");
        data["active_profile"] = {{"id", current.at("id")}, {"name", current.at("name")},
                                  {"format", current.value("format", std::string{})},
                                  {"rule_count", current.at("rule_count")}};
    }
    return data;
}
json active_connections(ClearRouteApp& app, const json& arguments) {
    const auto limit_arg = arguments.value("limit", json(50));
    if (limit_arg < 1 || limit_arg > 200) throw std::invalid_argument("Connection limit must be from 1 to 200");
    const auto limit = limit_arg.get<size_t>();
    const auto process_filter = identity(arguments.value("process_filter", std::string{}));
    const auto host_filter = identity(arguments.value("host_filter", std::string{}));
    const auto snapshot = app.get_dashboard(true);
    auto connections = json::array();
    for (const auto& connection : snapshot.at("connections")) {
        const auto metadata = connection.value("metadata", json::object());
        const auto process = metadata.value("resolvedProcess", metadata.value("process", std::string{}));
        const auto path = metadata.value("resolvedProcessPath", metadata.value("processPath", std::string{}));
        const auto host = metadata.value("host", std::string{});
        const auto address = metadata.value("destinationIP", std::string{});
        if (!process_filter.empty() && identity(process).find(process_filter) == std::wstring::npos &&
            identity(path).find(process_filter) == std::wstring::npos) continue;
        if (!host_filter.empty() && identity(host).find(host_filter) == std::wstring::npos &&
            identity(address).find(host_filter) == std::wstring::npos) continue;
        auto details = json{{"resolvedProcess", process}, {"resolvedProcessPath", path}};
        for (const char* key : {"network", "type", "host", "destinationIP", "destinationPort", "inboundName"})
            if (metadata.contains(key)) details[key] = metadata.at(key);
        json row = {{"metadata", details}};
        for (const char* key : {"id", "controller_port", "upload", "download", "start", "rule", "rulePayload", "chains"})
            if (connection.contains(key)) row[key] = connection.at(key);
        connections.push_back(std::move(row));
        if (connections.size() == limit) break;
    }
    return {{"connections", connections}, {"engine_running", snapshot.at("engine").at("running")},
            {"unavailable_controllers", snapshot.value("unavailable_controllers", json::array())}};
}
json rules_summary(ClearRouteApp& app, const std::string& profile) {
    const auto rules = app.list_subscription_rules(profile);
    const auto custom = app.list_custom_rules();
    std::map<std::string, size_t> counts;
    for (const auto& rule : rules) ++counts[rule.type];
    return {{"subscription_count", rules.size()}, {"subscription_types", counts},
            {"custom_count", custom.size()}, {"custom_rules", custom}};
}

bool public_address(const sockaddr& address) {
    if (address.sa_family == AF_INET) {
        const auto bytes = reinterpret_cast<const sockaddr_in&>(address).sin_addr.S_un.S_un_b;
        const auto a = bytes.s_b1, b = bytes.s_b2, c = bytes.s_b3;
        return a != 0 && a != 10 && a != 127 && a < 224 &&
               !(a == 100 && b >= 64 && b <= 127) && !(a == 169 && b == 254) &&
               !(a == 172 && b >= 16 && b <= 31) &&
               !(a == 192 && (b == 168 || (b == 0 && (c == 0 || c == 2)) ||
                              (b == 88 && c == 99))) &&
               !(a == 198 && (b == 18 || b == 19 || (b == 51 && c == 100))) &&
               !(a == 203 && b == 0 && c == 113);
    }
    if (address.sa_family == AF_INET6) {
        const auto* v6 = reinterpret_cast<const sockaddr_in6&>(address).sin6_addr.u.Byte;
        return (v6[0] & 0xe0) == 0x20 && !(v6[0] == 0x20 && v6[1] == 2) &&
               !(v6[0] == 0x20 && v6[1] == 0x01 && (v6[2] < 2 || (v6[2] == 0x0d && v6[3] == 0xb8))) &&
               !(v6[0] == 0x3f && v6[1] == 0xff);
    }
    return false;
}
std::string resolve_public(const std::wstring& host) {
    WSADATA data{};
    if (WSAStartup(MAKEWORD(2, 2), &data)) throw std::runtime_error("Could not initialize Winsock");
    struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
    ADDRINFOW hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    ADDRINFOW* records = nullptr;
    if (GetAddrInfoW(host.c_str(), nullptr, &hints, &records)) return {};
    std::unique_ptr<ADDRINFOW, decltype(&FreeAddrInfoW)> addresses(records, FreeAddrInfoW);
    std::string ip;
    bool ipv4 = false;
    for (auto* address = records; address; address = address->ai_next) {
        if (!address->ai_addr || !public_address(*address->ai_addr))
            throw std::invalid_argument("URL must resolve exclusively to public IP addresses");
        const bool v4 = address->ai_family == AF_INET;
        if (!ip.empty() && (!v4 || ipv4)) continue;
        wchar_t text[INET6_ADDRSTRLEN]{};
        void* bytes = v4 ? static_cast<void*>(&reinterpret_cast<sockaddr_in*>(address->ai_addr)->sin_addr) :
                           static_cast<void*>(&reinterpret_cast<sockaddr_in6*>(address->ai_addr)->sin6_addr);
        if (!InetNtopW(address->ai_family, bytes, text, INET6_ADDRSTRLEN))
            throw std::runtime_error("Could not format resolved address");
        ipv4 = v4;
        ip = wide_to_utf8(text);
    }
    return ip;
}
std::string bracket(const std::string& host) {
    if (!host.empty() && host.front() == '[') return host;
    return host.find(':') == std::string::npos ? host : "[" + host + "]";
}
json diagnose_url(ClearRouteApp& app, const std::string& url, double timeout_seconds) {
    if (url.empty() || url.size() > 8192 || url.find_first_of(" \t\r\n\\") != std::string::npos ||
        url.find('\0') != std::string::npos || !std::isfinite(timeout_seconds) ||
        timeout_seconds < 0.1 || timeout_seconds > 15)
        throw std::invalid_argument("A public HTTP(S) URL and timeout from 0.1 to 15 seconds are required");
    const auto address = utf8_to_wide(url.substr(0, url.find('#')));
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = parts.dwUserNameLength = parts.dwPasswordLength = DWORD(-1);
    if (!WinHttpCrackUrl(address.c_str(), 0, 0, &parts) || !parts.dwHostNameLength ||
        (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS) ||
        parts.dwUserNameLength || parts.dwPasswordLength)
        throw std::invalid_argument("A public HTTP(S) URL without credentials is required");
    std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    if (host.front() == L'[' && host.back() == L']') host = host.substr(1, host.size() - 2);
    if (host.empty() || host.find_first_of(L"%/@?#\\") != std::wstring::npos)
        throw std::invalid_argument("Invalid URL hostname");
    const auto ip = resolve_public(host);
    if (ip.empty()) return {{"direct_ok", false}, {"proxy_ok", false},
        {"errors", {{"direct", "DNS resolution failed"}, {"proxy", "DNS resolution failed"}}},
        {"latency_ms", {{"direct", nullptr}, {"proxy", nullptr}}}};
    const auto curl = join_path(windows_system_directory(), "curl.exe");
    const auto proxy_port = app.settings().at("mixed_port").get<int>();
    const auto port = std::to_string(parts.nPort);
    const auto pinned = "::" + bracket(ip) + ":" + port;
    // --connect-to pins the socket or CONNECT target, retaining the origin for TLS and HTTP.
    // Curl's config file, environment proxy and redirects cannot change the destination.
    const auto probe = [&](bool proxy) {
        const auto start = std::chrono::steady_clock::now();
        std::vector<std::string> args{"-q", "--globoff", "--silent", "--head", "--output", "NUL",
            "--write-out", "%{http_code}", "--proto", "=http,https", "--max-time",
            std::to_string(timeout_seconds), "--connect-to", pinned,
            "--proxy", proxy ? "http://127.0.0.1:" + std::to_string(proxy_port) : "",
            "--noproxy", "", "--url", wide_to_utf8(address)};
        if (proxy) args.push_back("--proxytunnel");
        bool ok = false;
        std::string error;
        try {
            const auto result = capture_command(curl, args, static_cast<unsigned>(timeout_seconds * 1000) + 1000);
            if (result.exit_code) error = "Connection failed (curl " + std::to_string(result.exit_code) + ")";
            else if (result.output.size() != 3 || result.output.find_first_not_of("0123456789") != std::string::npos)
                error = "No HTTP response";
            else {
                const auto status = std::stoi(result.output);
                ok = status >= 100 && status < 500 && (!proxy || status != 407);
                if (!ok) error = "HTTP " + result.output;
            }
        } catch (const std::exception&) { error = "Could not run the Windows HTTP diagnostic"; }
        const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - start).count();
        return std::make_tuple(ok, error.empty() ? json() : json(error), elapsed);
    };
    auto pending = std::async(std::launch::async, probe, true);
    const auto direct = probe(false), proxy = pending.get();
    return {{"direct_ok", std::get<0>(direct)}, {"proxy_ok", std::get<0>(proxy)},
            {"errors", {{"direct", std::get<1>(direct)}, {"proxy", std::get<1>(proxy)}}},
            {"latency_ms", {{"direct", std::get<2>(direct)}, {"proxy", std::get<2>(proxy)}}}};
}
json sanitize(json value, const std::string& secret) {
    if (value.is_object()) {
        for (auto entry = value.begin(); entry != value.end(); ++entry) entry.value() = sanitize(std::move(entry.value()), secret);
    } else if (value.is_array()) {
        for (auto& entry : value) entry = sanitize(std::move(entry), secret);
    } else if (value.is_string()) {
        auto text = value.get<std::string>();
        if (!secret.empty()) {
            for (size_t offset = 0; (offset = text.find(secret, offset)) != std::string::npos; offset += 10)
                text.replace(offset, secret.size(), "[redacted]");
        }
        if (text.find("://") != std::string::npos) {
            static const std::regex urls(R"([A-Za-z][A-Za-z0-9+.-]*://[^\s<>"]+)");
            text = std::regex_replace(text, urls, "[url]");
        }
        value = std::move(text);
    }
    return value;
}
json call_tool(ClearRouteApp& app, const std::string& name, const json& args) {
    if (name == "get_status") return status(app);
    if (name == "get_whitelist_coverage") return coverage(app, args.value("process_name_or_path", std::string{}));
    if (name == "list_connections") return active_connections(app, args);
    if (name == "get_rules_summary") return rules_summary(app, args.value("profile_id", std::string{}));
    if (name == "test_url_connectivity") return diagnose_url(app, args.at("url").get<std::string>(), args.value("timeout", 5.0));
    if (name == "get_diagnostics") {
        auto result = status(app);
        const auto rows = app.list_whitelist();
        size_t enabled = 0;
        for (const auto& row : rows) if (row.value("enabled", true)) ++enabled;
        result["whitelist_enabled_count"] = enabled;
        result["custom_rules_enabled_count"] = 0;
        for (const auto& rule : app.list_custom_rules()) if (rule.value("enabled", true))
            result["custom_rules_enabled_count"] = result.at("custom_rules_enabled_count").get<unsigned>() + 1;
        return result;
    }
    if (name == "add_whitelist_app") return app.mcp_add_whitelist_app(args, args.value("apply", false));
    if (args.contains("type") == args.contains("rule_type"))
        throw std::invalid_argument("Supply one of type or rule_type");
    return app.mcp_add_custom_rule({{"type", args.contains("type") ? args.at("type") : args.at("rule_type")},
                                    {"value", args.at("value")}, {"target", args.at("target")}});
}

json rpc_error(const json& id, int code, const char* message) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}
json tool_result(const json& payload, bool error = false) {
    json result{{"content", json::array({{{"type", "text"}, {"text", payload.dump()}}})}};
    if (error) result["isError"] = true;
    else result["structuredContent"] = payload;
    return result;
}
} // namespace

json handle_mcp_request(ClearRouteApp& app, const json& request) {
    if (request.is_array()) {
        if (request.empty()) return rpc_error(nullptr, -32600, "Invalid Request");
        auto batch = json::array();
        for (const auto& item : request) {
            auto response = item.is_array() ? rpc_error(nullptr, -32600, "Invalid Request") : handle_mcp_request(app, item);
            if (!response.is_null()) batch.push_back(std::move(response));
        }
        return batch.empty() ? json() : batch;
    }
    if (!request.is_object() || !request.contains("jsonrpc") || request.at("jsonrpc") != "2.0" ||
        !request.contains("method") || !request.at("method").is_string())
        return rpc_error(nullptr, -32600, "Invalid Request");
    if (!request.contains("id")) return nullptr;
    const auto id = request.at("id");
    if (!id.is_null() && !id.is_number() && !id.is_string()) return rpc_error(nullptr, -32600, "Invalid Request");
    const auto method = request.at("method").get<std::string>();
    const auto params = request.value("params", json::object());
    if (!params.is_object()) return rpc_error(id, -32602, "Invalid params");
    json result;
    if (method == "initialize") {
        static const std::set<std::string> versions{"2024-11-05", "2025-03-26", "2025-06-18", "2025-11-25"};
        const auto version = params.value("protocolVersion", json());
        result = {{"protocolVersion", version.is_string() && versions.count(version.get<std::string>()) ? version : json("2025-11-25")},
                  {"serverInfo", {{"name", "clearroute"}, {"version", CR_VERSION}}},
                  {"capabilities", {{"tools", json::object()}}}};
    } else if (method == "ping") result = json::object();
    else if (method == "tools/list") result = describe_tools();
    else if (method == "tools/call") {
        if (!params.contains("name") || !params.at("name").is_string()) return rpc_error(id, -32602, "Invalid tool name");
        const auto name = params.at("name").get<std::string>();
        const auto args = params.value("arguments", json::object());
        std::string secret;
        try {
            const auto& tool = find_tool(name);
            const auto settings = app.settings();
            secret = settings.at("controller_secret").get<std::string>();
            if (!tool.read_only && settings.at("mcp_allow_write") != true)
                throw std::invalid_argument("Permission denied. Enable mcp_allow_write in ClearRoute settings.");
            validate_arguments(tool, args);
            result = tool_result(sanitize(call_tool(app, name, args), secret));
        } catch (const std::exception& error) {
            result = tool_result(sanitize(json{{"error", error.what()}}, secret), true);
        }
    } else return rpc_error(id, -32601, "Method not found");
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", result}};
}
void run_mcp_server(ClearRouteApp& app, std::istream& input, std::ostream& output) {
    for (std::string line; std::getline(input, line);) {
        if (line.find_first_not_of(" \t\r\n") == std::string::npos) continue;
        auto request = json::parse(line, nullptr, false);
        auto response = request.is_discarded() ? rpc_error(nullptr, -32700, "Parse error") : handle_mcp_request(app, request);
        if (!response.is_null()) output << response.dump(-1, ' ', false, json::error_handler_t::replace) << '\n' << std::flush;
        if (!output) throw std::runtime_error("Could not write MCP response");
    }
    if (!input.eof()) throw std::runtime_error("Could not read MCP request");
}
void run_mcp_server(ClearRouteApp& app) { run_mcp_server(app, std::cin, std::cout); }
} // namespace cr
