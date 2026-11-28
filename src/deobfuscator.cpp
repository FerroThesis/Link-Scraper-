#include "link_scraper/deobfuscator.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <regex>
#include <set>
#include <unordered_map>

namespace link_scraper {

namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool is_printable_ascii_or_utf8(std::string_view s) {
    if (s.empty()) return false;
    std::size_t printable = 0;
    for (unsigned char c : s) {
        if (c == '\n' || c == '\r' || c == '\t' || (c >= 0x20 && c <= 0x7E)) {
            ++printable;
        } else if (c < 0x20) {
            return false;
        }
    }
    return printable >= s.size() / 2;
}

// Strips invisible zero-width characters and maps common fullwidth / Cyrillic homoglyphs.
std::string strip_invisible_and_homoglyphs(std::string_view input) {
    static const std::unordered_map<std::uint32_t, char> kHomoglyphs = {
        // Cyrillic lookalikes
        {0x0410, 'A'}, {0x0430, 'a'},
        {0x0412, 'B'}, {0x0432, 'b'},
        {0x0421, 'C'}, {0x0441, 'c'},
        {0x0415, 'E'}, {0x0435, 'e'},
        {0x041D, 'H'}, {0x043D, 'h'},
        {0x0406, 'I'}, {0x0456, 'i'},
        {0x0408, 'J'}, {0x0458, 'j'},
        {0x041A, 'K'}, {0x043A, 'k'},
        {0x041C, 'M'}, {0x043C, 'm'},
        {0x041E, 'O'}, {0x043E, 'o'},
        {0x0420, 'P'}, {0x0440, 'p'},
        {0x0422, 'T'}, {0x0442, 't'},
        {0x0425, 'X'}, {0x0445, 'x'},
        {0x0423, 'Y'}, {0x0443, 'y'},
        // Punctuation variants
        {0x2024, '.'}, {0xFF0E, '.'}, {0x3002, '.'}, {0x00B7, '.'}, {0x2022, '.'},
        {0x2044, '/'}, {0x2215, '/'}, {0xFF0F, '/'},
        {0xFF0B, '+'}, {0x2795, '+'},
        {0x2010, '-'}, {0x2011, '-'}, {0x2013, '-'}, {0x2014, '-'}, {0x2212, '-'},
        {0xFF3F, '_'}
    };

    std::string out;
    out.reserve(input.size());

    std::size_t i = 0;
    while (i < input.size()) {
        unsigned char b0 = static_cast<unsigned char>(input[i]);
        std::uint32_t cp = 0;
        std::size_t len = 1;

        if (b0 < 0x80) {
            cp = b0;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < input.size()) {
            cp = ((b0 & 0x1F) << 6) | (static_cast<unsigned char>(input[i + 1]) & 0x3F);
            len = 2;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < input.size()) {
            cp = ((b0 & 0x0F) << 12) |
                 ((static_cast<unsigned char>(input[i + 1]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(input[i + 2]) & 0x3F);
            len = 3;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < input.size()) {
            cp = ((b0 & 0x07) << 18) |
                 ((static_cast<unsigned char>(input[i + 1]) & 0x3F) << 12) |
                 ((static_cast<unsigned char>(input[i + 2]) & 0x3F) << 6) |
                 (static_cast<unsigned char>(input[i + 3]) & 0x3F);
            len = 4;
        } else {
            out.push_back(input[i]);
            ++i;
            continue;
        }

        // Invisible / zero-width codepoints
        if (cp == 0x00AD || cp == 0x034F || cp == 0x061C ||
            (cp >= 0x200B && cp <= 0x200F) ||
            (cp >= 0x202A && cp <= 0x202E) ||
            (cp >= 0x2060 && cp <= 0x206F) ||
            cp == 0xFEFF) {
            i += len;
            continue;
        }

        // Fullwidth ASCII letters/digits/symbols (FF01..FF5E -> 21..7E)
        if (cp >= 0xFF01 && cp <= 0xFF5E) {
            out.push_back(static_cast<char>(cp - 0xFEE0));
            i += len;
            continue;
        }

        auto it = kHomoglyphs.find(cp);
        if (it != kHomoglyphs.end()) {
            out.push_back(it->second);
            i += len;
            continue;
        }

        out.append(input.substr(i, len));
        i += len;
    }

    return out;
}

std::string decode_html_entities(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '&') {
            auto semi = input.find(';', i + 1);
            if (semi != std::string_view::npos && semi - i <= 10) {
                std::string_view ent = input.substr(i + 1, semi - i - 1);
                std::string low = to_lower_ascii(ent);
                if (low == "amp") { out.push_back('&'); i = semi; continue; }
                if (low == "lt") { out.push_back('<'); i = semi; continue; }
                if (low == "gt") { out.push_back('>'); i = semi; continue; }
                if (low == "quot") { out.push_back('"'); i = semi; continue; }
                if (low == "apos") { out.push_back('\''); i = semi; continue; }
                if (low == "period") { out.push_back('.'); i = semi; continue; }
                if (low == "sol") { out.push_back('/'); i = semi; continue; }
                if (low == "plus") { out.push_back('+'); i = semi; continue; }
                if (low.size() >= 2 && low[0] == '#') {
                    int base = (low[1] == 'x') ? 16 : 10;
                    std::size_t start = (base == 16) ? 2 : 1;
                    char* end_p = nullptr;
                    long code = std::strtol(low.c_str() + start, &end_p, base);
                    if (end_p == low.c_str() + low.size() && code >= 32 && code <= 126) {
                        out.push_back(static_cast<char>(code));
                        i = semi;
                        continue;
                    }
                }
            }
        }
        out.push_back(input[i]);
    }
    return out;
}

std::string decode_percent_escapes(std::string_view input) {
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '%' && i + 2 < input.size()) {
            int hi = hex_val(input[i + 1]);
            int lo = hex_val(input[i + 2]);
            if (hi >= 0 && lo >= 0) {
                char decoded = static_cast<char>((hi << 4) | lo);
                if (decoded >= 0x20 && decoded <= 0x7E) {
                    out.push_back(decoded);
                    i += 2;
                    continue;
                }
            }
        }
        out.push_back(input[i]);
    }
    return out;
}

std::string unescape_markdown_punct(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '\\' && i + 1 < input.size()) {
            char next = input[i + 1];
            if (next == '.' || next == '_' || next == '+' || next == '-' ||
                next == '/' || next == ':' || next == '*' || next == '[' ||
                next == ']' || next == '(' || next == ')' || next == '~') {
                out.push_back(next);
                ++i;
                continue;
            }
        }
        out.push_back(input[i]);
    }
    return out;
}

std::string trim_trailing_punct(std::string s) {
    while (!s.empty()) {
        char c = s.back();
        if (c == '.' || c == ',' || c == ')' || c == ']' || c == '}' ||
            c == '>' || c == '!' || c == '?' || c == '"' || c == '\'' ||
            c == ';' || c == ':' || c == '*' || c == '`') {
            s.pop_back();
        } else {
            break;
        }
    }
    return s;
}

bool is_valid_tg_username(std::string_view u) {
    if (u.size() < 3 || u.size() > 32) return false;
    for (unsigned char c : u) {
        if (!std::isalnum(c) && c != '_') return false;
    }
    return true;
}

bool is_valid_invite_hash(std::string_view h) {
    if (h.size() < 8 || h.size() > 48) return false;
    for (unsigned char c : h) {
        if (!std::isalnum(c) && c != '_' && c != '-') return false;
    }
    return true;
}

bool has_telegram_context(std::string_view text) {
    std::string low = to_lower_ascii(text);
    return low.find("telegram") != std::string::npos ||
           low.find("t.me") != std::string::npos ||
           low.find("joinchat") != std::string::npos ||
           std::regex_search(low, std::regex(R"(\btg\b)")) ||
           std::regex_search(low, std::regex(R"(\btele\b)"));
}

void push_unique_candidate(
    std::vector<ExtractedLink>& out,
    std::set<std::string>& seen,
    ExtractedLink link) {
    if (link.canonical_url.empty() || link.dedup_key.empty()) return;
    if (seen.insert(link.dedup_key).second) {
        out.push_back(std::move(link));
    }
}

void extract_from_normalized(
    std::string_view text,
    std::string_view method,
    std::vector<ExtractedLink>& out,
    std::set<std::string>& seen) {
    std::string s(text);

    // 1. Standard / deobfuscated t.me, telegram.me, telegram.dog URLs
    // Captures path and optional query string, requiring non-alphanumeric boundary before domain/scheme
    static const std::regex kTgUrlRegex(
        R"((?:^|[^A-Za-z0-9_])((?:https?://)?(?:www\.)?(?:t\.me|telegram\.me|telegram\.dog)/([^\s<>"'\]\)]+)))",
        std::regex::icase);

    for (std::sregex_iterator it(s.begin(), s.end(), kTgUrlRegex), end; it != end; ++it) {
        std::string raw = (*it)[1].str();
        std::string tail = trim_trailing_punct((*it)[2].str());

        bool has_start = false;
        std::string lower_tail = to_lower_ascii(tail);
        if (lower_tail.find("?start") != std::string::npos ||
            lower_tail.find("&start") != std::string::npos) {
            has_start = true;
        }

        auto qpos = tail.find('?');
        std::string path = (qpos == std::string::npos) ? tail : tail.substr(0, qpos);
        while (!path.empty() && path.back() == '/') path.pop_back();
        if (path.empty()) continue;

        ExtractedLink link;
        link.raw_match = raw;
        link.method = std::string(method);
        link.has_bot_start_param = has_start;

        if (path[0] == '+') {
            std::string hash = path.substr(1);
            if (!is_valid_invite_hash(hash)) continue;
            link.kind = TelegramLinkKind::PrivateInvite;
            link.identifier = hash;
            link.canonical_url = "https://t.me/+" + hash;
            link.dedup_key = "invite:+" + hash;
        } else {
            auto slash1 = path.find('/');
            std::string seg1 = (slash1 == std::string::npos) ? path : path.substr(0, slash1);
            std::string rest = (slash1 == std::string::npos) ? "" : path.substr(slash1 + 1);
            std::string seg1_low = to_lower_ascii(seg1);

            if (seg1_low == "joinchat") {
                auto slash2 = rest.find('/');
                std::string hash = (slash2 == std::string::npos) ? rest : rest.substr(0, slash2);
                if (!is_valid_invite_hash(hash)) continue;
                link.kind = TelegramLinkKind::LegacyInvite;
                link.identifier = hash;
                link.canonical_url = "https://t.me/joinchat/" + hash;
                link.dedup_key = "joinchat:" + hash;
            } else if (seg1_low == "s") {
                link.is_channel_preview_url = true;
                link.kind = TelegramLinkKind::PublicHandle;
                link.identifier = rest;
                link.canonical_url = "https://t.me/s/" + rest;
                link.dedup_key = "channel_preview:" + to_lower_ascii(rest);
            } else if (seg1_low == "c") {
                link.is_message_link = true;
                link.kind = TelegramLinkKind::PublicHandle;
                link.identifier = rest;
                link.canonical_url = "https://t.me/c/" + rest;
                link.dedup_key = "private_msg:" + rest;
            } else {
                if (!is_valid_tg_username(seg1)) continue;
                if (!rest.empty()) {
                    // Check if rest is a message ID (digits) -> specific post link
                    bool all_digits = std::all_of(rest.begin(), rest.end(), [](unsigned char c) {
                        return std::isdigit(c) != 0;
                    });
                    if (all_digits) {
                        link.is_message_link = true;
                    }
                }
                link.kind = TelegramLinkKind::PublicHandle;
                link.identifier = seg1;
                link.canonical_url = "https://t.me/" + seg1;
                link.dedup_key = "handle:" + to_lower_ascii(seg1);
            }
        }
        push_unique_candidate(out, seen, std::move(link));
    }

    // 2. tg://join?invite=... and tg://resolve?domain=...
    static const std::regex kTgJoinRegex(
        R"(tg://join\?invite=([A-Za-z0-9_-]{8,48}))",
        std::regex::icase);
    for (std::sregex_iterator it(s.begin(), s.end(), kTgJoinRegex), end; it != end; ++it) {
        std::string hash = (*it)[1].str();
        ExtractedLink link;
        link.kind = TelegramLinkKind::PrivateInvite;
        link.identifier = hash;
        link.canonical_url = "https://t.me/+" + hash;
        link.dedup_key = "invite:+" + hash;
        link.raw_match = (*it)[0].str();
        link.method = std::string(method) + "+tg-scheme";
        push_unique_candidate(out, seen, std::move(link));
    }

    static const std::regex kTgResolveRegex(
        R"(tg://resolve\?domain=([A-Za-z0-9_]{3,32})([^\s<>"'\]\)]*))",
        std::regex::icase);
    for (std::sregex_iterator it(s.begin(), s.end(), kTgResolveRegex), end; it != end; ++it) {
        std::string user = (*it)[1].str();
        std::string extra = to_lower_ascii((*it)[2].str());
        ExtractedLink link;
        link.kind = TelegramLinkKind::PublicHandle;
        link.identifier = user;
        link.canonical_url = "https://t.me/" + user;
        link.dedup_key = "handle:" + to_lower_ascii(user);
        link.raw_match = (*it)[0].str();
        link.method = std::string(method) + "+tg-scheme";
        link.has_bot_start_param = (extra.find("start=") != std::string::npos);
        push_unique_candidate(out, seen, std::move(link));
    }

    // 3. Standalone joinchat/<hash> even if t.me/ was stripped
    static const std::regex kJoinchatRegex(
        R"(\bjoinchat/([A-Za-z0-9_-]{10,48}))",
        std::regex::icase);
    for (std::sregex_iterator it(s.begin(), s.end(), kJoinchatRegex), end; it != end; ++it) {
        std::string hash = (*it)[1].str();
        ExtractedLink link;
        link.kind = TelegramLinkKind::LegacyInvite;
        link.identifier = hash;
        link.canonical_url = "https://t.me/joinchat/" + hash;
        link.dedup_key = "joinchat:" + hash;
        link.raw_match = (*it)[0].str();
        link.method = std::string(method) + "+partial-joinchat";
        push_unique_candidate(out, seen, std::move(link));
    }

    // 4. Contextual invite hashes (+AbCdEfGhIjK...) or @handles when Telegram context is present
    if (has_telegram_context(s)) {
        static const std::regex kContextInviteRegex(
            R"((?:^|[\s(>:"'])\+([A-Za-z0-9_-]{14,32})(?=$|[\s)<.,!?"']))");
        for (std::sregex_iterator it(s.begin(), s.end(), kContextInviteRegex), end; it != end; ++it) {
            std::string hash = (*it)[1].str();
            ExtractedLink link;
            link.kind = TelegramLinkKind::PrivateInvite;
            link.identifier = hash;
            link.canonical_url = "https://t.me/+" + hash;
            link.dedup_key = "invite:+" + hash;
            link.raw_match = "+" + hash;
            link.method = std::string(method) + "+contextual-invite";
            push_unique_candidate(out, seen, std::move(link));
        }

        static const std::regex kContextHandleRegex(
            R"((?:^|[\s(>:"'])@([A-Za-z][A-Za-z0-9_]{3,31})(?=$|[\s)<.,!?"']))");
        for (std::sregex_iterator it(s.begin(), s.end(), kContextHandleRegex), end; it != end; ++it) {
            std::string user = (*it)[1].str();
            ExtractedLink link;
            link.kind = TelegramLinkKind::PublicHandle;
            link.identifier = user;
            link.canonical_url = "https://t.me/" + user;
            link.dedup_key = "handle:" + to_lower_ascii(user);
            link.raw_match = "@" + user;
            link.method = std::string(method) + "+contextual-handle";
            push_unique_candidate(out, seen, std::move(link));
        }
    }
}

void extract_encoded_payloads(
    std::string_view text,
    const LinkDeobfuscator& self,
    std::vector<ExtractedLink>& out,
    std::set<std::string>& seen,
    int depth) {
    if (depth > 2) return;

    std::string s(text);

    // Base64 candidate tokens (standard + URL-safe)
    static const std::regex kBase64Token(R"([A-Za-z0-9+/_-]{12,}={0,2})");
    for (std::sregex_iterator it(s.begin(), s.end(), kBase64Token), end; it != end; ++it) {
        std::string tok = (*it)[0].str();
        std::string decoded = self.try_decode_base64(tok);
        if (!decoded.empty() && is_printable_ascii_or_utf8(decoded)) {
            std::string norm = LinkDeobfuscator::normalize_obfuscated_text(decoded);
            std::size_t before = out.size();
            extract_from_normalized(norm, "base64", out, seen);
            if (out.size() == before && depth < 2) {
                extract_encoded_payloads(decoded, self, out, seen, depth + 1);
            }
        }
    }

    // Hex-encoded URLs (continuous hex >= 18 chars or space-separated hex bytes)
    static const std::regex kHexToken(R"((?:\\x)?[0-9a-fA-F]{18,}|(?:[0-9a-fA-F]{2}\s+){8,}[0-9a-fA-F]{2})");
    for (std::sregex_iterator it(s.begin(), s.end(), kHexToken), end; it != end; ++it) {
        std::string decoded = self.try_decode_hex((*it)[0].str());
        if (!decoded.empty() && is_printable_ascii_or_utf8(decoded)) {
            std::string norm = LinkDeobfuscator::normalize_obfuscated_text(decoded);
            extract_from_normalized(norm, "hex", out, seen);
        }
    }

    // ROT13 check: only look for clear Telegram domain/scheme signatures after ROT13
    std::string r13 = LinkDeobfuscator::rot13(s);
    std::string r13_norm = LinkDeobfuscator::normalize_obfuscated_text(r13);
    std::string r13_low = to_lower_ascii(r13_norm);
    if (r13_low.find("t.me/") != std::string::npos ||
        r13_low.find("telegram.me/") != std::string::npos ||
        r13_low.find("telegram.dog/") != std::string::npos ||
        r13_low.find("tg://") != std::string::npos) {
        extract_from_normalized(r13_norm, "rot13", out, seen);
    }

    // Reversed-string check (line/token level)
    std::string rev(s.rbegin(), s.rend());
    std::string rev_norm = LinkDeobfuscator::normalize_obfuscated_text(rev);
    std::string rev_low = to_lower_ascii(rev_norm);
    if (rev_low.find("t.me/") != std::string::npos ||
        rev_low.find("telegram.me/") != std::string::npos ||
        rev_low.find("telegram.dog/") != std::string::npos) {
        extract_from_normalized(rev_norm, "reversed", out, seen);
    }
}

}  // namespace

std::string LinkDeobfuscator::normalize_obfuscated_text(std::string_view text) {
    std::string s = strip_invisible_and_homoglyphs(text);
    s = decode_html_entities(s);
    s = unescape_markdown_punct(s);
    s = decode_percent_escapes(s);

    // Fix obfuscated HTTP schemes: hxxp(s), h**p(s), ht*p(s), http[s]
    s = std::regex_replace(s, std::regex(R"(\bh(?:xx|\*\*|t\*|tt)p(s?)\s*(?:\[:\]|:)\s*/\s*/)", std::regex::icase), "http$1://");
    s = std::regex_replace(s, std::regex(R"(\bhttps?\[\s*:\s*\]//)", std::regex::icase), "https://");

    // Replace obfuscated dot tokens: [dot], (dot), {dot}, <dot>, [.], (.), {.}, " dot "
    s = std::regex_replace(s, std::regex(R"(\s*[\[\(\{<]\s*(?:dot|\.)\s*[\]\)\}>]\s*)", std::regex::icase), ".");
    s = std::regex_replace(s, std::regex(R"(\s+\bdot\b\s+)", std::regex::icase), ".");

    // Replace obfuscated slash tokens: [slash], (slash), [/], (/), " slash "
    s = std::regex_replace(s, std::regex(R"(\s*[\[\(\{<]\s*(?:slash|/)\s*[\]\)\}>]\s*)", std::regex::icase), "/");
    s = std::regex_replace(s, std::regex(R"(\s+\bslash\b\s+)", std::regex::icase), "/");

    // Replace obfuscated plus tokens: [plus], (plus), [+]
    s = std::regex_replace(s, std::regex(R"(\s*[\[\(\{]\s*(?:plus|\+)\s*[\]\)\}])", std::regex::icase), "+");

    // Collapse spaced "t . m e" / "t * m e" / "t _ m e" / "t - m e" / "t e l e g r a m . m e"
    // Only replace * _ - between t and me when followed by / or space+/
    s = std::regex_replace(
        s,
        std::regex(R"(\bt\s*(?:[.*_-]|\s+)\s*m\s*e(?=\s*/))", std::regex::icase),
        "t.me");
    s = std::regex_replace(
        s,
        std::regex(R"(\bt\s*e\s*l\s*e\s*g\s*r\s*a\s*m\s*[.*_-]\s*(m\s*e|d\s*o\s*g)(?=\s*/))", std::regex::icase),
        "telegram.$1");
    s = std::regex_replace(s, std::regex(R"(\btelegram\.m\s+e\b)", std::regex::icase), "telegram.me");
    s = std::regex_replace(s, std::regex(R"(\btelegram\.d\s+o\s+g\b)", std::regex::icase), "telegram.dog");

    // Collapse spaces around '.' and '/' inside Telegram URLs:
    // e.g. "t.me / +AbCdEf" -> "t.me/+AbCdEf", "t.me / joinchat / AbCd" -> "t.me/joinchat/AbCd"
    s = std::regex_replace(
        s,
        std::regex(R"(\b(t\.me|telegram\.me|telegram\.dog)\s*/\s*)", std::regex::icase),
        "$1/");
    s = std::regex_replace(
        s,
        std::regex(R"(\b(t\.me|telegram\.me|telegram\.dog)/joinchat\s*/\s*)", std::regex::icase),
        "$1/joinchat/");
    s = std::regex_replace(
        s,
        std::regex(R"(\b(t\.me|telegram\.me|telegram\.dog)/\+\s+)", std::regex::icase),
        "$1/+");

    return s;
}

std::string LinkDeobfuscator::try_decode_base64(std::string_view token) {
    if (token.size() < 8) return {};
    static constexpr std::array<int, 256> kDecTable = [] {
        std::array<int, 256> t{};
        t.fill(-1);
        for (int i = 0; i < 26; ++i) {
            t[static_cast<std::size_t>('A' + i)] = i;
            t[static_cast<std::size_t>('a' + i)] = i + 26;
        }
        for (int i = 0; i < 10; ++i) {
            t[static_cast<std::size_t>('0' + i)] = i + 52;
        }
        t[static_cast<std::size_t>('+')] = 62;
        t[static_cast<std::size_t>('-')] = 62;
        t[static_cast<std::size_t>('/')] = 63;
        t[static_cast<std::size_t>('_')] = 63;
        return t;
    }();

    std::string out;
    out.reserve((token.size() * 3) / 4);
    std::uint32_t buf = 0;
    int bits = 0;
    for (unsigned char c : token) {
        if (c == '=') break;
        int val = kDecTable[c];
        if (val < 0) return {};
        buf = (buf << 6) | static_cast<std::uint32_t>(val);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<char>((buf >> bits) & 0xFF));
        }
    }
    return out;
}

std::string LinkDeobfuscator::try_decode_hex(std::string_view token) {
    auto hex_val = [](unsigned char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };

    std::string clean;
    clean.reserve(token.size());
    for (std::size_t i = 0; i < token.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(token[i]);
        if (std::isspace(c)) continue;
        if ((c == '\\' || c == '0') && i + 1 < token.size() &&
            (token[i + 1] == 'x' || token[i + 1] == 'X')) {
            ++i;
            continue;
        }
        if (hex_val(c) < 0) return {};
        clean.push_back(static_cast<char>(c));
    }
    if (clean.size() < 12 || (clean.size() % 2) != 0) return {};

    std::string out;
    out.reserve(clean.size() / 2);
    for (std::size_t i = 0; i < clean.size(); i += 2) {
        int hi = hex_val(static_cast<unsigned char>(clean[i]));
        int lo = hex_val(static_cast<unsigned char>(clean[i + 1]));
        out.push_back(static_cast<char>((hi << 4) | lo));
    }
    return out;
}

std::string LinkDeobfuscator::rot13(std::string_view text) {
    std::string out(text);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>('a' + (c - 'a' + 13) % 26);
        } else if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>('A' + (c - 'A' + 13) % 26);
        }
    }
    return out;
}

std::vector<ExtractedLink> LinkDeobfuscator::extract(std::string_view text) const {
    std::vector<ExtractedLink> results;
    std::set<std::string> seen;

    if (text.empty()) return results;

    // Pass 1: Direct extraction on raw text (catches clean links with exact method tag)
    extract_from_normalized(text, "direct", results, seen);

    // Pass 2: Normalized / deobfuscated text extraction
    std::string normalized = normalize_obfuscated_text(text);
    extract_from_normalized(normalized, "deobfuscated", results, seen);

    // Pass 3: Encoded payloads (Base64, Hex, ROT13, Reversed)
    extract_encoded_payloads(text, *this, results, seen, 0);
    if (normalized != text) {
        extract_encoded_payloads(normalized, *this, results, seen, 0);
    }

    return results;
}

}  // namespace link_scraper
