#include "mihomo_manager.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <algorithm>
#include <chrono>
#include <exception>
#include <limits>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <tuple>

namespace cr {
namespace {
void require_success(const HttpResponse& result, const std::string& operation) {
    if (!result.error.empty()) throw std::runtime_error(operation + ": " + result.error);
    if (result.status < 200 || result.status >= 300)
        throw std::runtime_error(operation + ": HTTP " + std::to_string(result.status));
}

void check_ports(const std::set<int>& ports) {
    if (ports.empty()) return;
    WSADATA data{};
    const auto status = WSAStartup(MAKEWORD(2, 2), &data);
    if (status) throw std::system_error(status, std::system_category(), "Initialize Winsock");
    struct Cleanup { ~Cleanup() { WSACleanup(); } } cleanup;
    for (int port : ports) {
        if (port < 1 || port > 65535) throw std::invalid_argument("Invalid Mihomo port");
        struct Socket { SOCKET handle; ~Socket() { if (handle != INVALID_SOCKET) closesocket(handle); } };
        for (auto protocol : {SOCK_STREAM, SOCK_DGRAM}) {
            Socket socket_handle{socket(AF_INET, protocol, 0)};
            if (socket_handle.handle == INVALID_SOCKET)
                throw std::system_error(WSAGetLastError(), std::system_category(), "Create port probe socket");
            const BOOL exclusive = TRUE;
            if (setsockopt(socket_handle.handle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                           reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) == SOCKET_ERROR)
                throw std::system_error(WSAGetLastError(), std::system_category(), "Set port probe socket options");
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<u_short>(port));
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (bind(socket_handle.handle, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR)
                throw std::system_error(WSAGetLastError(), std::system_category(),
                                        "Mihomo port " + std::to_string(port) + " is unavailable");
        }
    }
}

void wait_ready(const ChildProcess& process, const MihomoClient& client,
                const std::string& log, const std::string& target = {}) {
    auto until = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    for (;;) {
        if (!process.running()) {
            throw std::runtime_error("Mihomo exited during startup (" + std::to_string(process.exit_code()) +
                                     ")\n" + read_log_tail(log));
        }
        try {
            client.get_version();
            if (!target.empty()) client.select_proxy("GLOBAL", target);
            return;
        } catch (const std::exception& error) {
            if (std::chrono::steady_clock::now() >= until)
                throw std::runtime_error(std::string("Mihomo controller startup timed out: ") +
                                         error.what() + "\n" + read_log_tail(log));
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(125));
    }
}

bool same_secondary(const SecondaryPlan& a, const SecondaryPlan& b) {
    return std::tie(a.port, a.controller_port, a.profile_id, a.mode, a.node, a.selection_target, a.config_yaml) ==
           std::tie(b.port, b.controller_port, b.profile_id, b.mode, b.node, b.selection_target, b.config_yaml);
}

std::string lowercase(std::string text) {
    for (auto& c : text) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return text;
}
std::string normal_version(std::string value) {
    value = lowercase(value);
    auto begin = value.find_first_not_of(" \r\n\t");
    if (begin == std::string::npos) return {};
    value = value.substr(begin, value.find_last_not_of(" \r\n\t") - begin + 1);
    return value.front() == 'v' ? value.substr(1) : value;
}
bool cancelled(const std::atomic<bool>* flag) { return flag && flag->load(); }

bool wait_for_archive(const ChildProcess& child, const std::atomic<bool>* flag, const char* operation) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!child.wait(100)) {
        if (cancelled(flag)) {
            child.stop();
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            child.stop();
            throw std::runtime_error(std::string(operation) + " timed out");
        }
    }
    return !cancelled(flag);
}

bool extract_mihomo(const std::string& archive, const std::string& listing, const std::string& staged,
                    const std::atomic<bool>* flag) {
    if (cancelled(flag)) return false;
    const auto tar = join_path(windows_system_directory(), "tar.exe");
    const ChildProcess list(tar, {"-tf", archive}, {}, listing);
    if (!wait_for_archive(list, flag, "List Mihomo ZIP")) return false;
    const auto output = read_file_utf8(listing);
    if (list.exit_code()) throw std::runtime_error("List Mihomo ZIP: " + output);
    std::istringstream entries(output);
    std::vector<std::string> binaries;
    for (std::string entry; std::getline(entries, entry);) {
        if (cancelled(flag)) return false;
        if (!entry.empty() && entry.back() == '\r') entry.pop_back();
        const auto name = lowercase(filename(entry));
        if (name.compare(0, 6, "mihomo") == 0 && name.size() > 4 && name.substr(name.size() - 4) == ".exe")
            binaries.push_back(entry);
    }
    if (cancelled(flag)) return false;
    if (binaries.size() != 1) throw std::runtime_error("Mihomo ZIP must contain exactly one Mihomo executable");
    // Stream the selected member without writing archive-provided paths.
    const ChildProcess extract(tar, {"-xf", archive, "-O", "--", binaries.front()}, {}, staged, false, false);
    if (!wait_for_archive(extract, flag, "Extract Mihomo ZIP")) return false;
    if (extract.exit_code() || get_file_mtime_size(staged).second == 0)
        throw std::runtime_error("Unable to extract the Mihomo executable");
    return true;
}

} // namespace

KernelStagingFiles::KernelStagingFiles(std::initializer_list<std::string> paths) : paths_(paths) {}
KernelStagingFiles::~KernelStagingFiles() {
    try { cleanup(); } catch (...) {} // Explicit cleanup reports failures.
}
void KernelStagingFiles::cleanup() {
    std::string failures;
    for (auto path = paths_.begin(); path != paths_.end();) {
        try {
            remove_file(*path);
            path = paths_.erase(path);
        } catch (const std::exception& error) {
            failures += "\n" + std::string(error.what());
            ++path;
        }
    }
    if (!failures.empty()) throw std::runtime_error("Clean up Mihomo staging files:" + failures);
}
void KernelStagingFiles::cleanup_after_failure(const std::exception& failure) {
    try { cleanup(); }
    catch (const std::exception& cleanup) {
        throw std::runtime_error(std::string(failure.what()) + "\n" + cleanup.what());
    }
}

MihomoClient::MihomoClient(int controller_port, std::string secret, int timeout_ms)
    : MihomoClient("http://127.0.0.1:" + std::to_string(controller_port), std::move(secret), timeout_ms) {
    if (controller_port <= 0 || controller_port > 65535) throw std::invalid_argument("Invalid controller port");
}
MihomoClient::MihomoClient(std::string controller_url, std::string secret, int timeout_ms)
    : base_(std::move(controller_url)), secret_(std::move(secret)), timeout_(timeout_ms) {
    while (!base_.empty() && base_.back() == '/') base_.pop_back();
}
json MihomoClient::request(const std::string& method, const std::string& path,
                           const json& payload, int timeout_ms, bool counters_only) const {
    std::map<std::string, std::string> headers;
    if (!secret_.empty()) headers["Authorization"] = "Bearer " + secret_;
    if (!payload.is_null()) headers["Content-Type"] = "application/json";
    auto result = http_request(method, base_ + path, payload.is_null() ? "" : payload.dump(), headers,
                               timeout_ms ? timeout_ms : timeout_, {}, {}, nullptr, false);
    require_success(result, "Mihomo controller " + method + " " + path);
    if (result.body.empty()) return nullptr;
    if (counters_only) {
        return json::parse(result.body, [](int depth, json::parse_event_t event, json& value) {
            return depth != 1 || event != json::parse_event_t::key || value != "connections";
        });
    }
    return json::parse(result.body);
}
json MihomoClient::get_version() const { return request("GET", "/version"); }
json MihomoClient::get_proxies() const { return request("GET", "/proxies"); }
json MihomoClient::select_proxy(const std::string& group, const std::string& node) const {
    return request("PUT", "/proxies/" + url_encode(group), {{"name", node}});
}
json MihomoClient::delay_test_proxy(const std::string& name, int timeout_ms) const {
    if (timeout_ms <= 0 || timeout_ms > std::numeric_limits<int>::max() - 2000)
        throw std::invalid_argument("Invalid delay test timeout");
    const auto path = "/proxies/" + url_encode(name) + "/delay?url=" +
        url_encode("http://www.gstatic.com/generate_204") + "&timeout=" + std::to_string(timeout_ms);
    return request("GET", path, nullptr, std::max(timeout_, timeout_ms + 2000));
}
json MihomoClient::reload_config(const std::string& path) const {
    return request("PUT", "/configs?force=true", {{"path", absolute_path(path)}}, std::max(timeout_, 30000));
}
json MihomoClient::get_connections(bool include_details) const {
    return request("GET", "/connections", nullptr, 0, !include_details);
}
json MihomoClient::close_connection(const std::string& id) const {
    return request("DELETE", "/connections/" + url_encode(id));
}
json MihomoClient::close_all_connections() const { return request("DELETE", "/connections"); }

MihomoProcessManager::MihomoProcessManager(AppPaths paths) : paths_(std::move(paths)) {}
MihomoProcessManager::~MihomoProcessManager() {
    try { stop_all(); } catch (...) {} // Destruction is best-effort, shutdown reports failures.
}
std::string MihomoProcessManager::find_mihomo(const json& settings) const {
    auto path = settings.value("mihomo_path", std::string{});
    if (path.empty()) path = join_path(paths_.bin_dir, "mihomo.exe");
    else if (path.find(':') == std::string::npos && path.compare(0, 2, "\\\\") != 0)
        path = join_path(paths_.base_dir, path);
    return file_exists(path) ? absolute_path(path) : "";
}
bool MihomoProcessManager::running() const { return main_.running(); }
std::time_t MihomoProcessManager::started_at() const { return running() ? started_ : 0; }
MihomoClient MihomoProcessManager::client(const json& settings, int timeout_ms) {
    return MihomoClient(settings.at("controller_port").get<int>(), settings.at("controller_secret").get<std::string>(),
                        timeout_ms);
}
std::string MihomoProcessManager::read_mihomo_version(const std::string& exe) { return cr::read_mihomo_version(exe); }

void MihomoProcessManager::apply(const json& settings, const HybridPlan& plan, bool restart) {
    const auto previous_settings = current_settings_;
    const auto previous_plan = current_plan_;
    const auto before = generation_;
    try {
        apply_impl(settings, plan, restart);
    } catch (const std::exception& failure) {
        if (generation_ != before || (!previous_settings.is_null() && !running())) {
            try {
                stop_all();
                if (!previous_settings.is_null()) apply_impl(previous_settings, previous_plan, true);
            } catch (const std::exception& recovery) {
                throw std::runtime_error(std::string(failure.what()) + "\nMihomo recovery failed: " + recovery.what());
            }
        }
        throw;
    }
}

void MihomoProcessManager::apply_impl(const json& settings, const HybridPlan& plan, bool restart) {
    const auto exe = find_mihomo(settings);
    if (exe.empty()) throw std::runtime_error("mihomo.exe was not found");
    const auto control = client(settings, 900);
    const int mixed = settings.at("mixed_port").get<int>(), ctl = settings.at("controller_port").get<int>();
    std::set<int> requested;
    const auto reserve = [&](int port) {
        if (port <= 0 || port > 65535 || !requested.insert(port).second)
            throw std::invalid_argument("Duplicate or invalid Mihomo port: " + std::to_string(port));
    };
    reserve(mixed);
    reserve(ctl);
    for (const auto& instance : plan.secondary_instances) {
        reserve(instance.port);
        reserve(instance.controller_port);
    }
    if (settings.at("takeover_mode") == "whitelist") {
        for (const auto& proxy : plan.proxifyre_config.at("proxies")) {
            const auto endpoint = proxy.at("socks5ProxyEndpoint").get<std::string>();
            reserve(std::stoi(endpoint.substr(endpoint.rfind(':') + 1)));
        }
    }
    std::set<int> new_ports;
    for (int port : requested) if (!live_ports_.count(port)) new_ports.insert(port);
    check_ports(new_ports);
    const auto config = join_path(paths_.runtime_dir, "main_config.yaml");
    const bool same_topology = plan.secondary_instances.size() == current_plan_.secondary_instances.size() &&
        std::equal(plan.secondary_instances.begin(), plan.secondary_instances.end(),
                   current_plan_.secondary_instances.begin(), same_secondary);
    const bool secondaries_alive = secondary_.size() == plan.secondary_instances.size() &&
        std::all_of(secondary_.begin(), secondary_.end(), [](const auto& entry) { return entry.second.running(); });
    const bool keep_main = running() && !restart && exe == executable_ && same_topology && secondaries_alive &&
        current_settings_.at("controller_port") == settings.at("controller_port") &&
        current_settings_.at("controller_secret") == settings.at("controller_secret") &&
        (current_settings_.at("takeover_mode") == "tun") == (settings.at("takeover_mode") == "tun");
    if (keep_main) {
        if (plan.main_config_yaml != current_plan_.main_config_yaml) {
            atomic_write_text(config, plan.main_config_yaml);
            try {
                control.reload_config(config);
            } catch (const std::exception& failure) {
                try {
                    atomic_write_text(config, current_plan_.main_config_yaml);
                    control.reload_config(config);
                } catch (const std::exception& recovery) {
                    ++generation_;
                    throw std::runtime_error(std::string(failure.what()) + "\nConfig reload recovery failed: " + recovery.what());
                }
                throw;
            }
        }
    } else {
        ++generation_;
        stop_all();
        check_ports(requested);
        ensure_dir(paths_.runtime_dir);
        atomic_write_text(config, plan.main_config_yaml);
        const auto log = join_path(paths_.runtime_dir, "mihomo.log");
        try {
            executable_ = exe;
            main_ = ChildProcess(exe, {"-d", paths_.runtime_dir, "-f", config}, paths_.runtime_dir, log, true);
            wait_ready(main_, control, log);
            started_ = std::time(nullptr);
            for (const auto& instance : plan.secondary_instances) {
                const auto home = join_path(paths_.runtime_dir, "sub_" + std::to_string(instance.port));
                const auto sub_config = join_path(home, "config.yaml");
                const auto sub_log = join_path(home, "mihomo.log");
                atomic_write_text(sub_config, instance.config_yaml);
                auto added = secondary_.try_emplace(instance.controller_port, exe,
                    std::vector<std::string>{"-d", home, "-f", sub_config}, home, sub_log, true);
                wait_ready(added.first->second, MihomoClient(instance.controller_port,
                    settings.at("controller_secret").get<std::string>(), 900), sub_log, instance.selection_target);
            }
        } catch (const std::exception& failure) {
            try { stop_all(); }
            catch (const std::exception& cleanup) {
                throw std::runtime_error(std::string(failure.what()) + "\nStop partial Mihomo startup: " + cleanup.what());
            }
            throw;
        }
    }
    executable_ = exe;
    current_settings_ = settings;
    current_plan_ = plan;
    live_ports_ = std::move(requested);
}

void MihomoProcessManager::stop_all() {
    std::string failures;
    for (auto i = secondary_.begin(); i != secondary_.end();) {
        try {
            i->second.stop();
            i = secondary_.erase(i);
        } catch (const std::exception& error) {
            failures += std::string(error.what()) + "\n";
            ++i;
        }
    }
    try { main_.stop(); main_ = ChildProcess(); started_ = 0; }
    catch (const std::exception& error) { failures += error.what(); }
    if (!failures.empty()) throw std::runtime_error(failures);
    current_plan_ = {};
    current_settings_ = nullptr;
    live_ports_.clear();
    executable_.clear();
}

std::string read_mihomo_version(const std::string& exe) {
    if (exe.empty() || !file_exists(exe)) return {};
    const auto result = capture_command(exe, {"-v"}, 5000);
    if (result.exit_code) throw std::runtime_error("Mihomo version command failed: " + result.output);
    static const std::regex version(R"(\bv[0-9]+(?:\.[0-9]+)+(?:-[a-zA-Z0-9_.]+)?)", std::regex::icase);
    std::smatch match;
    return std::regex_search(result.output, match, version) ? match.str() : "";
}

UpdateOutcome download_latest_mihomo(const std::string& bin_dir, const ProgressFn& progress_cb,
                                     std::atomic<bool>* cancel_flag, const std::string& current_version,
                                     const std::string& destination, const std::function<void()>& before_install) {
    if (cancelled(cancel_flag)) return UpdateOutcome::Cancelled;
    const auto release = http_request("GET", "https://api.github.com/repos/MetaCubeX/mihomo/releases/latest",
        {}, {{"Accept", "application/vnd.github+json"}}, 30000, {}, {}, cancel_flag);
    if (cancelled(cancel_flag)) return UpdateOutcome::Cancelled;
    require_success(release, "Query latest Mihomo release");
    const auto manifest = json::parse(release.body);
    const auto tag = manifest.at("tag_name").get<std::string>();
    if (!current_version.empty() && normal_version(current_version) == normal_version(tag))
        return UpdateOutcome::UpToDate;
#if defined(__aarch64__) || defined(_M_ARM64)
    const std::string prefix = "mihomo-windows-arm64";
#elif defined(__i386__) || defined(_M_IX86)
    const std::string prefix = "mihomo-windows-386";
#else
    const std::string prefix = "mihomo-windows-amd64";
#endif
    std::set<std::tuple<int, std::string, std::string>> candidates;
    const auto suffix = "-" + lowercase(tag);
    for (const auto& asset : manifest.at("assets")) {
        const auto name = lowercase(asset.at("name").get<std::string>());
        if (name.compare(0, prefix.size(), prefix) != 0 || name.size() < prefix.size() + 4 ||
            name.substr(name.size() - 4) != ".zip") continue;
        auto variant = name.substr(prefix.size(), name.size() - prefix.size() - 4);
        if (!variant.empty() && variant.front() != '-') continue;
        if (variant.size() >= suffix.size() && variant.substr(variant.size() - suffix.size()) == suffix)
            variant.resize(variant.size() - suffix.size());
        const int priority = variant == "-v1" ? 0 : variant == "-compatible" ? 1 : variant.empty() ? 2 : 3;
        candidates.emplace(priority, name, asset.at("browser_download_url").get<std::string>());
    }
    if (candidates.empty()) throw std::runtime_error("Release has no compatible Windows Mihomo ZIP");
    const auto& source = std::get<2>(*candidates.begin());
    if (source.compare(0, 19, "https://github.com/") != 0)
        throw std::runtime_error("Unexpected Mihomo release asset host");
    const auto dest = absolute_path(destination.empty() ? join_path(bin_dir, "mihomo.exe") : destination);
    const auto base = join_path(parent_path(dest), ".mihomo-" + generate_uuid_hex());
    const auto archive = base + ".zip";
    const auto listing = base + ".list";
    const auto staged = base + ".exe";
    KernelStagingFiles files{archive, listing, staged};

    auto outcome = UpdateOutcome::Cancelled;
    try {
        const auto download = http_request("GET", source, {}, {}, 60000, {}, progress_cb, cancel_flag);
        if (!cancelled(cancel_flag)) {
            require_success(download, "Download Mihomo ZIP");
            ensure_dir(parent_path(dest));
            atomic_write_text(archive, download.body);
            if (extract_mihomo(archive, listing, staged, cancel_flag) && !cancelled(cancel_flag)) {
                if (before_install) before_install();
                if (!MoveFileExW(utf8_to_wide(staged).c_str(), utf8_to_wide(dest).c_str(),
                                 MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                    throw std::system_error(GetLastError(), std::system_category(), "Install Mihomo executable");
                outcome = UpdateOutcome::Installed;
            }
        }
    } catch (const std::exception& failure) {
        files.cleanup_after_failure(failure);
        throw;
    }
    files.cleanup();
    return outcome;
}
} // namespace cr
