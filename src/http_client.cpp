#include "link_scraper/http_client.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <random>
#include <thread>

#ifdef _WIN32
#include <windows.h>
#include <winhttp.h>
#endif

namespace link_scraper {

std::string url_encode(std::string_view value) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size() * 2);
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else if (c == ' ') {
            out.push_back('+');
        } else {
            out.push_back('%');
            out.push_back(kHex[(c >> 4) & 0xF]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

std::string base64_encode(std::string_view input) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((input.size() + 2) / 3) * 4);
    std::size_t i = 0;
    while (i < input.size()) {
        std::uint32_t octet_a = static_cast<unsigned char>(input[i++]);
        std::uint32_t octet_b = (i < input.size()) ? static_cast<unsigned char>(input[i++]) : 0;
        std::uint32_t octet_c = (i < input.size()) ? static_cast<unsigned char>(input[i++]) : 0;
        std::size_t rem = input.size() - (i - (octet_b == 0 && i == input.size() ? 0 : 0));
        (void)rem;

        std::uint32_t triple = (octet_a << 16) | (octet_b << 8) | octet_c;
        out.push_back(kAlphabet[(triple >> 18) & 0x3F]);
        out.push_back(kAlphabet[(triple >> 12) & 0x3F]);
        out.push_back(kAlphabet[(triple >> 6) & 0x3F]);
        out.push_back(kAlphabet[triple & 0x3F]);
    }
    std::size_t mod = input.size() % 3;
    if (mod == 1) {
        out[out.size() - 1] = '=';
        out[out.size() - 2] = '=';
    } else if (mod == 2) {
        out[out.size() - 1] = '=';
    }
    return out;
}

namespace {

int jitter_ms(int max_jitter_ms) {
    if (max_jitter_ms <= 0) return 0;
    thread_local std::mt19937 rng{std::random_device{}()};
    std::uniform_int_distribution<int> dist(0, max_jitter_ms);
    return dist(rng);
}

bool is_permanent_rate_limit(const HttpResponse& resp) {
    return resp.status_code == 429 &&
           resp.body.find("does not provide free scraping resources") != std::string::npos;
}

}  // namespace

AdaptiveThrottle::AdaptiveThrottle(int base_delay_ms, int max_delay_ms)
    : base_delay_ms_(std::max(0, base_delay_ms)),
      max_delay_ms_(base_delay_ms <= 0 ? 0 : std::max(base_delay_ms, max_delay_ms)),
      current_delay_ms_(std::max(0, base_delay_ms)) {}

void AdaptiveThrottle::before_request() const {
    if (current_delay_ms_ <= 0) return;
    int wait = current_delay_ms_ + jitter_ms(std::min(250, current_delay_ms_ / 4 + 1));
    std::this_thread::sleep_for(std::chrono::milliseconds(wait));
}

bool AdaptiveThrottle::record_response(const HttpResponse& resp) {
    if (resp.ok()) {
        consecutive_failures_ = 0;
        ++consecutive_ok_;
        if (resp.ratelimit_remaining >= 0 && resp.ratelimit_remaining <= 2 && max_delay_ms_ > 0) {
            int boost = (resp.ratelimit_reset_sec > 0 && resp.ratelimit_reset_sec <= 10)
                            ? resp.ratelimit_reset_sec * 1000
                            : std::max(current_delay_ms_ * 2, 1500);
            current_delay_ms_ = std::min(max_delay_ms_, boost);
        } else if (consecutive_ok_ >= 3 && current_delay_ms_ > base_delay_ms_) {
            current_delay_ms_ = std::max(base_delay_ms_, (current_delay_ms_ * 85) / 100);
            consecutive_ok_ = 0;
        }
        return false;
    }

    bool rate_limited =
        resp.status_code == 429 ||
        resp.status_code == 503 ||
        resp.status_code == 504 ||
        (resp.status_code == 422 && resp.body.find("Timeout") != std::string::npos);

    if (rate_limited) {
        consecutive_ok_ = 0;
        ++consecutive_failures_;
        if (max_delay_ms_ > 0) {
            int doubled = std::max(current_delay_ms_ * 2, 1500);
            current_delay_ms_ = std::min(max_delay_ms_, doubled);
        }
    }
    return rate_limited;
}

void AdaptiveThrottle::wait_backoff(const HttpResponse& resp) const {
    if (max_delay_ms_ <= 0) return;
    int wait_ms = current_delay_ms_;
    if (resp.retry_after_sec > 0) {
        wait_ms = std::max(wait_ms, std::min(resp.retry_after_sec, 15) * 1000);
    }
    wait_ms = std::min(15000, wait_ms + jitter_ms(500));
    if (wait_ms > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(wait_ms));
    }
}

WinHttpClient::WinHttpClient(std::string user_agent, int timeout_ms, int max_retries)
    : user_agent_(std::move(user_agent)),
      timeout_ms_(timeout_ms),
      max_retries_(max_retries) {}

#ifdef _WIN32
namespace {

std::wstring to_wide(std::string_view utf8) {
    if (utf8.empty()) return {};
    int needed = MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(
        CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), wide.data(), needed);
    return wide;
}

std::string format_win32_error(DWORD err, std::string_view prefix) {
    char buf[128];
    std::snprintf(buf, sizeof(buf), "%.*s (WinHTTP error %lu)",
                  static_cast<int>(prefix.size()), prefix.data(),
                  static_cast<unsigned long>(err));
    return std::string(buf);
}

struct HandleGuard {
    HINTERNET h = nullptr;
    ~HandleGuard() {
        if (h) WinHttpCloseHandle(h);
    }
    HandleGuard() = default;
    explicit HandleGuard(HINTERNET handle) : h(handle) {}
    HandleGuard(const HandleGuard&) = delete;
    HandleGuard& operator=(const HandleGuard&) = delete;
};

}  // namespace

HttpResponse WinHttpClient::request_once(
    std::string_view method,
    std::string_view url,
    std::string_view body,
    const std::map<std::string, std::string>& headers,
    int& retry_after_sec) {
    HttpResponse resp;
    retry_after_sec = 0;

    std::wstring wurl = to_wide(url);
    if (wurl.empty()) {
        resp.error = "Invalid or empty URL";
        return resp;
    }

    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    uc.dwSchemeLength = static_cast<DWORD>(-1);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);

    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        resp.error = format_win32_error(GetLastError(), "WinHttpCrackUrl failed");
        return resp;
    }

    std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring path_and_query;
    if (uc.dwUrlPathLength > 0) {
        path_and_query.append(uc.lpszUrlPath, uc.dwUrlPathLength);
    } else {
        path_and_query = L"/";
    }
    if (uc.dwExtraInfoLength > 0) {
        path_and_query.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    }

    std::wstring wagent = to_wide(user_agent_);
    HandleGuard session(WinHttpOpen(
        wagent.c_str(),
        WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0));
    if (!session.h) {
        session.h = WinHttpOpen(
            wagent.c_str(),
            WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
            WINHTTP_NO_PROXY_NAME,
            WINHTTP_NO_PROXY_BYPASS,
            0);
    }
    if (!session.h) {
        resp.error = format_win32_error(GetLastError(), "WinHttpOpen failed");
        return resp;
    }

    WinHttpSetTimeouts(session.h, timeout_ms_, timeout_ms_, timeout_ms_, timeout_ms_);

#ifdef WINHTTP_OPTION_DECOMPRESSION
    DWORD decomp = WINHTTP_DECOMPRESSION_FLAG_ALL;
    WinHttpSetOption(session.h, WINHTTP_OPTION_DECOMPRESSION, &decomp, sizeof(decomp));
#endif

    HandleGuard connect(WinHttpConnect(session.h, host.c_str(), uc.nPort, 0));
    if (!connect.h) {
        resp.error = format_win32_error(GetLastError(), "WinHttpConnect failed");
        return resp;
    }

    std::wstring wmethod = to_wide(method);
    DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HandleGuard request(WinHttpOpenRequest(
        connect.h, wmethod.c_str(), path_and_query.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!request.h) {
        resp.error = format_win32_error(GetLastError(), "WinHttpOpenRequest failed");
        return resp;
    }

    std::wstring header_block = L"Accept: application/json, text/html;q=0.9, */*;q=0.8\r\n";
    header_block += L"Accept-Language: en-US,en;q=0.9\r\n";
    if (!body.empty() && headers.find("Content-Type") == headers.end()) {
        header_block += L"Content-Type: application/x-www-form-urlencoded\r\n";
    }
    for (const auto& [k, v] : headers) {
        header_block += to_wide(k);
        header_block += L": ";
        header_block += to_wide(v);
        header_block += L"\r\n";
    }

    LPVOID body_ptr = body.empty() ? WINHTTP_NO_REQUEST_DATA : const_cast<char*>(body.data());
    DWORD body_len = static_cast<DWORD>(body.size());

    if (!WinHttpSendRequest(
            request.h,
            header_block.c_str(),
            static_cast<DWORD>(header_block.size()),
            body_ptr,
            body_len,
            body_len,
            0)) {
        resp.error = format_win32_error(GetLastError(), "WinHttpSendRequest failed");
        return resp;
    }

    if (!WinHttpReceiveResponse(request.h, nullptr)) {
        resp.error = format_win32_error(GetLastError(), "WinHttpReceiveResponse failed");
        return resp;
    }

    DWORD status = 0;
    DWORD status_size = sizeof(status);
    if (WinHttpQueryHeaders(
            request.h,
            WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX,
            &status,
            &status_size,
            WINHTTP_NO_HEADER_INDEX)) {
        resp.status_code = static_cast<int>(status);
    }

    if (resp.status_code == 429 || resp.status_code == 503) {
        wchar_t retry_buf[32]{};
        DWORD retry_size = sizeof(retry_buf);
        if (WinHttpQueryHeaders(
                request.h,
                WINHTTP_QUERY_RETRY_AFTER,
                WINHTTP_HEADER_NAME_BY_INDEX,
                retry_buf,
                &retry_size,
                WINHTTP_NO_HEADER_INDEX)) {
            retry_after_sec = static_cast<int>(_wtoi(retry_buf));
            resp.retry_after_sec = retry_after_sec;
        }
    }

    auto query_custom_int = [&](const wchar_t* header_name) -> int {
        wchar_t buf[32]{};
        DWORD sz = sizeof(buf);
        if (WinHttpQueryHeaders(
                request.h,
                WINHTTP_QUERY_CUSTOM,
                header_name,
                buf,
                &sz,
                WINHTTP_NO_HEADER_INDEX)) {
            return static_cast<int>(_wtoi(buf));
        }
        return -1;
    };
    resp.ratelimit_remaining = query_custom_int(L"X-RateLimit-Remaining");
    resp.ratelimit_reset_sec = query_custom_int(L"X-RateLimit-Reset");

    DWORD available = 0;
    while (WinHttpQueryDataAvailable(request.h, &available) && available > 0) {
        std::string chunk(available, '\0');
        DWORD downloaded = 0;
        if (!WinHttpReadData(request.h, chunk.data(), available, &downloaded)) {
            resp.error = format_win32_error(GetLastError(), "WinHttpReadData failed");
            return resp;
        }
        chunk.resize(downloaded);
        resp.body.append(chunk);
    }

    return resp;
}

HttpResponse WinHttpClient::get(
    std::string_view url,
    const std::map<std::string, std::string>& headers) {
    HttpResponse resp;
    for (int attempt = 0; attempt <= max_retries_; ++attempt) {
        int retry_after = 0;
        resp = request_once("GET", url, "", headers, retry_after);
        if (is_permanent_rate_limit(resp)) {
            break;
        }
        bool transient = !resp.error.empty() || resp.status_code == 429 ||
                         (resp.status_code >= 500 && resp.status_code < 600);
        if (!transient || attempt == max_retries_) {
            break;
        }
        int delay_ms = (retry_after > 0 && retry_after <= 20)
                           ? retry_after * 1000
                           : (1000 * (1 << attempt) + jitter_ms(400));
        std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    }
    return resp;
}

HttpResponse WinHttpClient::post_form(
    std::string_view url,
    std::string_view form_body,
    const std::map<std::string, std::string>& headers) {
    int retry_after = 0;
    return request_once("POST", url, form_body, headers, retry_after);
}

#else

HttpResponse WinHttpClient::request_once(
    std::string_view,
    std::string_view,
    std::string_view,
    const std::map<std::string, std::string>&,
    int&) {
    return HttpResponse{0, "", "WinHTTP is only available on Windows"};
}

HttpResponse WinHttpClient::get(
    std::string_view url,
    const std::map<std::string, std::string>& headers) {
    int retry_after = 0;
    return request_once("GET", url, "", headers, retry_after);
}

HttpResponse WinHttpClient::post_form(
    std::string_view url,
    std::string_view form_body,
    const std::map<std::string, std::string>& headers) {
    int retry_after = 0;
    return request_once("POST", url, form_body, headers, retry_after);
}

#endif

}  // namespace link_scraper
