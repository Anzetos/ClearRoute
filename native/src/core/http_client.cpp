#include "http_client.hpp"
#include "paths.hpp"

#include <windows.h>
#include <winhttp.h>
#include <array>
#include <limits>
#include <memory>
#include <stdexcept>
#include <system_error>

namespace cr {
namespace {
struct HttpCloser {
    void operator()(void* handle) const { WinHttpCloseHandle(handle); }
};
using Internet = std::unique_ptr<void, HttpCloser>;

[[noreturn]] void http_error(const char* operation, DWORD code = GetLastError()) {
    throw std::system_error(static_cast<int>(code), std::system_category(), operation);
}

struct RequestState {
    HANDLE completed = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE closed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD error = 0;
    DWORD bytes = 0;

    ~RequestState() {
        if (completed) CloseHandle(completed);
        if (closed) CloseHandle(closed);
    }

    void wait(std::atomic<bool>* cancel) const {
        for (;;) {
            if (cancel && cancel->load()) throw std::runtime_error("Cancelled");
            DWORD status = WaitForSingleObject(completed, cancel ? 50 : INFINITE);
            if (status == WAIT_OBJECT_0) break;
            if (status != WAIT_TIMEOUT) http_error("Wait for HTTP response");
        }
        if (error) http_error("WinHTTP request", error);
    }
};

void CALLBACK request_callback(HINTERNET, DWORD_PTR context, DWORD status, LPVOID info, DWORD size) {
    if (!context) return;
    auto& state = *reinterpret_cast<RequestState*>(context);
    if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        SetEvent(state.closed);
        return;
    }
    if (status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR)
        state.error = static_cast<WINHTTP_ASYNC_RESULT*>(info)->dwError;
    else if (status == WINHTTP_CALLBACK_STATUS_READ_COMPLETE)
        state.bytes = size;
    else if (status != WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE &&
             status != WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE)
        return;
    SetEvent(state.completed);
}

class Request {
public:
    explicit Request(HINTERNET handle) : handle_(handle) {
        if (!handle_) http_error("WinHttpOpenRequest");
        if (!state.completed || !state.closed) http_error("Create HTTP events");
        DWORD_PTR context = reinterpret_cast<DWORD_PTR>(&state);
        if (!WinHttpSetOption(handle_.get(), WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context)))
            http_error("Set WinHTTP context");
        if (WinHttpSetStatusCallback(handle_.get(), request_callback,
                WINHTTP_CALLBACK_FLAG_SENDREQUEST_COMPLETE | WINHTTP_CALLBACK_FLAG_HEADERS_AVAILABLE |
                WINHTTP_CALLBACK_FLAG_READ_COMPLETE | WINHTTP_CALLBACK_FLAG_REQUEST_ERROR |
                WINHTTP_CALLBACK_FLAG_HANDLES, 0) == WINHTTP_INVALID_STATUS_CALLBACK)
            http_error("Set WinHTTP callback");
    }
    ~Request() {
        handle_.reset();
        WaitForSingleObject(state.closed, INFINITE);
    }
    HINTERNET get() const { return handle_.get(); }
    RequestState state;
private:
    Internet handle_;
};

struct Url {
    std::wstring host, resource;
    INTERNET_PORT port;
    bool secure;
};

Url parse_url(const std::string& url) {
    if (url.find('\0') != std::string::npos) throw std::invalid_argument("NUL in URL");
    auto wide = utf8_to_wide(url.substr(0, url.find('#')));
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwHostNameLength = parts.dwUrlPathLength = parts.dwExtraInfoLength = DWORD(-1);
    parts.dwUserNameLength = parts.dwPasswordLength = DWORD(-1);
    if (!WinHttpCrackUrl(wide.c_str(), 0, 0, &parts) || !parts.dwHostNameLength ||
        (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS) ||
        parts.dwUserNameLength || parts.dwPasswordLength)
        throw std::invalid_argument("Expected an HTTP or HTTPS URL without credentials");
    std::wstring path = parts.dwUrlPathLength
        ? std::wstring(parts.lpszUrlPath, parts.dwUrlPathLength) : L"/";
    if (parts.dwExtraInfoLength) path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    return {std::wstring(parts.lpszHostName, parts.dwHostNameLength), path,
            parts.nPort, parts.nScheme == INTERNET_SCHEME_HTTPS};
}

void read_headers(HINTERNET request, HttpResponse& result) {
    DWORD status = 0, size = sizeof(status);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             nullptr, &status, &size, nullptr))
        http_error("Read HTTP status");
    result.status = static_cast<int>(status);
    size = 0;
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF, nullptr, nullptr, &size, nullptr)
        && GetLastError() != ERROR_INSUFFICIENT_BUFFER)
        http_error("Query HTTP header size");
    std::wstring headers(size / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_RAW_HEADERS_CRLF,
                            nullptr, headers.data(), &size, nullptr))
        http_error("Read HTTP headers");
    headers.resize(size / sizeof(wchar_t));
    size_t start = headers.find(L'\n');
    if (start == std::wstring::npos) return;
    for (++start; start < headers.size();) {
        size_t end = headers.find(L"\r\n", start);
        if (end == std::wstring::npos || end == start) break;
        size_t colon = headers.find(L':', start);
        if (colon < end) {
            auto key = wide_to_utf8(headers.substr(start, colon - start));
            for (char& ch : key) if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
            size_t value = colon + 1;
            while (value < end && (headers[value] == L' ' || headers[value] == L'\t')) ++value;
            auto inserted = result.headers.emplace(key, wide_to_utf8(headers.substr(value, end - value)));
            if (!inserted.second) inserted.first->second += ", " + wide_to_utf8(headers.substr(value, end - value));
        }
        start = end + 2;
    }
}
} // namespace

HttpResponse http_request(const std::string& method, const std::string& url, const std::string& body,
                          const std::map<std::string, std::string>& headers, int timeout_ms,
                          const std::string& proxy_url, const ProgressFn& progress_cb,
                          std::atomic<bool>* cancel_flag, bool follow_redirects) {
    HttpResponse result;
    // Keep the read buffer alive until WinHTTP reports that the request handle is closed.
    std::array<char, 65536> buffer;
    try {
        if (cancel_flag && cancel_flag->load()) throw std::runtime_error("Cancelled");
        const auto target = parse_url(url);
        std::wstring proxy;
        if (!proxy_url.empty()) {
            const auto address = parse_url(proxy_url);
            if (address.secure || address.resource != L"/")
                throw std::invalid_argument("Expected a proxy URL of the form http://host:port");
            proxy = address.host + L":" + std::to_wstring(address.port);
        }
        Internet session(WinHttpOpen(L"ClearRoute/1.0",
                                     proxy.empty() ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_NAMED_PROXY,
                                     proxy.empty() ? WINHTTP_NO_PROXY_NAME : proxy.c_str(),
                                     WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC));
        if (!session) http_error("WinHttpOpen");
        if (timeout_ms <= 0 || !WinHttpSetTimeouts(session.get(), timeout_ms, timeout_ms,
                                                   timeout_ms, timeout_ms)) {
            if (timeout_ms <= 0) throw std::invalid_argument("HTTP timeout must be positive");
            http_error("Set HTTP timeouts");
        }
        Internet connection(WinHttpConnect(session.get(), target.host.c_str(), target.port, 0));
        if (!connection) http_error("WinHttpConnect");
        Request request(WinHttpOpenRequest(connection.get(), utf8_to_wide(method).c_str(),
                                          target.resource.c_str(), nullptr, WINHTTP_NO_REFERER,
                                          WINHTTP_DEFAULT_ACCEPT_TYPES, target.secure ? WINHTTP_FLAG_SECURE : 0));
        if (!follow_redirects) {
            DWORD disable = WINHTTP_DISABLE_REDIRECTS;
            if (!WinHttpSetOption(request.get(), WINHTTP_OPTION_DISABLE_FEATURE, &disable, sizeof(disable)))
                http_error("Disable HTTP redirects");
        }
        std::wstring raw_headers;
        for (const auto& pair : headers) {
            if (pair.first.empty() || pair.first.find_first_of(":\r\n") != std::string::npos ||
                pair.second.find_first_of("\r\n") != std::string::npos ||
                pair.first.find('\0') != std::string::npos || pair.second.find('\0') != std::string::npos)
                throw std::invalid_argument("Invalid HTTP header");
            raw_headers += utf8_to_wide(pair.first + ": " + pair.second + "\r\n");
        }
        if (body.size() > std::numeric_limits<DWORD>::max()) throw std::length_error("HTTP body too large");
        const auto size = static_cast<DWORD>(body.size());
        if (!WinHttpSendRequest(request.get(), raw_headers.empty() ? nullptr : raw_headers.c_str(),
                                raw_headers.size(), size ? const_cast<char*>(body.data()) : nullptr,
                                size, size, reinterpret_cast<DWORD_PTR>(&request.state)))
            http_error("WinHttpSendRequest");
        request.state.wait(cancel_flag);
        if (!WinHttpReceiveResponse(request.get(), nullptr)) http_error("WinHttpReceiveResponse");
        request.state.wait(cancel_flag);
        read_headers(request.get(), result);
        std::uint64_t total = 0;
        const auto length = result.headers.find("content-length");
        if (length != result.headers.end() && !length->second.empty() &&
            length->second.find_first_not_of("0123456789") == std::string::npos)
            total = std::stoull(length->second);
        if (progress_cb) progress_cb(0, total);
        for (;;) {
            if (cancel_flag && cancel_flag->load()) throw std::runtime_error("Cancelled");
            if (!WinHttpReadData(request.get(), buffer.data(), buffer.size(), nullptr))
                http_error("WinHttpReadData");
            request.state.wait(cancel_flag);
            if (!request.state.bytes) break;
            result.body.append(buffer.data(), request.state.bytes);
            if (progress_cb) progress_cb(result.body.size(), total);
        }
        if (total && method != "HEAD" && result.status != 304 && result.body.size() != total)
            throw std::runtime_error("Incomplete HTTP response body");
    } catch (const std::exception& failure) {
        result.error = failure.what();
    }
    return result;
}

std::string url_encode(const std::string& value) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    for (unsigned char ch : value) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            result += static_cast<char>(ch);
        } else {
            result += '%';
            result += hex[ch >> 4];
            result += hex[ch & 15];
        }
    }
    return result;
}
std::string url_decode(const std::string& value, bool query) {
    const auto digit = [](char ch) {
        if (ch >= '0' && ch <= '9') return ch - '0';
        if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
        if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
        return -1;
    };
    std::string result;
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '%' && i + 2 < value.size()) {
            const int high = digit(value[i + 1]), low = digit(value[i + 2]);
            if (high >= 0 && low >= 0) {
                result += static_cast<char>(high * 16 + low);
                i += 2;
                continue;
            }
        }
        result += query && value[i] == '+' ? ' ' : value[i];
    }
    return result;
}
} // namespace cr
