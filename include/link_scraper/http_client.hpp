#pragma once

#include <map>
#include <string>
#include <string_view>

namespace link_scraper {

struct HttpResponse {
    int status_code = 0;
    std::string body;
    std::string error;

    bool ok() const { return error.empty() && status_code >= 200 && status_code < 300; }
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
