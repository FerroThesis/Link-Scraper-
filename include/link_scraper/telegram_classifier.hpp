#pragma once

#include "link_scraper/deobfuscator.hpp"
#include "link_scraper/http_client.hpp"

#include <string>

namespace link_scraper {

enum class TelegramEntityType {
    Group,
    Channel,
    UserOrBot,
    InvalidOrExpired,
    Unknown
};

struct VerificationResult {
    TelegramEntityType type = TelegramEntityType::Unknown;
    std::string title;
    std::string extra;        // e.g. "1,234 members, 18 online"
    std::string description;
    int members = -1;         // -1 if unavailable
    int members_online = -1;  // -1 if unavailable
    bool is_group() const { return type == TelegramEntityType::Group; }
};

class TelegramClassifier {
public:
    // Fast static check before making network calls.
    // Returns false if the link is definitely NOT a group link
    // (e.g. channel preview /s/, message link /c/, bot start link, reserved path).
    static bool passes_static_group_filter(const ExtractedLink& link, bool allow_bot_suffix_for_live_check = true);

    // Parses Telegram's public t.me HTML preview page to classify Group vs Channel vs Bot/User.
    static VerificationResult classify_preview_html(
        std::string_view html,
        TelegramLinkKind link_kind,
        std::string_view identifier);

    // Fetches https://t.me/... using http_client and classifies the target.
    static VerificationResult verify_live(IHttpClient& http, const ExtractedLink& link);
};

std::string to_string(TelegramEntityType type);

}  // namespace link_scraper
