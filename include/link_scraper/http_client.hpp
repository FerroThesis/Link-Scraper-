#pragma once

#include <map>
#include <string>
#include <string_view>

namespace link_scraper {

struct HttpResponse {
    int status_code = 0;
    std::string body;
    std::string error;
    int retry_after_sec = 0;
    int ratelimit_remaining = -1;
    int ratelimit_reset_sec = -1;

    bool ok() const { return error.empty() && status_code >= 200 && status_code < 300; }
};

class AdaptiveThrottle {
public:
    explicit AdaptiveThrottle(int base_delay_ms = 500, int max_delay_ms = 12000);

    // Sleeps for the current adaptive pace before issuing a request.
    void before_request() const;

    // Updates pacing from an HTTP response; returns true if the request hit a rate limit/timeout.
    bool record_response(const HttpResponse& resp);

    // Sleeps with jittered backoff before retrying a rate-limited/timed-out request.
    void wait_backoff(const HttpResponse& resp) const;

    int current_delay_ms() const { return current_delay_ms_; }
    int consecutive_failures() const { return consecutive_failures_; }

private:
    int base_delay_ms_;
    int max_delay_ms_;
    int current_delay_ms_;
    int consecutive_ok_ = 0;
    int consecutive_failures_ = 0;
};

class IHttpClient {
public:
    virtual ~IHttpClient() = default;

    virtual HttpResponse get(
        std::string_view url,
        const std::map<std::string, std::string>& headers = {}) = 0;

    virtual HttpResponse post_form(
        std::string_view url,
        std::string_view form_body,
        const std::map<std::string, std::string>& headers = {}) = 0;
};

class WinHttpClient final : public IHttpClient {
public:
    explicit WinHttpClient(
        std::string user_agent = "windows:link-scraper:v1.0.0 (by /u/FerroThesis)",
        int timeout_ms = 15000,
        int max_retries = 2);

    HttpResponse get(
        std::string_view url,
        const std::map<std::string, std::string>& headers = {}) override;

    HttpResponse post_form(
        std::string_view url,
        std::string_view form_body,
        const std::map<std::string, std::string>& headers = {}) override;

private:
    std::string user_agent_;
    int timeout_ms_;
    int max_retries_;

    HttpResponse request_once(
        std::string_view method,
        std::string_view url,
        std::string_view body,
        const std::map<std::string, std::string>& headers,
        int& retry_after_sec);
};

std::string url_encode(std::string_view value);
std::string base64_encode(std::string_view input);

}  // namespace link_scraper
