#pragma once

#include "link_scraper/deobfuscator.hpp"
#include "link_scraper/http_client.hpp"
#include "link_scraper/json.hpp"
#include "link_scraper/telegram_classifier.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace link_scraper {

using ProgressCallback = std::function<void(int percent, std::string_view stage)>;

struct ScrapeOptions {
    std::string query;
    std::vector<std::string> subreddits;  // Empty = search all of Reddit
    std::string sort = "relevance";       // relevance, top, new, comments
    std::string time_filter = "all";      // hour, day, week, month, year, all
    int max_posts = 20;                   // Max Reddit posts to crawl comment trees for
    int max_pages = 20;                   // Max comment pages (100 comments/page) to scan per subreddit
    int max_subreddits = 6;               // Max matching subreddits to discover in global keyword mode
    int max_results = 25;                 // Max final group links to return
    bool include_posts = false;           // Also paginate posts in subreddit-only archive scans
    bool include_directories = false;     // Also query TelegramGroups/Telegram/TelegramChannels in global search
    bool verify_groups = true;            // Verify via t.me preview page that target is a Group
    bool include_unverified = false;      // When verify_groups=true, keep Unknown targets if true
    int request_delay_ms = 500;           // Polite delay between API requests
    std::string source = "auto";          // "auto" (Arctic Shift, or Reddit OAuth if creds set), "arctic-shift", "reddit", or "pullpush"
    std::string reddit_client_id;         // Optional Reddit OAuth2 app client ID
    std::string reddit_client_secret;     // Optional Reddit OAuth2 app client secret
    std::string reddit_bearer_token;      // Optional pre-acquired Reddit OAuth2 bearer token
    std::int64_t archive_before_ts = 0;   // Optional starting created_utc cursor (paginate older than this)
    std::int64_t archive_after_ts = 0;    // Optional lower created_utc bound (for catching new comments)
    std::unordered_map<std::string, VerificationResult>* shared_verify_cache = nullptr;
    const std::atomic<bool>* stop_flag = nullptr;
    ProgressCallback on_progress;         // Optional progress callback (0..100, stage text)
};

struct GroupLinkResult {
    std::string telegram_url;
    std::string raw_match;
    std::string deobfuscation_method;
    ExtractedLink extracted_link;
    TelegramEntityType entity_type = TelegramEntityType::Unknown;
    std::string group_title;
    std::string group_extra;
    std::string group_description;
    int members = -1;
    int members_online = -1;
    std::string reddit_source_type;       // "post", "post_url", or "comment"
    std::string reddit_subreddit;
    std::string reddit_post_title;
    std::string reddit_permalink;
    std::string reddit_author;
    std::string matched_snippet;
    std::int64_t reddit_score = 0;
    double relevance_score = 0.0;
};

struct ScrapeReport {
    std::string query;
    int posts_scanned = 0;
    int comments_scanned = 0;
    int raw_candidates_found = 0;
    int filtered_non_group = 0;
    std::int64_t next_before_ts = 0;      // Oldest created_utc reached in archive pagination
    std::int64_t newest_created_utc = 0;  // Newest created_utc observed in archive items
    std::vector<std::string> discovered_subreddits;
    std::vector<std::string> candidate_subreddits;  // Subreddits where Telegram links appeared
    std::vector<GroupLinkResult> results;
    std::vector<std::string> warnings;
};

class RedditScraper {
public:
    explicit RedditScraper(IHttpClient& http);

    // Runs a live Reddit search across posts and their comment trees, deobfuscating links
    // and filtering strictly to Telegram group links.
    ScrapeReport search(const ScrapeOptions& options);

    // Scans an already-fetched Reddit JSON payload (Listing or [PostListing, CommentListing] array)
    // using the same deobfuscation, keyword scoring, and group filtering pipeline.
    ScrapeReport scan_json(
        const JsonValue& root,
        const ScrapeOptions& options,
        int progress_base = 0,
        int progress_span = 100,
        const std::vector<std::string>& matched_subreddits = {});

private:
    struct PostContext {
        std::string title;
        std::string subreddit;
        std::string permalink;
    };

    IHttpClient& http_;
    LinkDeobfuscator deobfuscator_;

    void collect_from_listing(
        const JsonValue& listing,
        const std::string& fallback_post_title,
        const std::string& fallback_subreddit,
        const std::string& fallback_permalink,
        std::unordered_map<std::string, PostContext>& post_contexts,
        std::vector<GroupLinkResult>& candidates,
        int& posts_scanned,
        int& comments_scanned,
        std::vector<std::string>& post_permalinks);

    void collect_from_comment(
        const JsonValue& comment_node,
        const std::string& post_title,
        const std::string& subreddit,
        const std::string& post_permalink,
        std::unordered_map<std::string, PostContext>& post_contexts,
        std::vector<GroupLinkResult>& candidates,
        int& comments_scanned);

    void collect_from_flat_data_array(
        const JsonArray& items,
        std::unordered_map<std::string, PostContext>& post_contexts,
        std::vector<GroupLinkResult>& candidates,
        int& posts_scanned,
        int& comments_scanned);

    std::string acquire_oauth_token(
        const ScrapeOptions& options,
        std::vector<std::string>& warnings);
};

}  // namespace link_scraper
