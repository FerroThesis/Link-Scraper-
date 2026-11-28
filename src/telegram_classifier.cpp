#include "link_scraper/telegram_classifier.hpp"

#include <algorithm>
#include <cctype>
#include <regex>
#include <set>

namespace link_scraper {

namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

std::string strip_html_tags_and_ws(std::string_view s) {
    std::string no_tags;
    no_tags.reserve(s.size());
    bool in_tag = false;
    for (char c : s) {
        if (c == '<') {
            in_tag = true;
        } else if (c == '>') {
            in_tag = false;
            no_tags.push_back(' ');
        } else if (!in_tag) {
            no_tags.push_back(c);
        }
    }
    // Decode common HTML entities and collapse whitespace
    std::string out;
    out.reserve(no_tags.size());
    bool prev_ws = true;
    for (std::size_t i = 0; i < no_tags.size(); ++i) {
        if (no_tags[i] == '&') {
            auto semi = no_tags.find(';', i + 1);
            if (semi != std::string::npos && semi - i <= 8) {
                std::string ent = no_tags.substr(i + 1, semi - i - 1);
                char rep = 0;
                if (ent == "amp") rep = '&';
                else if (ent == "lt") rep = '<';
                else if (ent == "gt") rep = '>';
                else if (ent == "quot") rep = '"';
                else if (ent == "#39" || ent == "apos") rep = '\'';
                else if (ent == "nbsp") rep = ' ';
                if (rep != 0) {
                    if (rep == ' ') {
                        if (!prev_ws) { out.push_back(' '); prev_ws = true; }
                    } else {
                        out.push_back(rep);
                        prev_ws = false;
                    }
                    i = semi;
                    continue;
                }
            }
        }
        unsigned char c = static_cast<unsigned char>(no_tags[i]);
        if (std::isspace(c)) {
            if (!prev_ws) {
                out.push_back(' ');
                prev_ws = true;
            }
        } else {
            out.push_back(static_cast<char>(c));
            prev_ws = false;
        }
    }
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

std::string extract_div_class(std::string_view html, std::string_view class_name) {
    std::string pattern = std::string(R"(<div[^>]*class="[^"]*)") +
                          std::string(class_name) +
                          R"([^"]*"[^>]*>([\s\S]*?)</div>)";
    std::regex re(pattern, std::regex::icase);
    std::cmatch m;
    if (std::regex_search(html.data(), html.data() + html.size(), m, re)) {
        return strip_html_tags_and_ws(m[1].str());
    }
    return {};
}

std::string extract_action_button_text(std::string_view html) {
    static const std::regex kActionRe(
        R"(<a[^>]*class="[^"]*tgme_action_button[^"]*"[^>]*>([\s\S]*?)</a>)",
        std::regex::icase);
    std::cmatch m;
    if (std::regex_search(html.data(), html.data() + html.size(), m, kActionRe)) {
        return strip_html_tags_and_ws(m[1].str());
    }
    return {};
}

bool ends_with_ci(std::string_view s, std::string_view suffix) {
    if (s.size() < suffix.size()) return false;
    return to_lower_ascii(s.substr(s.size() - suffix.size())) == to_lower_ascii(suffix);
}

int parse_grouped_int(std::string_view num_str) {
    std::string digits;
    digits.reserve(num_str.size());
    for (unsigned char c : num_str) {
        if (std::isdigit(c)) {
            digits.push_back(static_cast<char>(c));
        }
    }
    if (digits.empty()) return -1;
    try {
        return std::stoi(digits);
    } catch (...) {
        return -1;
    }
}

void parse_member_counts(std::string_view extra, int& members, int& members_online) {
    members = -1;
    members_online = -1;
    if (extra.empty()) return;

    std::string s(extra);
    static const std::regex kMembersRe(R"((\d[\d\s,\.]*)\s+members?\b)", std::regex::icase);
    static const std::regex kOnlineRe(R"((\d[\d\s,\.]*)\s+online\b)", std::regex::icase);

    std::smatch m;
    if (std::regex_search(s, m, kMembersRe)) {
        members = parse_grouped_int(m[1].str());
    }
    if (std::regex_search(s, m, kOnlineRe)) {
        members_online = parse_grouped_int(m[1].str());
    }
}

}  // namespace

bool TelegramClassifier::passes_static_group_filter(
    const ExtractedLink& link,
    bool allow_bot_suffix_for_live_check) {
    if (link.is_channel_preview_url || link.is_message_link || link.has_bot_start_param) {
        return false;
    }

    if (link.kind == TelegramLinkKind::PublicHandle) {
        static const std::set<std::string> kReservedPaths = {
            "s", "c", "iv", "share", "proxy", "socks", "addstickers", "addemoji",
            "addtheme", "setlanguage", "bg", "boost", "giftcode", "nft", "login",
            "confirm", "contact", "faq", "blog", "apps", "tos", "privacy", "dl",
            "username", "group", "channel", "bot"
        };
        std::string low = to_lower_ascii(link.identifier);
        if (kReservedPaths.count(low) > 0) {
            return false;
        }
        if (!allow_bot_suffix_for_live_check &&
            (ends_with_ci(low, "bot") && low.size() > 3)) {
            return false;
        }
    }

    return true;
}

VerificationResult TelegramClassifier::classify_preview_html(
    std::string_view html,
    TelegramLinkKind link_kind,
    std::string_view identifier) {
    VerificationResult res;
    if (html.empty()) {
        res.type = TelegramEntityType::Unknown;
        return res;
    }

    res.title = extract_div_class(html, "tgme_page_title");
    res.extra = extract_div_class(html, "tgme_page_extra");
    res.description = extract_div_class(html, "tgme_page_description");
    std::string action = extract_action_button_text(html);

    std::string low_html = to_lower_ascii(html);
    std::string low_extra = to_lower_ascii(res.extra);
    std::string low_action = to_lower_ascii(action);

    // Explicit error / expired / non-existent entity markers on t.me
    if (low_html.find("tgme_page_icon_error") != std::string::npos ||
        low_html.find("invite link has expired") != std::string::npos ||
        low_html.find("invite link is invalid") != std::string::npos ||
        low_html.find("this invite link has expired") != std::string::npos) {
        res.type = TelegramEntityType::InvalidOrExpired;
        return res;
    }

    if (res.title.empty() && res.extra.empty()) {
        if (low_html.find("you can contact") != std::string::npos ||
            low_html.find("if you have telegram") != std::string::npos) {
            res.type = TelegramEntityType::InvalidOrExpired;
        } else {
            res.type = TelegramEntityType::Unknown;
        }
        return res;
    }

    // Channel detection ("subscribers" or "Join Channel" / "Preview channel")
    if (low_extra.find("subscriber") != std::string::npos ||
        low_action.find("join channel") != std::string::npos ||
        low_action.find("preview channel") != std::string::npos) {
        res.type = TelegramEntityType::Channel;
        return res;
    }

    // Group detection ("members" / "member" or "Join Group" / "View Group")
    if (low_extra.find("member") != std::string::npos ||
        low_action.find("join group") != std::string::npos ||
        low_action.find("view group") != std::string::npos) {
        res.type = TelegramEntityType::Group;
        parse_member_counts(res.extra, res.members, res.members_online);
        return res;
    }

    // User or Bot detection ("@handle" in extra, or "Send Message" / "Start Bot")
    if ((!res.extra.empty() && res.extra[0] == '@') ||
        low_action.find("send message") != std::string::npos ||
        low_action.find("start bot") != std::string::npos ||
        (link_kind == TelegramLinkKind::PublicHandle && ends_with_ci(identifier, "bot") && identifier.size() > 3)) {
        res.type = TelegramEntityType::UserOrBot;
        return res;
    }

    // Private invites (t.me/+... or t.me/joinchat/...) sometimes render "Join Chat"
    if ((link_kind == TelegramLinkKind::PrivateInvite || link_kind == TelegramLinkKind::LegacyInvite) &&
        !res.title.empty() &&
        (low_action.find("join") != std::string::npos || low_action.find("request") != std::string::npos)) {
        res.type = TelegramEntityType::Group;
        return res;
    }

    res.type = TelegramEntityType::Unknown;
    return res;
}

VerificationResult TelegramClassifier::verify_live(IHttpClient& http, const ExtractedLink& link) {
    HttpResponse resp = http.get(link.canonical_url);
    if (resp.status_code == 404 || resp.status_code == 410) {
        VerificationResult res;
        res.type = TelegramEntityType::InvalidOrExpired;
        return res;
    }
    if (!resp.ok()) {
        VerificationResult res;
        res.type = TelegramEntityType::Unknown;
        return res;
    }
    return classify_preview_html(resp.body, link.kind, link.identifier);
}

std::string to_string(TelegramEntityType type) {
    switch (type) {
        case TelegramEntityType::Group: return "group";
        case TelegramEntityType::Channel: return "channel";
        case TelegramEntityType::UserOrBot: return "user_or_bot";
        case TelegramEntityType::InvalidOrExpired: return "invalid_or_expired";
        case TelegramEntityType::Unknown: return "unknown";
    }
    return "unknown";
}

}  // namespace link_scraper
