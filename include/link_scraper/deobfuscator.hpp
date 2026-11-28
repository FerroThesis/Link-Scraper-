#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace link_scraper {

enum class TelegramLinkKind {
    PublicHandle,   // https://t.me/<username>
    PrivateInvite,  // https://t.me/+<hash>
    LegacyInvite    // https://t.me/joinchat/<hash>
};

struct ExtractedLink {
    std::string canonical_url;   // e.g. https://t.me/+AbCdEf or https://t.me/mygroup
    std::string dedup_key;       // Normalized key for deduplication
    std::string identifier;      // Username or invite hash
    std::string raw_match;       // Raw or decoded snippet where it was found
    std::string method;          // e.g. "direct", "dot-obfuscation", "base64", "rot13", "hex", "zero-width", etc.
    TelegramLinkKind kind = TelegramLinkKind::PublicHandle;
    bool has_bot_start_param = false;
    bool is_channel_preview_url = false;
    bool is_message_link = false;
};

class LinkDeobfuscator {
public:
    // Extracts and deobfuscates all candidate Telegram links from arbitrary text
    // (Reddit post title, selftext, comment body, URL, etc.).
    std::vector<ExtractedLink> extract(std::string_view text) const;

    // Normalizes obfuscated text (strips zero-width chars, maps homoglyphs,
    // decodes HTML entities, unescapes Reddit markdown, normalizes [dot]/[slash]/spaces).
    static std::string normalize_obfuscated_text(std::string_view text);

    // Attempts Base64 (standard & URL-safe) decode; returns empty string if invalid.
    static std::string try_decode_base64(std::string_view token);

    // Attempts Hex decode (continuous or space-separated); returns empty string if invalid.
    static std::string try_decode_hex(std::string_view token);

    // Applies ROT13 transform to ASCII letters.
    static std::string rot13(std::string_view text);
};

}  // namespace link_scraper
