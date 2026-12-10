#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <string>

namespace cr {
struct HttpResponse {
    int status = 0;
    std::string body;
    std::map<std::string, std::string> headers;
    std::string error;
};
using ProgressFn = std::function<void(std::uint64_t done, std::uint64_t total)>;
HttpResponse http_request(const std::string& method, const std::string& url,
                          const std::string& body = {},
                          const std::map<std::string, std::string>& headers = {},
                          int timeout_ms = 15000, const std::string& proxy_url = {},
                          const ProgressFn& progress_cb = {}, std::atomic<bool>* cancel_flag = nullptr,
                          bool follow_redirects = true);
std::string url_encode(const std::string& value);
std::string url_decode(const std::string& value, bool query = false);
} // namespace cr
