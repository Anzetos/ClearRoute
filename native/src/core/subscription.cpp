#include "subscription.hpp"

#include <algorithm>
#include <exception>
#include <limits>
#include <set>
#include <sstream>
#include <stdexcept>
#include <system_error>

namespace cr {
namespace {
std::string trim(const std::string& text) {
    const auto start = text.find_first_not_of(" \t\r\n");
    return start == std::string::npos ? "" : text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1);
}
std::string lower(std::string text) {
    for (auto& c : text) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return text;
}
std::vector<std::string> fields(const std::string& text) {
    std::vector<std::string> result;
    bool quoted = false, escaped = false;
    size_t start = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (escaped) escaped = false;
        else if (quoted && c == '\\') escaped = true;
        else if (c == '"') quoted = !quoted;
        else if (c == ';' && !quoted) { result.push_back(text.substr(start, i - start)); start = i + 1; }
    }
    result.push_back(text.substr(start));
    return result;
}
json empty_userinfo() { return {{"upload", 0}, {"download", 0}, {"total_bytes", 0}, {"used_bytes", 0}, {"expire_ts", 0}}; }
json subscription_userinfo(const std::string& value) {
    std::map<std::string, std::uint64_t> parsed;
    for (const auto& field : fields(value)) {
        const auto equal = field.find('=');
        if (equal == std::string::npos) continue;
        const auto number = trim(field.substr(equal + 1));
        if (number.empty() || number.find_first_not_of("0123456789") != std::string::npos) continue;
        try { parsed[lower(trim(field.substr(0, equal)))] = std::stoull(number); }
        catch (const std::out_of_range&) { continue; } // Ignore malformed quota fields.
    }
    const auto upload = parsed["upload"], download = parsed["download"];
    const auto used = upload + std::min(download, std::numeric_limits<std::uint64_t>::max() - upload);
    return {{"upload", upload}, {"download", download}, {"used_bytes", used},
            {"total_bytes", parsed["total"]}, {"expire_ts", parsed["expire"]}};
}
std::string download_filename(const std::string& headers, const std::string& resource) {
    std::string preferred, basic;
    for (const auto& entry : fields(headers)) {
        const auto equal = entry.find('=');
        if (equal == std::string::npos) continue;
        const auto key = lower(trim(entry.substr(0, equal)));
        auto value = trim(entry.substr(equal + 1));
        if (key == "filename*") {
            const auto first = value.find('\'');
            const auto end = first == std::string::npos ? first : value.find('\'', first + 1);
            if (end != std::string::npos && lower(value.substr(0, first)) == "utf-8")
                preferred = url_decode(value.substr(end + 1));
        } else if (key == "filename") {
            if (value.size() > 1 && value.front() == '"' && value.back() == '"') {
                basic.clear();
                for (size_t i = 1; i + 1 < value.size(); ++i) {
                    if (value[i] == '\\' && i + 2 < value.size()) ++i;
                    basic += value[i];
                }
            } else basic = value;
        }
    }
    for (const auto& value : {preferred, basic, url_decode(resource)}) {
        const auto clean = trim(filename(value));
        if (!clean.empty() && clean != "." && clean != ".." && clean.find('\0') == std::string::npos) {
            try { utf8_to_wide(clean); return clean; }
            catch (const std::system_error&) { continue; }
        }
    }
    return {};
}
} // namespace

SubscriptionDownload download_subscription(const std::string& url, const std::string& proxy_url,
                                           const ProgressFn& progress_cb) {
    const auto response = http_request("GET", url, {}, {{"User-Agent", "clash.meta"}, {"Accept", "*/*"}},
                                       15000, proxy_url, progress_cb);
    if (!response.error.empty()) throw std::runtime_error("Subscription download: " + response.error);
    if (response.status < 200 || response.status >= 300)
        throw std::runtime_error("Subscription download returned HTTP " + std::to_string(response.status));
    const auto header = [&](const std::string& name) {
        const auto value = response.headers.find(name);
        return value == response.headers.end() ? "" : value->second;
    };
    const auto address_start = url.find("://") + 3;
    const auto address_end = url.find_first_of("/?#", address_start);
    const auto host = url.substr(address_start, address_end - address_start);
    const auto end = url.find_first_of("?#", address_start);
    const auto resource = address_end != std::string::npos && url[address_end] == '/'
        ? url.substr(address_end, end - address_end) : "";
    const auto file = download_filename(header("content-disposition"), resource);
    auto name = file;
    const auto dot = name.rfind('.');
    if (dot != std::string::npos && dot > 0) name.resize(dot);
    if (name.empty()) name = host;
    auto parsed = parse_subscription_content(response.body, file);
    return {name, std::move(parsed.first), std::move(parsed.second), url, file,
            subscription_userinfo(header("subscription-userinfo"))};
}

ProfileStore::ProfileStore(const std::string& data_dir)
    : data_dir_(data_dir), directory_(join_path(data_dir, "profiles")), index_(join_path(directory_, "index.json")) {}
json ProfileStore::list() const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    auto entries = read_json_file(index_, json::array());
    if (!entries.is_array()) throw std::runtime_error("Profile index must be a JSON array");
    return entries;
}
json ProfileStore::find(const std::string& id) const {
    for (const auto& profile : list()) if (profile.at("id") == id) return profile;
    throw std::out_of_range("Profile not found: " + id);
}
std::string ProfileStore::canonical_profile_path(const std::string& id) const {
    if (id.empty() || id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") != std::string::npos)
        throw std::invalid_argument("Invalid profile ID");
    return join_path(directory_, id + ".yaml");
}
std::string ProfileStore::profile_path(const json& profile) const {
    const auto canonical = canonical_profile_path(profile.at("id").get<std::string>());
    // Python always stores YAML at <id>.yaml. Its filename field describes the source.
    if (file_exists(canonical)) return canonical;
    auto name = profile.value("filename", std::string{});
    if (name.empty()) return canonical;
    if (name == "." || name == ".." || filename(name) != name ||
        name.find_first_of(":<>\"|?*") != std::string::npos || name.find('\0') != std::string::npos ||
        name.back() == '.' || name.back() == ' ')
        return canonical;
    const auto lowered = lower(name);
    const auto extension = lowered.find_last_of('.');
    if (extension == std::string::npos ||
        (lowered.substr(extension) != ".yaml" && lowered.substr(extension) != ".yml")) return canonical;
    for (const auto& other : list()) {
        const auto other_id = other.at("id").get<std::string>();
        if (other.at("id") != profile.at("id") &&
            (lower(other_id + ".yaml") == lowered ||
             lower(other.value("filename", std::string{})) == lowered)) return canonical;
    }
    return join_path(directory_, name);
}
FileSignature ProfileStore::signature(const std::string& id) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return get_file_mtime_size(profile_path(find(id)));
}
std::string ProfileStore::file_path(const std::string& id) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return profile_path(find(id));
}
std::string ProfileStore::get_yaml(const std::string& id) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return read_file_utf8(profile_path(find(id)));
}
ProfileSummary ProfileStore::get_summary(const std::string& id) const {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    const auto path = profile_path(find(id));
    const auto signature = get_file_mtime_size(path);
    auto entry = summaries_.find(path);
    if (entry == summaries_.end() || entry->second.first != signature) {
        auto summary = parse_profile_summary(read_file_utf8(path));
        entry = summaries_.insert_or_assign(path, std::make_pair(signature, std::move(summary))).first;
    }
    return entry->second.second;
}
json ProfileStore::add(const std::string& name, const std::string& yaml_text, const json& metadata) {
    auto data = metadata;
    data.erase("id");
    data["name"] = name;
    data["yaml_text"] = yaml_text;
    return save_many(json::array({data})).at(0);
}
json ProfileStore::update(const std::string& id, const std::string& yaml_text, const json& metadata) {
    return update(id, yaml_text, std::string{}, metadata);
}
json ProfileStore::update(const std::string& id, const std::string& yaml_text, const std::string& name,
                          const json& metadata) {
    auto data = metadata;
    data["id"] = id;
    if (!name.empty()) data["name"] = name;
    data["yaml_text"] = yaml_text;
    return save_many(json::array({data})).at(0);
}

json ProfileStore::save_many(const json& entries) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    StateFileLock state(data_dir_);
    auto index = list();
    auto saved = json::array();
    struct Backup { std::string path, text; bool existed; };
    std::vector<Backup> backups;
    std::set<std::string> ids;
    try {
        for (auto entry : entries) {
            const auto text = entry.at("yaml_text").get<std::string>();
            entry.erase("yaml_text");
            const bool exists = entry.contains("id");
            const auto id = exists ? entry.at("id").get<std::string>() : generate_uuid_hex();
            if (!ids.insert(id).second) throw std::invalid_argument("Duplicate profile update ID: " + id);
            auto position = std::find_if(index.begin(), index.end(), [&](const json& row) { return row.at("id") == id; });
            if (exists && position == index.end()) throw std::out_of_range("Profile not found: " + id);
            auto profile = exists ? *position : json{{"id", id}, {"format", "clash"}, {"url", ""},
                                                      {"userinfo", empty_userinfo()}};
            const auto path = canonical_profile_path(id);
            const auto previous_path = exists ? profile_path(profile) : path;
            if (entry.value("filename", std::string{}).empty()) entry.erase("filename");
            if (entry.value("name", std::string{}).empty()) entry.erase("name");
            profile.update(entry);
            if (!profile.contains("name")) profile["name"] = id;
            if (!profile.contains("filename") || profile.at("filename") == "") profile["filename"] = filename(path);
            auto info = empty_userinfo();
            if (profile.contains("userinfo") && !profile.at("userinfo").is_null()) info.update(profile.at("userinfo"));
            profile["userinfo"] = std::move(info);
            profile["updated_at"] = utc_timestamp();
            if (!exists && file_exists(path)) throw std::runtime_error("Profile file already exists");
            const bool in_place = exists && previous_path == path;
            const bool prev_exists = exists && file_exists(previous_path);
            const auto old_text = prev_exists ? read_file_utf8(previous_path) : "";
            backups.push_back({path, (in_place && prev_exists) ? old_text : "", in_place && prev_exists});
            atomic_write_text(path, text);
            summaries_.erase(path);
            if (exists && !in_place && prev_exists) {
                backups.push_back({previous_path, old_text, true});
                remove_file(previous_path);
                summaries_.erase(previous_path);
            }
            if (exists) *position = profile;
            else index.push_back(profile);
            saved.push_back(std::move(profile));
        }
        if (!saved.empty()) atomic_write_json(index_, index);
    } catch (const std::exception& failure) {
        std::string errors;
        for (auto it = backups.rbegin(); it != backups.rend(); ++it) {
            try {
                if (it->existed) atomic_write_text(it->path, it->text);
                else remove_file(it->path);
            } catch (const std::exception& error) { errors += std::string("\n") + error.what(); }
        }
        if (!errors.empty()) throw std::runtime_error(std::string(failure.what()) + "\nProfile recovery failed:" + errors);
        throw;
    }
    return saved;
}

json ProfileStore::rename(const std::string& id, const std::string& new_name) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    StateFileLock state(data_dir_);
    const auto a = new_name.find_first_not_of(" \t\r\n");
    const auto b = new_name.find_last_not_of(" \t\r\n");
    if (a == std::string::npos) throw std::invalid_argument(u8"订阅名称不能为空");
    const std::string trimmed = new_name.substr(a, b - a + 1);
    if (trimmed == "---") throw std::invalid_argument(u8"订阅名称不能为 \"---\"");
    auto entries = list();
    const auto found = std::find_if(entries.begin(), entries.end(), [&](const json& row) { return row.at("id") == id; });
    if (found == entries.end()) throw std::out_of_range("Profile not found: " + id);
    const std::string lowered = lower(trimmed);
    for (const auto& row : entries) {
        if (row.at("id") != id && lower(row.value("name", std::string{})) == lowered) {
            throw std::invalid_argument(u8"已存在同名订阅：" + trimmed);
        }
    }
    if (!found->contains("source_name") && found->value("url", std::string{}).empty()) {
        (*found)["source_name"] = found->value("name", std::string{});
    }
    (*found)["name"] = trimmed;
    (*found)["updated_at"] = utc_timestamp();
    json result = *found;
    atomic_write_json(index_, entries);
    return result;
}

void ProfileStore::remove(const std::string& id) {
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    StateFileLock state(data_dir_);
    auto entries = list();
    const auto found = std::find_if(entries.begin(), entries.end(), [&](const json& row) { return row.at("id") == id; });
    if (found == entries.end()) throw std::out_of_range("Profile not found: " + id);
    const auto path = profile_path(*found);
    const auto original = entries;
    entries.erase(found);
    atomic_write_json(index_, entries);
    try { remove_file(path); }
    catch (const std::exception& failure) {
        try { atomic_write_json(index_, original); }
        catch (const std::exception& error) {
            throw std::runtime_error(std::string(failure.what()) + "\nRestore profile index: " + error.what());
        }
        throw;
    }
    summaries_.erase(path);
}
SubscriptionDownload ProfileStore::download_subscription(const std::string& url, const std::string& proxy_url,
                                                          const ProgressFn& progress_cb) {
    return cr::download_subscription(url, proxy_url, progress_cb);
}
} // namespace cr
