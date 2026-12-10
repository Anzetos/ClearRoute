#include "yaml_clash.hpp"
#include "http_client.hpp"

#include <windows.h>
#include <algorithm>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <tuple>

namespace cr {
namespace {
using View = std::string_view;

bool space(char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; }
View trim(View value) {
    while (!value.empty() && space(value.front())) value.remove_prefix(1);
    while (!value.empty() && space(value.back())) value.remove_suffix(1);
    return value;
}
bool starts(View value, View prefix) { return value.substr(0, prefix.size()) == prefix; }
bool blank(View value) { return value.empty() || value.front() == '#'; }
bool bullet(View value) { return starts(value, "-") && (value.size() == 1 || space(value[1])); }

struct TokenState {
    char quote = 0;
    bool escape = false;
    int depth = 0;
    bool at_start = true;

    void step(char ch, char next = '\0', bool parentheses = false) {
        if (quote) {
            if (escape) escape = false;
            else if ((quote == '"' && ch == '\\') || (quote == '\'' && ch == '\'' && next == '\''))
                escape = true;
            else if (ch == quote) quote = 0;
        } else {
            if (at_start && (ch == '"' || ch == '\'')) quote = ch;
            else if (ch == '[' || ch == '{' || (parentheses && ch == '(')) ++depth;
            else if (ch == ']' || ch == '}' || (parentheses && ch == ')')) --depth;
        }
        if (!space(ch)) at_start = ch == ':' || ch == ',' || ch == '[' || ch == '{';
    }
};

template<class Fn>
void each_field(View input, char delimiter, Fn emit, bool parentheses = false) {
    TokenState state;
    size_t start = 0;
    for (size_t i = 0; i < input.size(); ++i) {
        if (!state.quote && !state.depth && input[i] == delimiter) {
            emit(trim(input.substr(start, i - start)));
            start = i + 1;
        }
        state.step(input[i], i + 1 < input.size() ? input[i + 1] : '\0', parentheses);
    }
    emit(trim(input.substr(start)));
}
std::vector<View> split(View input, char delimiter) {
    std::vector<View> fields;
    each_field(input, delimiter, [&](View field) { fields.push_back(field); });
    return fields;
}

View uncomment(View input) {
    if (input.find('#') == View::npos) return trim(input);
    TokenState state;
    for (size_t i = 0; i < input.size(); ++i) {
        if (!state.quote && input[i] == '#' && (!i || space(input[i - 1]))) return trim(input.substr(0, i));
        state.step(input[i], i + 1 < input.size() ? input[i + 1] : '\0');
    }
    return trim(input);
}

unsigned hex(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    throw std::invalid_argument("Invalid YAML escape");
}
std::string scalar(View value) {
    value = uncomment(value);
    if (value.empty() || (value.front() != '\'' && value.front() != '"')) return std::string(value);
    if (value.size() < 2 || value.front() != value.back()) throw std::invalid_argument("Unclosed YAML quote");
    if (value.front() == '"') {
        // JSON strings are a subset of double-quoted YAML strings.
        const auto parsed = json::parse(value.begin(), value.end(), nullptr, false);
        if (parsed.is_string()) return parsed.get<std::string>();
    }
    std::string result;
    for (size_t i = 1; i + 1 < value.size(); ++i) {
        char ch = value[i];
        if (value.front() == '\'' && ch == '\'' && i + 2 < value.size() && value[i + 1] == '\'') ++i;
        if (value.front() == '"' && ch == '\\') {
            ch = value[++i];
            switch (ch) {
            case '0': ch = '\0'; break;
            case 'a': ch = '\a'; break;
            case 'b': ch = '\b'; break;
            case 't': ch = '\t'; break;
            case 'n': ch = '\n'; break;
            case 'v': ch = '\v'; break;
            case 'f': ch = '\f'; break;
            case 'r': ch = '\r'; break;
            case 'e': ch = '\x1b'; break;
            case 'N': result += "\xc2\x85"; continue;
            case '_': result += "\xc2\xa0"; continue;
            case 'L': result += "\xe2\x80\xa8"; continue;
            case 'P': result += "\xe2\x80\xa9"; continue;
            case 'x': case 'u': case 'U': {
                const unsigned length = ch == 'x' ? 2 : ch == 'u' ? 4 : 8;
                if (i + length >= value.size() - 1) throw std::invalid_argument("Short YAML escape");
                unsigned code = 0;
                for (unsigned n = 0; n < length; ++n) code = (code << 4) | hex(value[++i]);
                if (code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff))
                    throw std::invalid_argument("Invalid YAML code point");
                if (code < 0x10000) result += wide_to_utf8(std::wstring(1, static_cast<wchar_t>(code)));
                else {
                    code -= 0x10000;
                    result += wide_to_utf8({static_cast<wchar_t>(0xd800 + (code >> 10)),
                                            static_cast<wchar_t>(0xdc00 + (code & 1023))});
                }
                continue;
            }
            default: break;
            }
        }
        result += ch;
    }
    return result;
}

std::pair<View, View> mapping(View line) {
    TokenState state;
    for (size_t i = 0; i < line.size(); ++i) {
        const char ch = line[i];
        if (ch == ':' && !state.quote && !state.depth)
            return {trim(line.substr(0, i)), line.substr(i + 1)};
        state.step(ch, i + 1 < line.size() ? line[i + 1] : '\0');
    }
    return {};
}

template<class Fn>
void each_line(View text, Fn fn) {
    for (size_t start = 0; start < text.size();) {
        auto end = text.find('\n', start);
        if (end == View::npos) end = text.size();
        fn(text.substr(start, end - start), start);
        start = end + 1;
    }
}
struct Section { std::string key; View value, raw; size_t indent = 0; };

std::vector<Section> sections(View source) {
    if (starts(source, "\xef\xbb\xbf")) source.remove_prefix(3);
    const auto root = trim(source);
    std::vector<Section> result;
    if (starts(root, "{") && root.back() == '}') {
        for (auto entry : split(root.substr(1, root.size() - 2), ',')) {
            auto field = mapping(entry);
            if (!field.first.empty()) result.push_back({scalar(field.first), field.second, {}, 0});
        }
        return result;
    }
    size_t start = 0, value = 0, indent = View::npos;
    bool ended = false;
    const auto finish = [&](size_t end) {
        if (!result.empty()) {
            result.back().raw = source.substr(start, end - start);
            result.back().value = source.substr(value, end - value);
        }
    };
    each_line(source, [&](View line, size_t offset) {
        if (ended) return;
        const auto clean = trim(line);
        if (blank(clean)) return;
        const size_t level = clean.data() - line.data();
        if (level > indent || bullet(clean) || starts(clean, "%") || starts(clean, "---")) return;
        if (clean == "...") { finish(offset); ended = true; return; }
        auto field = mapping(clean);
        if (field.first.empty() || starts(field.second, "//")) return;
        finish(offset);
        indent = level;
        start = offset;
        value = offset + (field.second.data() - line.data());
        result.push_back({scalar(field.first), {}, {}, indent});
    });
    if (!ended) finish(source.size());
    return result;
}

std::string without_comments(View input) {
    std::string result;
    each_line(input, [&](View line, size_t) { result += uncomment(line); result += '\n'; });
    return result;
}

template<class Fn>
void sequence(View text, Fn fn) {
    const auto clean = trim(text);
    if (starts(clean, "[")) {
        const auto cleaned = clean.find('#') == View::npos ? std::string{} : without_comments(clean);
        const auto flow = cleaned.empty() ? clean : View(cleaned);
        TokenState state;
        size_t end = 0;
        for (; end < flow.size(); ++end) {
            state.step(flow[end], end + 1 < flow.size() ? flow[end + 1] : '\0');
            if (!state.depth && !state.quote) break;
        }
        if (end == flow.size()) throw std::invalid_argument("Unclosed YAML flow list");
        for (auto item : split(flow.substr(1, end - 1), ',')) if (!blank(item)) fn(item, View{});
        return;
    }
    size_t indent = View::npos, start = 0, head = 0, tail = 0;
    const auto emit = [&](size_t end) {
        if (indent != View::npos) fn(trim(text.substr(head, tail - head)), text.substr(start, end - start));
    };
    each_line(text, [&](View line, size_t offset) {
        const auto item = trim(line);
        if (!bullet(item)) return;
        const size_t level = item.data() - line.data();
        if (indent != View::npos && level != indent) return;
        emit(offset);
        indent = level;
        start = offset;
        head = offset + level + 1;
        tail = offset + line.size();
    });
    emit(text.size());
}

std::string property(View item, View block, View key) {
    if (starts(item, "{")) {
        auto raw = block.empty() ? item : block.substr(item.data() - block.data());
        const auto end = raw.rfind('}');
        if (end == View::npos) throw std::invalid_argument("Unclosed YAML flow mapping");
        auto inner = raw.substr(1, end - 1);
        const auto cleaned = inner.find('#') == View::npos ? std::string{} : without_comments(inner);
        for (auto field : split(cleaned.empty() ? inner : View(cleaned), ',')) {
            auto pair = mapping(field);
            if (scalar(pair.first) == key) return scalar(pair.second);
        }
        return {};
    }
    auto pair = mapping(item);
    if (scalar(pair.first) == key) return scalar(pair.second);
    if (block.empty() || block.find('\n') == View::npos) return {};
    size_t indent = View::npos;
    std::string result;
    each_line(block.substr(block.find('\n') + 1), [&](View line, size_t) {
        const auto clean = trim(line);
        if (blank(clean) || bullet(clean)) return;
        const size_t level = clean.data() - line.data();
        if (level < indent) { indent = level; result.clear(); }
        if (level != indent) return;
        auto entry = mapping(clean);
        if (scalar(entry.first) == key) result = scalar(entry.second);
    });
    return result;
}

std::string render(const Section& section) {
    if (section.raw.empty()) return json(section.key).dump() + ": " + std::string(section.value) + "\n";
    std::string out;
    each_line(section.raw, [&](View line, size_t) {
        if (line.size() >= section.indent) out += line.substr(section.indent);
        out += '\n';
    });
    return out;
}
std::string yaml_list(const json& entries) {
    if (entries.empty()) return " []\n";
    std::string result = "\n";
    for (const auto& item : entries) result += "  - " + item.dump() + "\n";
    return result;
}
void append_sequence_item(std::string& output, View item, View block) {
    if (block.empty()) {
        output += "  - ";
        each_line(item, [&](View line, size_t offset) {
            if (offset) output += "    ";
            output += trim(line);
            output += '\n';
        });
        return;
    }
    const auto indent = block.find_first_not_of(" \t");
    each_line(block, [&](View line, size_t) {
        if (trim(line).empty()) return;
        output += "  ";
        output += line.substr(std::min(indent, line.size()));
        output += '\n';
    });
}
bool terminal(View type) { return type == "MATCH" || type == "FINAL"; }
std::string upper(std::string text) {
    for (auto& ch : text) if (ch >= 'a' && ch <= 'z') ch -= 'a' - 'A';
    return text;
}
int port_number(const std::string& text) {
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos)
        throw std::invalid_argument("Invalid port");
    const auto port = std::stol(text);
    if (port < 1 || port > 65535) throw std::invalid_argument("Port outside 1-65535");
    return static_cast<int>(port);
}
bool valid_mode(const std::string& mode) { return mode == "rule" || mode == "global" || mode == "direct"; }

std::string decode64(View input) {
    constexpr View alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string result;
    unsigned value = 0, bits = 0;
    size_t digits = 0, padding = 0;
    for (char ch : input) {
        if (space(ch)) continue;
        if (ch == '=') { ++padding; continue; }
        const auto index = alphabet.find(ch == '-' ? '+' : ch == '_' ? '/' : ch);
        if (index == View::npos || padding) throw std::invalid_argument("Invalid Base64 data");
        value = (value << 6) | static_cast<unsigned>(index);
        ++digits;
        bits += 6;
        if (bits >= 8) { bits -= 8; result += static_cast<char>((value >> bits) & 255); }
    }
    if (digits % 4 == 1 || padding > 2 || (padding && (digits + padding) % 4) || (value & ((1u << bits) - 1)))
        throw std::invalid_argument("Invalid Base64 data length");
    if (starts(result, "\xef\xbb\xbf")) result.erase(0, 3);
    return result;
}

void transport(json& proxy, const std::string& network, const std::string& path,
               const std::string& host, const std::string& service = {}) {
    if (!network.empty() && network != "tcp") proxy["network"] = network;
    const auto target = path.empty() ? "/" : path;
    auto hosts = json::array();
    if (!host.empty()) for (auto value : split(host, ',')) hosts.push_back(std::string(value));
    if (network == "ws" || network == "httpupgrade") {
        auto& opts = proxy["ws-opts"];
        opts["path"] = target;
        if (!host.empty()) opts["headers"] = {{"Host", host}};
        if (network == "httpupgrade") {
            proxy["network"] = "ws";
            opts["v2ray-http-upgrade"] = true;
        }
    } else if (network == "grpc") proxy["grpc-opts"] = {{"grpc-service-name", service.empty() ? path : service}};
    else if (network == "h2") proxy["h2-opts"] = {{"path", target}, {"host", hosts}};
    else if (network == "http") {
        proxy["http-opts"] = {{"path", json::array({target})}};
        if (!host.empty()) proxy["http-opts"]["headers"] = {{"Host", hosts}};
    }
}

void alpn(json& proxy, const std::string& list) {
    if (list.empty()) return;
    proxy["alpn"] = json::array();
    for (auto item : split(list, ',')) proxy["alpn"].push_back(std::string(item));
}

json share_proxy(const std::string& link) {
    const auto marker = link.find("://");
    const auto scheme = upper(link.substr(0, marker));
    auto body = link.substr(marker + 3);
    if (scheme == "VMESS") {
        const auto data = json::parse(decode64(body));
        const auto get = [&](const char* key) {
            const auto v = data.value(key, json());
            return v.is_string() ? v.get<std::string>() : v.is_number_integer() ? v.dump() : std::string{};
        };
        const auto aid = get("aid");
        const int alter_id = aid.empty() ? 0 : std::stoi(aid);
        if (alter_id < 0 || get("add").empty() || get("id").empty())
            throw std::invalid_argument("Invalid VMess endpoint");
        json result = {{"type", "vmess"}, {"name", get("ps")}, {"server", get("add")},
            {"port", port_number(get("port"))}, {"uuid", get("id")}, {"alterId", alter_id},
            {"cipher", get("scy").empty() ? "auto" : get("scy")}, {"tls", get("tls") == "tls"}};
        if (!get("sni").empty()) result["servername"] = get("sni");
        if (!get("fp").empty()) result["client-fingerprint"] = get("fp");
        alpn(result, get("alpn"));
        transport(result, get("net"), get("path"), get("host"));
        return result;
    }
    const auto hash = body.find('#');
    const auto name = hash == std::string::npos ? "" : url_decode(body.substr(hash + 1));
    body = body.substr(0, hash);
    std::map<std::string, std::string> query;
    const auto question = body.find('?');
    if (question != std::string::npos) {
        for (auto entry : split(View(body).substr(question + 1), '&')) {
            const auto equal = entry.find('=');
            if (equal != View::npos)
                query[url_decode(std::string(entry.substr(0, equal)), true)] =
                    url_decode(std::string(entry.substr(equal + 1)), true);
        }
        body.resize(question);
    }
    if (scheme == "SS" && body.find('@') == std::string::npos) body = decode64(url_decode(body));
    const auto at = body.rfind('@');
    if (at == std::string::npos) throw std::invalid_argument("Share link has no credentials");
    auto credential = url_decode(body.substr(0, at));
    auto server = body.substr(at + 1);
    if (!server.empty() && server.back() == '/') server.pop_back();
    const auto colon = server.rfind(':');
    if (colon == std::string::npos) throw std::invalid_argument("Share link has no port");
    const int port = port_number(server.substr(colon + 1));
    server.resize(colon);
    if (starts(server, "[") && server.back() == ']') server = server.substr(1, server.size() - 2);
    if (server.empty() || credential.empty() || server.find_first_of(" /@") != std::string::npos)
        throw std::invalid_argument("Invalid share endpoint");
    json result = {{"name", name}, {"server", server}, {"port", port}};
    if (scheme == "SS") {
        if (credential.find(':') == std::string::npos) credential = decode64(credential);
        const auto separator = credential.find(':');
        if (separator == std::string::npos || !separator || separator + 1 == credential.size())
            throw std::invalid_argument("Invalid Shadowsocks credentials");
        result.update(json{{"type", "ss"}, {"cipher", credential.substr(0, separator)},
                           {"password", credential.substr(separator + 1)}});
        if (!query["plugin"].empty()) {
            const auto options = split(query["plugin"], ';');
            result["plugin"] = std::string(options.front());
            for (size_t i = 1; i < options.size(); ++i) {
                const auto equal = options[i].find('=');
                result["plugin-opts"][std::string(options[i].substr(0, equal))] =
                    equal == View::npos ? json(true) : json(std::string(options[i].substr(equal + 1)));
            }
        }
        return result;
    }
    const bool hy = scheme == "HY2" || scheme == "HYSTERIA2";
    if (scheme == "VLESS") {
        const auto security = query["security"];
        result.update(json{{"type", "vless"}, {"uuid", credential}, {"tls", security == "tls" || security == "reality"}});
        if (!query["flow"].empty()) result["flow"] = query["flow"];
        if (!query["sni"].empty()) result["servername"] = query["sni"];
        if (!query["fp"].empty()) result["client-fingerprint"] = query["fp"];
        if (security == "reality") {
            if (query["pbk"].empty()) throw std::invalid_argument("Missing Reality public key");
            result["reality-opts"] = {{"public-key", query["pbk"]}, {"short-id", query["sid"]}};
            if (query["fp"].empty()) result["client-fingerprint"] = "chrome";
        }
    } else {
        result["type"] = hy ? "hysteria2" : "trojan";
        result["password"] = credential;
        const auto sni = query["sni"].empty() ? query["peer"] : query["sni"];
        if (!sni.empty()) result["sni"] = sni;
        if (hy && !query["obfs"].empty()) {
            result["obfs"] = query["obfs"];
            result["obfs-password"] = query["obfs-password"];
        }
    }
    if (!hy) {
        alpn(result, query["alpn"]);
        transport(result, query["type"], query["path"], query["host"], query["serviceName"]);
    }
    if (query.count("insecure") || query.count("allowInsecure")) {
        const auto value = upper(query.count("insecure") ? query["insecure"] : query["allowInsecure"]);
        result["skip-cert-verify"] = value == "TRUE" || value == "1" || value == "YES";
    }
    return result;
}

std::vector<std::string> share_links(const std::string& text) {
    static const std::set<std::string> schemes{"VMESS", "SS", "TROJAN", "VLESS", "HY2", "HYSTERIA2"};
    std::istringstream input(text);
    std::vector<std::string> result;
    for (std::string link; input >> link;) {
        const auto colon = link.find("://");
        if (colon != std::string::npos && schemes.count(upper(link.substr(0, colon)))) result.push_back(std::move(link));
    }
    return result;
}

std::string filter_mapping(const Section& section, const std::string& omitted, const std::string& inserted = {}) {
    auto value = trim(section.value);
    if (value.empty() || value == "null" || value == "~") return section.key + ": {" + inserted + "}\n";
    if (starts(value, "{")) {
        const auto end = value.rfind('}');
        if (end == View::npos) throw std::invalid_argument("Invalid flow map for " + section.key);
        auto result = section.key + ": {" + inserted;
        for (auto field : split(value.substr(1, end - 1), ',')) {
            if (field.empty() || scalar(mapping(field).first) == omitted) continue;
            if (result.back() != '{') result += ", ";
            result += field;
        }
        return result + "}\n";
    }
    std::string result;
    if (!inserted.empty()) result = "  " + inserted + "\n";
    size_t indent = View::npos;
    bool skip = false;
    each_line(section.value, [&](View line, size_t) {
        const auto clean = trim(line);
        if (blank(clean)) return;
        const size_t level = clean.data() - line.data();
        if (indent == View::npos) indent = level;
        if (level == indent) skip = scalar(mapping(clean).first) == omitted;
        if (!skip && level >= indent) result += "  " + std::string(line.substr(indent)) + "\n";
    });
    return section.key + (result.empty() ? ": {}\n" : ":\n" + result);
}

std::vector<std::string> mapping_keys(View value) {
    std::vector<std::string> result;
    const auto clean = trim(value);
    if (starts(clean, "{")) {
        const auto end = clean.rfind('}');
        if (end == View::npos) throw std::invalid_argument("Unclosed YAML flow mapping");
        const auto content = clean.substr(1, end - 1);
        const auto uncommented = content.find('#') == View::npos ? std::string{} : without_comments(content);
        for (auto field : split(uncommented.empty() ? content : View(uncommented), ',')) {
            auto key = mapping(field).first;
            if (!key.empty()) result.push_back(scalar(key));
        }
    } else {
        size_t indent = View::npos;
        each_line(value, [&](View line, size_t) {
            const auto field = trim(line);
            if (blank(field)) return;
            const auto key = mapping(field).first;
            if (key.empty()) return;
            const size_t level = field.data() - line.data();
            if (indent == View::npos) indent = level;
            if (level == indent) result.push_back(scalar(key));
        });
    }
    return result;
}

std::pair<std::string, std::string> secondary_source(const std::string& yaml, const std::string& mode,
                                                      const std::string& node) {
    if (mode == "direct" || (mode == "rule" && node.empty())) return {yaml, {}};
    if (node == "GLOBAL") throw std::invalid_argument("GLOBAL cannot select itself");
    const auto summary = parse_profile_summary(yaml);
    std::vector<std::string> providers;
    std::string result, groups, preferred;
    bool has_profile = false;
    for (const auto& section : sections(yaml)) {
        if (section.key == "proxy-groups") {
            sequence(section.value, [&](View item, View block) {
                auto name = property(item, block, "name");
                if (name == "GLOBAL") return;
                if (preferred.empty() && property(item, block, "type") == "select") preferred = name;
                append_sequence_item(groups, item, block);
            });
            continue;
        }
        if (section.key == "rules" && !node.empty()) continue;
        if (section.key == "profile") {
            has_profile = true;
            result += filter_mapping(section, "store-selected", "store-selected: false");
            continue;
        }
        if (section.key == "proxy-providers") providers = mapping_keys(section.value);
        result += render(section);
    }
    if (!has_profile) result += "profile:\n  store-selected: false\n";
    std::vector<std::string> names = summary.nodes;
    for (const auto& name : summary.proxy_groups) if (name != "GLOBAL") names.push_back(name);
    const auto known = [&](const std::string& value) {
        return value == "DIRECT" || value == "REJECT" || value == "REJECT-DROP" ||
               std::find(names.begin(), names.end(), value) != names.end();
    };
    if (!node.empty() && !known(node) && providers.empty())
        throw std::invalid_argument("Unknown secondary node: " + node);
    const auto target = !node.empty() ? node : !preferred.empty() ? preferred :
                        names.empty() ? std::string{} : names.front();
    auto choices = json::array();
    std::set<std::string> used;
    const auto append = [&](const std::string& value) {
        if (used.insert(value).second) choices.push_back(value);
    };
    if (!target.empty() && known(target)) append(target);
    for (const auto& name : names) if (name != "GLOBAL") append(name);
    if (providers.empty() || !names.empty()) append("DIRECT");
    json global = {{"name", "GLOBAL"}, {"type", "select"}};
    if (!choices.empty()) global["proxies"] = choices;
    if (!providers.empty()) global["use"] = providers;
    result += "proxy-groups:\n" + groups + "  - " + global.dump() + "\n";
    if (!node.empty()) result += "rules:\n  - \"MATCH,GLOBAL\"\n";
    return {result, target};
}
} // namespace

ProfileSummary parse_profile_summary(const std::string& yaml_text) {
    ProfileSummary result;
    for (const auto& section : sections(yaml_text)) {
        if (section.key == "rules") {
            sequence(section.value, [&](View item, View) { if (!blank(item)) ++result.rule_count; });
        } else if (section.key == "proxy-groups" || section.key == "proxies") {
            auto& names = section.key == "proxies" ? result.nodes : result.proxy_groups;
            sequence(section.value, [&](View item, View block) {
                auto name = property(item, block, "name");
                if (!name.empty()) names.push_back(std::move(name));
            });
        }
    }
    return result;
}

std::vector<std::string> profile_rule_providers(const std::string& yaml_text) {
    for (const auto& section : sections(yaml_text))
        if (section.key == "rule-providers") return mapping_keys(section.value);
    return {};
}

std::vector<RuleEntry> extract_subscription_rules(const std::string& yaml_text) {
    std::vector<RuleEntry> result;
    std::vector<View> fields;
    fields.reserve(6);
    for (const auto& section : sections(yaml_text)) {
        if (section.key != "rules") continue;
        result.reserve(result.size() + section.value.size() / 40);
        sequence(section.value, [&](View item, View) {
            if (blank(item)) return;
            auto raw = scalar(item);
            fields.clear();
            each_field(raw, ',', [&](View field) { fields.push_back(field); }, true);
            if (fields.empty() || fields.front().empty()) return;
            const size_t minimum = terminal(fields.front()) ? 2 : 3;
            while (fields.size() > minimum && (fields.back() == "no-resolve" || fields.back() == "src"))
                fields.pop_back();
            if (fields.size() < minimum || fields.back().empty()) return;
            View value;
            if (minimum == 3) {
                const auto last = fields[fields.size() - 2];
                value = trim(View(fields[1].data(), last.data() + last.size() - fields[1].data()));
            }
            result.push_back({std::string(fields.front()), std::string(value), std::string(fields.back()), std::move(raw)});
        });
    }
    return result;
}

std::pair<std::string, std::string> parse_subscription_content(const std::string& bytes, const std::string&) {
    auto text = starts(bytes, "\xef\xbb\xbf") ? bytes.substr(3) : bytes;
    utf8_to_wide(text);
    for (const auto& section : sections(text)) {
        if (section.key == "proxies" || section.key == "proxy-providers") {
            parse_profile_summary(text);
            return {"clash", std::move(text)};
        }
    }
    auto links = share_links(text);
    if (links.empty()) links = share_links(decode64(text));
    const std::string select = u8"🔰 选择节点", automatic = u8"⚡ 自动选择";
    const std::string china = u8"🇨🇳 国内网站", fallback = u8"🐟 漏网之鱼";
    std::set<std::string> used{select, automatic, china, fallback, "DIRECT", "REJECT",
                               "REJECT-DROP", "PASS", "COMPATIBLE", "GLOBAL"};
    auto proxies = json::array(), nodes = json::array(), choices = json::array({automatic});
    for (const auto& link : links) {
        json proxy;
        try {
            proxy = share_proxy(link);
            proxy.dump();
        } catch (const json::exception&) {
            continue;
        } catch (const std::invalid_argument&) {
            continue;
        } catch (const std::out_of_range&) {
            continue;
        }
        const auto raw_name = proxy.at("name").get<std::string>();
        const auto base = trim(raw_name).empty() ? proxy.at("server").get<std::string>() : raw_name;
        std::string clean;
        for (char ch : trim(base)) {
            if (ch == ',') clean += u8"，";
            else if (!space(ch)) clean += ch;
            else if (!clean.empty() && clean.back() != ' ') clean += ' ';
        }
        auto name = clean;
        for (unsigned n = 2; !used.insert(name).second; ++n) name = clean + " (" + std::to_string(n) + ")";
        proxy["name"] = name;
        nodes.push_back(name);
        choices.push_back(name);
        proxies.push_back(std::move(proxy));
    }
    if (proxies.empty()) throw std::invalid_argument("Subscription contains no valid share links");
    const auto groups = json::array({
        {{"name", select}, {"type", "select"}, {"proxies", choices}},
        {{"name", automatic}, {"type", "url-test"}, {"proxies", nodes},
         {"url", "http://www.gstatic.com/generate_204"}, {"interval", 300}},
        {{"name", china}, {"type", "select"}, {"proxies", json::array({"DIRECT", select})}},
        {{"name", fallback}, {"type", "select"}, {"proxies", json::array({select, "DIRECT"})}}
    });
    return {"v2rayn", "proxies:" + yaml_list(proxies) + "proxy-groups:" + yaml_list(groups) +
        "rules:" + yaml_list(json::array({"GEOIP,LAN,DIRECT", "GEOIP,CN," + china, "MATCH," + fallback}))};
}

std::vector<std::string> normalize_protocols(const json& raw) {
    if (raw.is_null()) return {"TCP", "UDP"};
    if (!raw.is_array() || raw.empty()) throw std::invalid_argument("Expected a nonempty protocols array");
    bool tcp = false, udp = false;
    for (const auto& entry : raw) {
        const auto protocol = upper(entry.get<std::string>());
        if (protocol == "TCP") tcp = true;
        else if (protocol == "UDP") udp = true;
        else throw std::invalid_argument("Unknown protocol: " + protocol);
    }
    if (!tcp) throw std::invalid_argument("Whitelist protocols must include TCP");
    return udp ? std::vector<std::string>{"TCP", "UDP"} : std::vector<std::string>{"TCP"};
}

std::string compile_mihomo_config(const std::string& base_yaml, const json& settings, const json& custom_rules,
                                  const std::vector<ListenerSpec>& listeners, bool secondary,
                                  const std::string& secondary_mode) {
    static const std::set<std::string> managed{"port", "socks-port", "redir-port", "tproxy-port",
        "mixed-port", "external-controller", "secret", "mode", "allow-lan", "ipv6", "log-level",
        "find-process-mode", "tun", "sniffer", "listeners"};
    static const std::set<std::string> main_only{"bind-address", "external-controller-tls",
        "external-controller-unix", "external-controller-pipe", "external-ui", "external-ui-url",
        "external-doh-server", "authentication", "tuic-server", "iptables", "ss-config", "vmess-config", "tunnels"};
    const auto mode = secondary && !secondary_mode.empty() ? secondary_mode : settings.value("proxy_mode", std::string("rule"));
    if (!valid_mode(mode)) throw std::invalid_argument("Invalid proxy mode");
    const auto takeover = settings.value("takeover_mode", std::string("off"));
    const auto port = port_number(settings.value("mixed_port", json(7890)).dump());
    const auto ctl = port_number(settings.value("controller_port", json(19090)).dump());
    if (port == ctl) throw std::invalid_argument("Mixed and controller ports must be distinct");
    std::string result = "mixed-port: " + std::to_string(port) +
        "\nallow-lan: " + (settings.value("allow_lan", false) && !secondary ? "true" : "false") +
        "\nipv6: " + (settings.value("ipv6", false) ? "true" : "false") +
        "\nmode: " + mode + "\nlog-level: " + json(settings.value("log_level", std::string("info"))).dump() +
        "\nexternal-controller: 127.0.0.1:" + std::to_string(ctl) +
        "\nsecret: " + json(settings.value("controller_secret", std::string{})).dump() +
        "\nfind-process-mode: always\nsniffer:\n  enable: true\n  force-dns-mapping: true\n"
        "  parse-pure-ip: true\n  override-destination: true\n  sniff:\n"
        "    HTTP: {ports: [80, \"8080-8880\"], override-destination: true}\n"
        "    TLS: {ports: [443, 8443]}\n    QUIC: {ports: [443, 8443]}\n";
    if (secondary) result += "bind-address: 127.0.0.1\n";
    if (!secondary && takeover == "tun")
        result += "tun:\n  enable: true\n  stack: system\n  auto-route: true\n"
                  "  auto-detect-interface: true\n  dns-hijack: [\"any:53\"]\n";
    if (!listeners.empty()) {
        result += "listeners:\n";
        std::set<int> used{port, ctl};
        std::set<std::string> names;
        for (const auto& entry : listeners) {
            if (entry.name.empty() || !names.insert(entry.name).second ||
                entry.port < 1 || entry.port > 65535 || !used.insert(entry.port).second)
                throw std::invalid_argument("Listener name or port conflicts");
            result += "  - name: " + json(entry.name).dump() + "\n    type: socks\n"
                "    listen: 127.0.0.1\n    port: " + std::to_string(entry.port) +
                "\n    udp: " + (entry.udp ? "true\n" : "false\n");
        }
    }
    const auto profile = sections(base_yaml);
    if (profile.empty() && !trim(base_yaml).empty() && trim(base_yaml) != "{}")
        throw std::invalid_argument("Expected a Clash YAML mapping");
    auto inserted = json::array();
    if (!secondary && settings.value("custom_rules_enabled", true)) {
        for (const auto& rule : custom_rules) {
            if (!rule.value("enabled", true)) continue;
            const auto type = rule.at("type").get<std::string>();
            inserted.push_back(type + (terminal(type) ? "" : "," + rule.at("value").get<std::string>()) +
                               "," + rule.at("target").get<std::string>());
        }
    }
    bool auth = false;
    if (!secondary && (takeover == "whitelist" || takeover == "sysproxy")) {
        for (const auto& section : profile) if (section.key == "authentication")
            sequence(section.value, [&](View item, View) { if (!blank(item)) auth = true; });
    }
    bool has_rules = false;
    auto prefixes = json::array();
    for (const auto& section : profile) {
        if (managed.count(section.key) || (secondary && main_only.count(section.key))) continue;
        if (secondary && section.key == "dns") {
            result += filter_mapping(section, "listen");
        } else if (auth && section.key == "skip-auth-prefixes") {
            sequence(section.value, [&](View item, View) { if (!blank(item)) prefixes.push_back(scalar(item)); });
        } else if (section.key == "rules" && !inserted.empty()) {
            if (has_rules) throw std::invalid_argument("Duplicate rules key");
            has_rules = true;
            result += "rules:" + yaml_list(inserted);
            sequence(section.value, [&](View item, View block) {
                if (!blank(item)) append_sequence_item(result, item, block);
            });
        } else result += render(section);
    }
    if (!has_rules && !inserted.empty()) result += "rules:" + yaml_list(inserted);
    if (auth) {
        if (std::find(prefixes.begin(), prefixes.end(), json("127.0.0.1/32")) == prefixes.end())
            prefixes.push_back("127.0.0.1/32");
        result += "skip-auth-prefixes:" + yaml_list(prefixes);
    }
    return result;
}

HybridPlan compile_hybrid_plan(const json& settings, const GetYamlFn& get_yaml,
                               const json& whitelist, const json& custom_rules) {
    using Key = std::tuple<std::string, std::string, std::string>;
    struct Route { SecondaryPlan plan; std::vector<ListenerSpec> listeners; };
    struct App { std::string id; std::vector<std::string> paths, protocols; Key route; int port = 0; };
    const auto active = settings.value("active_profile_id", std::string{});
    const auto main = active.empty() ? "proxies: []\nrules: [\"MATCH,DIRECT\"]\n" : get_yaml(active);
    const int mixed = port_number(settings.value("mixed_port", json(7890)).dump());
    const int ctl = port_number(settings.value("controller_port", json(19090)).dump());
    if (mixed == ctl) throw std::invalid_argument("Mixed and controller ports must be distinct");
    const bool enabled = settings.value("takeover_mode", std::string("off")) == "whitelist";
    std::map<Key, Route> routes;
    std::map<std::wstring, std::pair<Key, std::vector<std::string>>> seen;
    std::set<std::string> ids;
    std::vector<App> apps;
    for (const auto& item : whitelist) {
        if (!item.value("enabled", true)) continue;
        Key key;
        const auto route = item.value("route", json::object());
        if (!route.is_null() && route.value("custom", false)) {
            auto profile = route.value("profile_id", std::string{});
            auto mode = route.value("mode", std::string{});
            if (profile.empty()) profile = active;
            if (mode.empty()) mode = "rule";
            if (enabled && (profile.empty() || !valid_mode(mode)))
                throw std::invalid_argument("Custom whitelist route requires a profile and valid mode");
            key = {profile, mode, route.value("node", std::string{})};
        }
        auto paths = item.value("appNames", item.value("app_names", json::array()));
        if (paths.empty()) {
            const auto path = item.value("path", std::string{});
            paths = json::array({path.empty() ? item.value("name", std::string{}) : path});
        }
        if (!paths.is_array()) throw std::invalid_argument("Expected an array of whitelist app names");
        App app{item.value("id", std::string{}), {}, normalize_protocols(item.value("protocols", json())), key};
        for (const auto& path : paths) {
            auto text = path.get<std::string>();
            if (trim(text).empty()) throw std::invalid_argument("Empty whitelist app path");
            auto identity = utf8_to_wide(text);
            std::replace(identity.begin(), identity.end(), L'/', L'\\');
            while (!identity.empty() && identity.back() == L'\\') identity.pop_back();
            CharLowerBuffW(identity.data(), identity.size());
            const auto signature = std::make_pair(key, app.protocols);
            const auto inserted = seen.emplace(identity, signature);
            if (!inserted.second && inserted.first->second != signature)
                throw std::invalid_argument("Conflicting whitelist routes for " + text);
            if (inserted.second) app.paths.push_back(std::move(text));
        }
        if (app.paths.empty()) continue;
        if (enabled && !app.id.empty() && !ids.insert(app.id).second)
            throw std::invalid_argument("Duplicate whitelist ID: " + app.id);
        if (key != Key{}) routes.try_emplace(key);
        apps.push_back(std::move(app));
    }
    std::set<int> used{mixed, ctl};
    const auto reserve = [&](const std::string& yaml) {
        for (const auto& section : sections(yaml)) if (section.key == "listeners") {
            sequence(section.value, [&](View item, View block) {
                auto port = property(item, block, "port");
                if (!starts(property(item, block, "name"), "wl-") && !port.empty() &&
                    port.find_first_not_of("0123456789") == std::string::npos) used.insert(port_number(port));
            });
        }
    };
    std::map<std::string, std::string> sources;
    if (enabled) {
        reserve(main);
        if (!active.empty()) sources.emplace(active, main);
    }
    for (auto& entry : routes) {
        auto& plan = entry.second.plan;
        std::tie(plan.profile_id, plan.mode, plan.node) = entry.first;
        if (enabled && !sources.count(plan.profile_id)) {
            const auto added = sources.emplace(plan.profile_id, get_yaml(plan.profile_id));
            reserve(added.first->second);
        }
    }
    int offset = 0;
    for (auto& entry : routes) {
        auto& plan = entry.second.plan;
        do {
            ++offset;
            plan.port = mixed + offset;
            plan.controller_port = ctl + offset;
            if (std::max(plan.port, plan.controller_port) > 65535) {
                if (enabled) throw std::invalid_argument("No ports left for secondary routes");
                plan.port = mixed;
                plan.controller_port = ctl;
                break;
            }
        } while (used.count(plan.port) || used.count(plan.controller_port));
        used.insert(plan.port);
        used.insert(plan.controller_port);
    }

    HybridPlan result;
    result.proxifyre_config = {{"logLevel", "Error"}, {"proxies", json::array()}};
    std::vector<ListenerSpec> listeners;
    if (enabled) {
        std::vector<App*> ordered;
        for (auto& app : apps) ordered.push_back(&app);
        std::stable_sort(ordered.begin(), ordered.end(), [](const App* lhs, const App* rhs) {
            if (lhs->route != rhs->route) return lhs->route < rhs->route;
            const auto left = utf8_to_wide(lhs->paths.front()), right = utf8_to_wide(rhs->paths.front());
            return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_LESS_THAN;
        });
        int next_port = 17901;
        unsigned slug = 1;
        for (auto* app : ordered) {
            while (used.count(next_port)) ++next_port;
            if (next_port > 65535) throw std::invalid_argument("No ports left for whitelist listeners");
            auto id = app->id;
            if (id.empty()) do { id = "item-" + std::to_string(slug++); } while (!ids.insert(id).second);
            auto& target = app->route == Key{} ? listeners : routes.at(app->route).listeners;
            target.push_back({"wl-" + id, next_port, app->protocols.size() == 2});
            app->port = next_port++;
        }
    }
    for (const auto& app : apps) {
        const auto port = enabled ? app.port : app.route == Key{} ? mixed : routes.at(app.route).plan.port;
        result.proxifyre_config["proxies"].push_back({
            {"appNames", app.paths}, {"socks5ProxyEndpoint", "127.0.0.1:" + std::to_string(port)},
            {"supportedProtocols", app.protocols}});
    }
    result.main_config_yaml = compile_mihomo_config(main, settings, custom_rules, listeners);
    if (enabled) for (auto& entry : routes) {
        auto& route = entry.second;
        auto& plan = route.plan;
        auto source = secondary_source(sources.at(plan.profile_id), plan.mode, plan.node);
        auto secondary = settings;
        secondary["mixed_port"] = plan.port;
        secondary["controller_port"] = plan.controller_port;
        plan.selection_target = std::move(source.second);
        plan.config_yaml = compile_mihomo_config(source.first, secondary, json::array(), route.listeners, true, plan.mode);
        result.secondary_instances.push_back(std::move(plan));
    }
    return result;
}
} // namespace cr
