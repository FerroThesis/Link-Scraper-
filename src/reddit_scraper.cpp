#include "link_scraper/reddit_scraper.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <map>
#include <set>
#include <thread>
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

std::vector<std::string> tokenize_query(std::string_view query) {
    std::vector<std::string> tokens;
    std::string cur;
    for (unsigned char c : query) {
        if (std::isalnum(c) || c == '+' || c == '_') {
            cur.push_back(static_cast<char>(std::tolower(c)));
        } else if (!cur.empty()) {
            if (cur.size() >= 2) {
                tokens.push_back(cur);
            }
            cur.clear();
        }
    }
    if (!cur.empty() && cur.size() >= 2) {
        tokens.push_back(cur);
    }
    if (tokens.empty() && !query.empty()) {
        tokens.push_back(to_lower_ascii(query));
    }
    return tokens;
}

std::string strip_non_alnum_lower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (std::isalnum(c)) {
            out.push_back(static_cast<char>(std::tolower(c)));
        }
    }
    return out;
}

int count_token_hits(std::string_view text, const std::vector<std::string>& tokens) {
    if (text.empty() || tokens.empty()) return 0;
    std::string low = to_lower_ascii(text);
    int hits = 0;
    for (const auto& tok : tokens) {
        if (low.find(tok) != std::string::npos) {
            ++hits;
        }
    }
    if (hits == 0 && tokens.size() == 1 && tokens[0].size() >= 5) {
        std::string compact_text = strip_non_alnum_lower(text);
        std::string compact_tok = strip_non_alnum_lower(tokens[0]);
        if (!compact_tok.empty() && compact_text.find(compact_tok) != std::string::npos) {
            hits = 1;
        }
    }
    return hits;
}

std::string make_snippet(std::string_view text, std::size_t max_len = 180) {
    std::string clean;
    clean.reserve(std::min(text.size(), max_len + 4));
    bool prev_ws = true;
    for (unsigned char c : text) {
        if (std::isspace(c)) {
            if (!prev_ws) {
                clean.push_back(' ');
                prev_ws = true;
            }
        } else {
            clean.push_back(static_cast<char>(c));
            prev_ws = false;
        }
        if (clean.size() >= max_len) {
            clean.append("...");
            break;
        }
    }
    while (!clean.empty() && clean.back() == ' ') clean.pop_back();
    return clean;
}

std::string full_reddit_url(std::string_view permalink) {
    if (permalink.empty()) return {};
    if (permalink.rfind("http://", 0) == 0 || permalink.rfind("https://", 0) == 0) {
        return std::string(permalink);
    }
    std::string out = "https://www.reddit.com";
    if (permalink.front() != '/') out.push_back('/');
    out.append(permalink);
    return out;
}

std::string normalize_t3_key(std::string_view id_or_fullname) {
    if (id_or_fullname.empty()) return {};
    if (id_or_fullname.rfind("t3_", 0) == 0) return std::string(id_or_fullname);
    return "t3_" + std::string(id_or_fullname);
}

}  // namespace

RedditScraper::RedditScraper(IHttpClient& http) : http_(http) {}

void RedditScraper::collect_from_comment(
    const JsonValue& comment_node,
    const std::string& post_title,
    const std::string& subreddit,
    const std::string& post_permalink,
    std::unordered_map<std::string, PostContext>& post_contexts,
    std::vector<GroupLinkResult>& candidates,
    int& comments_scanned) {
    if (!comment_node.is_object()) return;

    const std::string& kind = comment_node.get("kind").as_string();
    if (kind != "t1") return;

    const JsonValue& data = comment_node.get("data");
    if (!data.is_object()) return;

    ++comments_scanned;
    const std::string& body = data.get("body").as_string();
    const std::string& author = data.get("author").as_string();
    const std::string& comment_permalink = data.get("permalink").as_string();
    const std::string& comment_sub = data.get("subreddit").as_string();
    const std::string& link_title = data.get("link_title").as_string();
    const std::string& link_id = data.get("link_id").as_string();
    std::int64_t score = data.get("score").as_int(0);

    std::string effective_sub = comment_sub.empty() ? subreddit : comment_sub;
    std::string effective_title = post_title.empty() ? link_title : post_title;
    std::string effective_permalink = comment_permalink.empty() ? post_permalink : comment_permalink;

    if (!link_id.empty()) {
        auto ctx_it = post_contexts.find(normalize_t3_key(link_id));
        if (ctx_it != post_contexts.end()) {
            if (effective_title.empty()) effective_title = ctx_it->second.title;
            if (effective_sub.empty()) effective_sub = ctx_it->second.subreddit;
            if (effective_permalink.empty()) effective_permalink = ctx_it->second.permalink;
        }
    }

    if (!body.empty() && body != "[deleted]" && body != "[removed]") {
        auto links = deobfuscator_.extract(body);
        for (const auto& link : links) {
            GroupLinkResult r;
            r.telegram_url = link.canonical_url;
            r.raw_match = link.raw_match;
            r.deobfuscation_method = link.method;
            r.extracted_link = link;
            r.reddit_source_type = "comment";
            r.reddit_subreddit = effective_sub;
            r.reddit_post_title = effective_title;
            r.reddit_permalink = full_reddit_url(effective_permalink);
            r.reddit_author = author;
            r.matched_snippet = make_snippet(body);
            r.reddit_score = score;
            candidates.push_back(std::move(r));
        }
    }

    const JsonValue& replies = data.get("replies");
    if (replies.is_object()) {
        std::vector<std::string> unused_permalinks;
        int unused_posts = 0;
        collect_from_listing(
            replies,
            effective_title,
            effective_sub,
            effective_permalink,
            post_contexts,
            candidates,
            unused_posts,
            comments_scanned,
            unused_permalinks);
    }
}

void RedditScraper::collect_from_listing(
    const JsonValue& listing,
    const std::string& fallback_post_title,
    const std::string& fallback_subreddit,
    const std::string& fallback_permalink,
    std::unordered_map<std::string, PostContext>& post_contexts,
    std::vector<GroupLinkResult>& candidates,
    int& posts_scanned,
    int& comments_scanned,
    std::vector<std::string>& post_permalinks) {
    if (!listing.is_object()) return;

    const JsonValue& data = listing.get("data");
    if (data.is_array()) {
        collect_from_flat_data_array(
            data.as_array(), post_contexts, candidates, posts_scanned, comments_scanned);
        return;
    }

    const JsonValue& children = data.get("children");
    if (!children.is_array()) return;

    for (const auto& child : children.as_array()) {
        if (!child.is_object()) continue;
        const std::string& kind = child.get("kind").as_string();
        if (kind == "t1") {
            collect_from_comment(
                child,
                fallback_post_title,
                fallback_subreddit,
                fallback_permalink,
                post_contexts,
                candidates,
                comments_scanned);
        } else if (kind == "t3") {
            ++posts_scanned;
            const JsonValue& pdata = child.get("data");
            const std::string& title = pdata.get("title").as_string();
            const std::string& selftext = pdata.get("selftext").as_string();
            const std::string& post_url = pdata.get("url").as_string();
            const std::string& sub = pdata.get("subreddit").as_string();
            const std::string& permalink = pdata.get("permalink").as_string();
            const std::string& author = pdata.get("author").as_string();
            const std::string& fullname = pdata.get("name").as_string();
            const std::string& post_id = pdata.get("id").as_string();
            std::int64_t score = pdata.get("score").as_int(0);

            std::string key = fullname.empty() ? normalize_t3_key(post_id) : fullname;
            if (!key.empty()) {
                post_contexts[key] = PostContext{title, sub, permalink};
            }

            if (!permalink.empty()) {
                post_permalinks.push_back(permalink);
            }

            auto add_from_text = [&](std::string_view text, std::string_view src_type) {
                if (text.empty()) return;
                auto links = deobfuscator_.extract(text);
                for (const auto& link : links) {
                    GroupLinkResult r;
                    r.telegram_url = link.canonical_url;
                    r.raw_match = link.raw_match;
                    r.deobfuscation_method = link.method;
                    r.extracted_link = link;
                    r.reddit_source_type = std::string(src_type);
                    r.reddit_subreddit = sub;
                    r.reddit_post_title = title;
                    r.reddit_permalink = full_reddit_url(permalink);
                    r.reddit_author = author;
                    r.matched_snippet = make_snippet(text);
                    r.reddit_score = score;
                    candidates.push_back(std::move(r));
                }
            };

            add_from_text(title, "post");
            add_from_text(selftext, "post");
            add_from_text(post_url, "post_url");
        }
    }
}

void RedditScraper::collect_from_flat_data_array(
    const JsonArray& items,
    std::unordered_map<std::string, PostContext>& post_contexts,
    std::vector<GroupLinkResult>& candidates,
    int& posts_scanned,
    int& comments_scanned) {
    // First pass: register all post contexts so comments appearing in any order can resolve link_id
    for (const auto& item : items) {
        if (!item.is_object() || item.contains("body")) continue;
        const std::string& id = item.get("id").as_string();
        const std::string& name = item.get("name").as_string();
        std::string key = name.empty() ? normalize_t3_key(id) : name;
        if (!key.empty()) {
            post_contexts[key] = PostContext{
                item.get("title").as_string(),
                item.get("subreddit").as_string(),
                item.get("permalink").as_string()
            };
        }
    }

    for (const auto& item : items) {
        if (!item.is_object()) continue;
        const std::string& sub = item.get("subreddit").as_string();
        const std::string& permalink = item.get("permalink").as_string();
        const std::string& author = item.get("author").as_string();
        std::int64_t score = item.get("score").as_int(0);

        if (item.contains("body")) {
            ++comments_scanned;
            const std::string& body = item.get("body").as_string();
            std::string title = item.get("link_title").as_string();
            std::string effective_sub = sub;
            std::string effective_permalink = permalink;
            const std::string& link_id = item.get("link_id").as_string();
            if (!link_id.empty()) {
                auto ctx_it = post_contexts.find(normalize_t3_key(link_id));
                if (ctx_it != post_contexts.end()) {
                    if (title.empty()) title = ctx_it->second.title;
                    if (effective_sub.empty()) effective_sub = ctx_it->second.subreddit;
                    if (effective_permalink.empty()) effective_permalink = ctx_it->second.permalink;
                }
            }
            if (!body.empty() && body != "[deleted]" && body != "[removed]") {
                for (const auto& link : deobfuscator_.extract(body)) {
                    GroupLinkResult r;
                    r.telegram_url = link.canonical_url;
                    r.raw_match = link.raw_match;
                    r.deobfuscation_method = link.method;
                    r.extracted_link = link;
                    r.reddit_source_type = "comment";
                    r.reddit_subreddit = effective_sub;
                    r.reddit_post_title = title;
                    r.reddit_permalink = full_reddit_url(effective_permalink);
                    r.reddit_author = author;
                    r.matched_snippet = make_snippet(body);
                    r.reddit_score = score;
                    candidates.push_back(std::move(r));
                }
            }
        } else {
            ++posts_scanned;
            const std::string& title = item.get("title").as_string();
            const std::string& selftext = item.get("selftext").as_string();
            const std::string& post_url = item.get("url").as_string();
            auto add_text = [&](std::string_view text, std::string_view src_type) {
                if (text.empty()) return;
                for (const auto& link : deobfuscator_.extract(text)) {
                    GroupLinkResult r;
                    r.telegram_url = link.canonical_url;
                    r.raw_match = link.raw_match;
                    r.deobfuscation_method = link.method;
                    r.extracted_link = link;
                    r.reddit_source_type = std::string(src_type);
                    r.reddit_subreddit = sub;
                    r.reddit_post_title = title;
                    r.reddit_permalink = full_reddit_url(permalink);
                    r.reddit_author = author;
                    r.matched_snippet = make_snippet(text);
                    r.reddit_score = score;
                    candidates.push_back(std::move(r));
                }
            };
            add_text(title, "post");
            add_text(selftext, "post");
            add_text(post_url, "post_url");
        }
    }
}

std::string RedditScraper::acquire_oauth_token(
    const ScrapeOptions& options,
    std::vector<std::string>& warnings) {
    if (!options.reddit_bearer_token.empty()) {
        return options.reddit_bearer_token;
    }
    if (options.reddit_client_id.empty() || options.reddit_client_secret.empty()) {
        return {};
    }

    std::string creds = options.reddit_client_id + ":" + options.reddit_client_secret;
    std::map<std::string, std::string> headers;
    headers["Authorization"] = "Basic " + base64_encode(creds);

    HttpResponse resp = http_.post_form(
        "https://www.reddit.com/api/v1/access_token",
        "grant_type=client_credentials",
        headers);
    if (!resp.ok()) {
        warnings.push_back("Reddit OAuth token request failed (" + std::to_string(resp.status_code) +
                           "): " + (resp.error.empty() ? resp.body : resp.error));
        return {};
    }
    try {
        JsonValue tok = JsonValue::parse(resp.body);
        const std::string& access = tok.get("access_token").as_string();
        if (access.empty()) {
            warnings.push_back("Reddit OAuth response did not contain access_token");
        }
        return access;
    } catch (const JsonParseError& ex) {
        warnings.push_back(std::string("Failed to parse Reddit OAuth response: ") + ex.what());
        return {};
    }
}

ScrapeReport RedditScraper::scan_json(
    const JsonValue& root,
    const ScrapeOptions& options,
    int progress_base,
    int progress_span,
    const std::vector<std::string>& matched_subreddits) {
    ScrapeReport report;
    report.query = options.query;
    report.discovered_subreddits = matched_subreddits;

    std::set<std::string> matched_sub_set;
    for (const auto& s : matched_subreddits) {
        matched_sub_set.insert(to_lower_ascii(s));
    }

    auto emit_progress = [&](int rel_pct, std::string_view stage) {
        if (!options.on_progress) return;
        int clamped = std::clamp(rel_pct, 0, 100);
        int overall = progress_base + (progress_span * clamped) / 100;
        options.on_progress(std::clamp(overall, 0, 100), stage);
    };

    emit_progress(5, "Parsing posts and comments...");

    std::vector<GroupLinkResult> raw_candidates;
    std::vector<std::string> unused_permalinks;
    std::unordered_map<std::string, PostContext> post_contexts;

    if (root.is_object()) {
        collect_from_listing(
            root, "", "", "", post_contexts, raw_candidates,
            report.posts_scanned, report.comments_scanned, unused_permalinks);
    } else if (root.is_array()) {
        std::string fallback_title;
        std::string fallback_sub;
        std::string fallback_permalink;
        for (const auto& elem : root.as_array()) {
            const JsonValue& children = elem.get("data").get("children");
            if (children.is_array() && !children.as_array().empty()) {
                const JsonValue& first = children.as_array().front();
                if (first.get("kind").as_string() == "t3") {
                    const JsonValue& pd = first.get("data");
                    fallback_title = pd.get("title").as_string();
                    fallback_sub = pd.get("subreddit").as_string();
                    fallback_permalink = pd.get("permalink").as_string();
                }
            }
            collect_from_listing(
                elem, fallback_title, fallback_sub, fallback_permalink,
                post_contexts, raw_candidates,
                report.posts_scanned, report.comments_scanned, unused_permalinks);
        }
    }

    report.raw_candidates_found = static_cast<int>(raw_candidates.size());

    std::vector<std::string> query_tokens = tokenize_query(options.query);
    std::unordered_map<std::string, VerificationResult> local_verify_cache;
    auto& verify_cache = options.shared_verify_cache ? *options.shared_verify_cache : local_verify_cache;
    std::unordered_map<std::string, GroupLinkResult> best_by_url;
    std::set<std::string> candidate_sub_set;
    AdaptiveThrottle tg_throttle(options.request_delay_ms > 0 ? std::min(250, options.request_delay_ms) : 0, 8000);

    std::size_t total_cands = raw_candidates.size();
    std::size_t cand_idx = 0;
    for (auto& cand : raw_candidates) {
        if (options.stop_flag && options.stop_flag->load()) break;
        ++cand_idx;
        if (total_cands > 0) {
            int sub_pct = 15 + static_cast<int>((cand_idx * 75) / total_cands);
            std::string stage = options.verify_groups
                                    ? ("Verifying Telegram group links (" + std::to_string(cand_idx) +
                                       "/" + std::to_string(total_cands) + ")...")
                                    : ("Filtering candidates (" + std::to_string(cand_idx) +
                                       "/" + std::to_string(total_cands) + ")...");
            emit_progress(sub_pct, stage);
        }

        if (!cand.reddit_subreddit.empty()) {
            candidate_sub_set.insert(cand.reddit_subreddit);
        }

        const ExtractedLink link = cand.extracted_link;

        if (!TelegramClassifier::passes_static_group_filter(link, options.verify_groups)) {
            ++report.filtered_non_group;
            continue;
        }

        if (options.verify_groups) {
            auto it = verify_cache.find(link.dedup_key);
            if (it == verify_cache.end()) {
                tg_throttle.before_request();
                it = verify_cache.emplace(link.dedup_key, TelegramClassifier::verify_live(http_, link)).first;
            }
            const VerificationResult& vr = it->second;
            cand.entity_type = vr.type;
            cand.group_title = vr.title;
            cand.group_extra = vr.extra;
            cand.group_description = vr.description;
            cand.members = vr.members;
            cand.members_online = vr.members_online;

            bool accept = (vr.type == TelegramEntityType::Group) ||
                          (options.include_unverified && vr.type == TelegramEntityType::Unknown);
            if (!accept) {
                ++report.filtered_non_group;
                continue;
            }
        } else {
            cand.entity_type = TelegramEntityType::Unknown;
        }

        int group_hits = count_token_hits(cand.group_title, query_tokens) * 5 +
                         count_token_hits(cand.group_description, query_tokens) * 3 +
                         count_token_hits(link.identifier, query_tokens) * 3;
        int reddit_hits = count_token_hits(cand.matched_snippet, query_tokens) * 3 +
                          count_token_hits(cand.reddit_post_title, query_tokens) * 2 +
                          count_token_hits(cand.reddit_subreddit, query_tokens);
        bool from_matched_sub = !cand.reddit_subreddit.empty() &&
                                matched_sub_set.count(to_lower_ascii(cand.reddit_subreddit)) > 0;
        if (from_matched_sub) {
            reddit_hits += 2;
        }

        if (!query_tokens.empty() && group_hits == 0 && reddit_hits == 0) {
            continue;
        }

        double score = static_cast<double>(group_hits + reddit_hits);
        if (cand.entity_type == TelegramEntityType::Group) score += 4.0;
        if (cand.reddit_score > 0) {
            score += std::min(3.0, static_cast<double>(cand.reddit_score) * 0.05);
        }
        cand.relevance_score = score;

        auto best_it = best_by_url.find(link.dedup_key);
        if (best_it == best_by_url.end() || cand.relevance_score > best_it->second.relevance_score) {
            best_by_url[link.dedup_key] = std::move(cand);
        }
    }

    report.results.reserve(best_by_url.size());
    for (auto& [k, val] : best_by_url) {
        report.results.push_back(std::move(val));
    }

    std::sort(report.results.begin(), report.results.end(),
              [](const GroupLinkResult& a, const GroupLinkResult& b) {
                  if (a.relevance_score != b.relevance_score) {
                      return a.relevance_score > b.relevance_score;
                  }
                  return a.reddit_score > b.reddit_score;
              });

    if (options.max_results > 0 &&
        static_cast<int>(report.results.size()) > options.max_results) {
        report.results.resize(static_cast<std::size_t>(options.max_results));
    }

    report.candidate_subreddits.assign(candidate_sub_set.begin(), candidate_sub_set.end());
    emit_progress(100, "Done.");
    return report;
}

ScrapeReport RedditScraper::search(const ScrapeOptions& options) {
    ScrapeReport report;
    report.query = options.query;

    int last_pct = -1;
    auto report_pct = [&](int pct, std::string_view stage) {
        if (!options.on_progress) return;
        int clamped = std::clamp(pct, 0, 100);
        if (clamped < last_pct) clamped = last_pct;
        last_pct = clamped;
        options.on_progress(clamped, stage);
    };
    report_pct(0, "Starting search...");

    std::string bearer = acquire_oauth_token(options, report.warnings);
    std::string reddit_host = bearer.empty() ? "https://www.reddit.com" : "https://oauth.reddit.com";
    std::map<std::string, std::string> reddit_headers;
    if (!bearer.empty()) {
        reddit_headers["Authorization"] = "Bearer " + bearer;
    }

    AdaptiveThrottle reddit_throttle(options.request_delay_ms, 12000);
    AdaptiveThrottle pullpush_throttle(options.request_delay_ms, 12000);
    AdaptiveThrottle arctic_throttle(options.request_delay_ms, 12000);

    JsonArray combined_children;
    JsonArray flat_archive_items;

    bool use_reddit_direct = (options.source == "reddit") ||
                             (options.source == "auto" && !bearer.empty());
    bool use_pullpush = (options.source == "pullpush");
    bool use_arctic_shift = (options.source == "arctic-shift") ||
                            (options.source == "auto" && bearer.empty());

    std::vector<std::string> archive_subs = options.subreddits;
    bool global_mode = archive_subs.empty();
    std::vector<std::string> directory_subs;
    if (global_mode && !options.query.empty() && options.include_directories) {
        directory_subs = {"TelegramGroups", "Telegram", "TelegramChannels"};
    }

    int planned_search_reqs = 0;
    bool has_query = !options.query.empty();
    if (use_reddit_direct) {
        if (options.subreddits.empty()) {
            planned_search_reqs += 4;
        } else {
            planned_search_reqs += static_cast<int>(options.subreddits.size()) * (has_query ? 3 : 2);
        }
    }
    if (use_pullpush) planned_search_reqs += 3;
    if (use_arctic_shift) {
        planned_search_reqs += static_cast<int>(archive_subs.size()) * (has_query ? 2 : 3);
        planned_search_reqs += static_cast<int>(directory_subs.size()) * 2;
        if (global_mode) planned_search_reqs += 1;
    }
    if (planned_search_reqs <= 0) planned_search_reqs = 1;
    int completed_search_reqs = 0;

    auto advance_search_progress = [&](std::string_view stage) {
        ++completed_search_reqs;
        int pct = std::min(40, (completed_search_reqs * 40) / planned_search_reqs);
        report_pct(pct, stage);
    };

    if (use_reddit_direct) {
        std::vector<std::string> search_queries;
        if (has_query) {
            search_queries.push_back(options.query + " telegram");
            search_queries.push_back(options.query + " t.me");
            search_queries.push_back(options.query);
        } else {
            search_queries.push_back("t.me");
            search_queries.push_back("telegram");
        }

        std::vector<std::string> endpoints;
        if (options.subreddits.empty()) {
            for (const auto& q : search_queries) {
                endpoints.push_back(
                    reddit_host + "/search.json?q=" + url_encode(q) +
                    "&sort=" + url_encode(options.sort) +
                    "&t=" + url_encode(options.time_filter) +
                    "&limit=25&raw_json=1");
            }
            endpoints.push_back(
                reddit_host + "/search.json?q=" +
                url_encode(has_query ? (options.query + " telegram") : "t.me") +
                "&type=comment&sort=" + url_encode(options.sort) +
                "&t=" + url_encode(options.time_filter) +
                "&limit=25&raw_json=1");
        } else {
            for (const auto& sub : options.subreddits) {
                for (const auto& q : search_queries) {
                    endpoints.push_back(
                        reddit_host + "/r/" + url_encode(sub) + "/search.json?q=" +
                        url_encode(q) + "&restrict_sr=1&sort=" + url_encode(options.sort) +
                        "&t=" + url_encode(options.time_filter) + "&limit=25&raw_json=1");
                }
            }
        }

        std::set<std::string> seen_permalinks;
        std::vector<std::string> post_permalinks;

        for (std::size_t ei = 0; ei < endpoints.size(); ++ei) {
            const auto& url = endpoints[ei];
            report_pct(last_pct, "Querying Reddit search (" + std::to_string(ei + 1) + "/" +
                                     std::to_string(endpoints.size()) + ")...");
            reddit_throttle.before_request();
            HttpResponse resp = http_.get(url, reddit_headers);
            if (reddit_throttle.record_response(resp)) {
                reddit_throttle.wait_backoff(resp);
            }
            advance_search_progress("Querying Reddit search...");
            if (!resp.ok()) {
                report.warnings.push_back("Reddit search failed (" + std::to_string(resp.status_code) +
                                          "): " + (resp.error.empty() ? url : resp.error));
                if ((resp.status_code == 403 || resp.status_code == 401) && bearer.empty()) {
                    if (options.source == "auto") {
                        use_pullpush = true;
                        use_arctic_shift = true;
                    }
                    break;
                }
                continue;
            }
            try {
                JsonValue parsed = JsonValue::parse(resp.body);
                const JsonValue& children = parsed.get("data").get("children");
                if (children.is_array()) {
                    for (const auto& child : children.as_array()) {
                        combined_children.push_back(child);
                        if (child.get("kind").as_string() == "t3") {
                            const std::string& p = child.get("data").get("permalink").as_string();
                            if (!p.empty() && seen_permalinks.insert(p).second) {
                                post_permalinks.push_back(p);
                            }
                        }
                    }
                }
            } catch (const JsonParseError& ex) {
                report.warnings.push_back(std::string("JSON parse error on Reddit response: ") + ex.what());
            }
        }

        int total_crawl = options.max_posts > 0
                              ? std::min(options.max_posts, static_cast<int>(post_permalinks.size()))
                              : static_cast<int>(post_permalinks.size());
        int crawled = 0;
        for (const auto& permalink : post_permalinks) {
            if (options.max_posts > 0 && crawled >= options.max_posts) break;
            ++crawled;
            if (total_crawl > 0) {
                report_pct(40 + (crawled * 25) / total_crawl,
                           "Crawling Reddit thread comments (" + std::to_string(crawled) + "/" +
                               std::to_string(total_crawl) + ")...");
            }

            std::string comment_url = reddit_host + permalink + ".json?limit=500&raw_json=1";
            if (reddit_host == "https://www.reddit.com" &&
                permalink.rfind("http", 0) == 0) {
                comment_url = permalink + ".json?limit=500&raw_json=1";
            }
            reddit_throttle.before_request();
            HttpResponse resp = http_.get(comment_url, reddit_headers);
            if (reddit_throttle.record_response(resp)) {
                reddit_throttle.wait_backoff(resp);
            }
            if (!resp.ok()) {
                report.warnings.push_back("Failed to fetch comments for " + permalink +
                                          " (" + std::to_string(resp.status_code) + ")");
                continue;
            }
            try {
                JsonValue thread_json = JsonValue::parse(resp.body);
                if (thread_json.is_array()) {
                    for (const auto& listing : thread_json.as_array()) {
                        const JsonValue& children = listing.get("data").get("children");
                        if (children.is_array()) {
                            for (const auto& child : children.as_array()) {
                                combined_children.push_back(child);
                            }
                        }
                    }
                }
            } catch (const JsonParseError& ex) {
                report.warnings.push_back(std::string("JSON parse error on thread ") + permalink + ": " + ex.what());
            }
        }
    }

    // PullPush (Pushshift-compatible API): supports global or subreddit keyword search
    if (use_pullpush) {
        std::string sub_param;
        if (!options.subreddits.empty()) {
            sub_param = "&subreddit=" + url_encode(options.subreddits.front());
        }
        std::vector<std::string> pp_urls;
        if (has_query) {
            pp_urls = {
                "https://api.pullpush.io/reddit/search/comment/?q=" +
                    url_encode(options.query + " t.me") + sub_param + "&size=100",
                "https://api.pullpush.io/reddit/search/comment/?q=" +
                    url_encode(options.query + " telegram") + sub_param + "&size=100",
                "https://api.pullpush.io/reddit/search/submission/?q=" +
                    url_encode(options.query + " telegram") + sub_param + "&size=100"
            };
        } else {
            pp_urls = {
                "https://api.pullpush.io/reddit/search/comment/?q=t.me" + sub_param + "&size=100",
                "https://api.pullpush.io/reddit/search/comment/?q=telegram" + sub_param + "&size=100",
                "https://api.pullpush.io/reddit/search/submission/?q=t.me" + sub_param + "&size=100"
            };
        }

        for (std::size_t pi = 0; pi < pp_urls.size(); ++pi) {
            std::int64_t before_ts = 0;
            int pp_pages = std::min(5, std::max(1, options.max_pages));
            bool rate_limited = false;
            for (int page = 0; page < pp_pages; ++page) {
                if (page == 0) {
                    report_pct(last_pct, "Querying PullPush (" + std::to_string(pi + 1) + "/" +
                                             std::to_string(pp_urls.size()) + ")...");
                }
                std::string paged_url = pp_urls[pi];
                if (before_ts > 0) {
                    paged_url += "&before=" + std::to_string(before_ts);
                }

                HttpResponse resp;
                for (int attempt = 0; attempt < 2; ++attempt) {
                    pullpush_throttle.before_request();
                    resp = http_.get(paged_url);
                    if (resp.ok()) {
                        pullpush_throttle.record_response(resp);
                        break;
                    }
                    bool is_permanent = resp.status_code == 429 &&
                                        resp.body.find("does not provide free scraping resources") != std::string::npos;
                    if (is_permanent) {
                        rate_limited = true;
                        break;
                    }
                    if (pullpush_throttle.record_response(resp) && attempt == 0) {
                        pullpush_throttle.wait_backoff(resp);
                        continue;
                    }
                    break;
                }
                if (page == 0) {
                    advance_search_progress("Querying PullPush...");
                }
                if (rate_limited || resp.status_code == 429) {
                    report.warnings.push_back("PullPush rate-limited (429); continuing with Arctic Shift.");
                    completed_search_reqs += static_cast<int>(pp_urls.size() - pi - 1);
                    rate_limited = true;
                    break;
                }
                if (!resp.ok()) {
                    if (page == 0) {
                        report.warnings.push_back("PullPush query failed (" + std::to_string(resp.status_code) + ")");
                    }
                    break;
                }
                std::size_t count = 0;
                std::int64_t oldest_ts = before_ts;
                try {
                    JsonValue parsed = JsonValue::parse(resp.body);
                    const JsonValue& data = parsed.get("data");
                    if (data.is_array()) {
                        const auto& arr = data.as_array();
                        count = arr.size();
                        for (const auto& item : arr) {
                            flat_archive_items.push_back(item);
                            std::int64_t ts = item.get("created_utc").as_int(0);
                            if (ts > 0 && (oldest_ts == 0 || ts < oldest_ts)) {
                                oldest_ts = ts;
                            }
                        }
                    }
                } catch (const JsonParseError& ex) {
                    report.warnings.push_back(std::string("PullPush JSON parse error: ") + ex.what());
                    break;
                }
                if (count < 100 || oldest_ts <= 0 || (before_ts > 0 && oldest_ts >= before_ts)) {
                    break;
                }
                before_ts = oldest_ts;
            }
            if (rate_limited) break;
        }
    }

    // Arctic Shift: global Reddit comment scan or subreddit-scoped post/comment search + link_id crawl
    if (use_arctic_shift) {
        std::set<std::string> post_ids_to_crawl;
        std::set<std::string> fallback_fast_scan_subs;
        bool arctic_fulltext_disabled = false;
        bool arctic_circuit_open = false;

        auto arctic_get_adaptive = [&](std::string_view url, std::string_view label) -> HttpResponse {
            HttpResponse resp;
            for (int attempt = 0; attempt < 3; ++attempt) {
                if (options.stop_flag && options.stop_flag->load()) {
                    arctic_circuit_open = true;
                    return resp;
                }
                arctic_throttle.before_request();
                resp = http_.get(url);
                bool rl = arctic_throttle.record_response(resp);
                if (resp.ok() || !rl) {
                    return resp;
                }
                if (arctic_throttle.consecutive_failures() >= 4) {
                    arctic_circuit_open = true;
                    return resp;
                }
                if (attempt < 2) {
                    report_pct(last_pct, std::string(label) + " [rate-limited, backing off " +
                                             std::to_string(arctic_throttle.current_delay_ms()) + "ms]...");
                    arctic_throttle.wait_backoff(resp);
                }
            }
            return resp;
        };

        if (global_mode && has_query) {
            // Discover subreddits matching the keyword via Arctic Shift /api/subreddits/search
            // and scan all comments of those subreddits.
            std::vector<std::string> q_tokens = tokenize_query(options.query);
            std::string compact_q = strip_non_alnum_lower(options.query);

            struct SubPrefixQuery {
                std::string prefix;
                int limit;
            };
            std::vector<SubPrefixQuery> prefix_queries;
            std::set<std::string> seen_prefixes;
            auto add_prefix = [&](std::string p, int limit) {
                p = strip_non_alnum_lower(p);
                // Preserve underscores if explicitly added
                if (p.size() >= 3 && seen_prefixes.insert(p).second) {
                    prefix_queries.push_back({std::move(p), limit});
                }
            };

            add_prefix(compact_q, 25);
            if (q_tokens.size() >= 2) {
                std::string under;
                for (std::size_t i = 0; i < q_tokens.size(); ++i) {
                    if (i > 0) under.push_back('_');
                    under.append(q_tokens[i]);
                }
                if (seen_prefixes.insert(under).second) {
                    prefix_queries.push_back({under, 25});
                }
            }
            if (!q_tokens.empty() && q_tokens[0].size() >= 3) {
                add_prefix(q_tokens[0], 100);
            }
            if (q_tokens.size() >= 2) {
                std::string longest;
                for (std::size_t i = 1; i < q_tokens.size(); ++i) {
                    if (q_tokens[i].size() > longest.size()) longest = q_tokens[i];
                }
                if (longest.size() >= 4) {
                    add_prefix(longest, 50);
                }
            }

            struct SubCandidate {
                std::string name;
                std::int64_t num_comments = 0;
                std::int64_t subscribers = 0;
                int match_rank = 0;
            };
            std::unordered_map<std::string, SubCandidate> found_subs;

            for (std::size_t pi = 0; pi < prefix_queries.size(); ++pi) {
                if (arctic_circuit_open) break;
                const auto& pq = prefix_queries[pi];
                std::string label = "Discovering subreddits for \"" + options.query + "\" (" +
                                    std::to_string(pi + 1) + "/" + std::to_string(prefix_queries.size()) + ")";
                report_pct(std::min(20, static_cast<int>(((pi + 1) * 18) / std::max<std::size_t>(1, prefix_queries.size()))),
                           label + "...");
                std::string sub_url =
                    "https://arctic-shift.photon-reddit.com/api/subreddits/search?subreddit_prefix=" +
                    url_encode(pq.prefix) + "&limit=" + std::to_string(pq.limit);
                HttpResponse s_resp = arctic_get_adaptive(sub_url, label);
                if (!s_resp.ok()) continue;

                try {
                    JsonValue parsed = JsonValue::parse(s_resp.body);
                    const JsonValue& data = parsed.get("data");
                    if (!data.is_array()) continue;
                    for (const auto& item : data.as_array()) {
                        const std::string& dname = item.get("display_name").as_string();
                        if (dname.empty()) continue;
                        const std::string& stitle = item.get("title").as_string();
                        const std::string& sdesc = item.get("public_description").as_string();

                        std::int64_t ncomments = 1;
                        if (item.contains("_meta") && item.get("_meta").contains("num_comments")) {
                            ncomments = item.get("_meta").get("num_comments").as_int(0);
                        }
                        if (ncomments <= 0) continue;

                        std::string combined = dname + " " + stitle + " " + sdesc;
                        int token_hits = count_token_hits(combined, q_tokens);
                        bool compact_hit = !compact_q.empty() &&
                                           strip_non_alnum_lower(combined).find(compact_q) != std::string::npos;
                        int required_hits = q_tokens.size() <= 3 ? static_cast<int>(q_tokens.size()) : 2;
                        if (!compact_hit && token_hits < required_hits) continue;

                        int rank = 0;
                        std::string dname_compact = strip_non_alnum_lower(dname);
                        if (!compact_q.empty() && dname_compact.find(compact_q) != std::string::npos) {
                            rank += 3;
                        }
                        if (count_token_hits(dname, q_tokens) >= required_hits) {
                            rank += 2;
                        }
                        rank += token_hits;

                        std::string key = to_lower_ascii(dname);
                        auto it = found_subs.find(key);
                        std::int64_t subs_count = item.get("subscribers").as_int(0);
                        if (it == found_subs.end() || rank > it->second.match_rank) {
                            found_subs[key] = SubCandidate{dname, ncomments, subs_count, rank};
                        }
                    }
                } catch (const JsonParseError&) {}
            }

            std::vector<SubCandidate> ranked_subs;
            ranked_subs.reserve(found_subs.size());
            for (const auto& [k, sc] : found_subs) {
                ranked_subs.push_back(sc);
            }
            std::sort(ranked_subs.begin(), ranked_subs.end(),
                      [](const SubCandidate& a, const SubCandidate& b) {
                          if (a.match_rank != b.match_rank) return a.match_rank > b.match_rank;
                          if (a.num_comments != b.num_comments) return a.num_comments > b.num_comments;
                          return a.subscribers > b.subscribers;
                      });

            int max_subs = std::max(1, options.max_subreddits);
            for (int i = 0; i < static_cast<int>(ranked_subs.size()) && i < max_subs; ++i) {
                report.discovered_subreddits.push_back(ranked_subs[i].name);
                fallback_fast_scan_subs.insert(ranked_subs[i].name);
            }

            if (report.discovered_subreddits.empty()) {
                fallback_fast_scan_subs.insert("");
                advance_search_progress("No matching subreddit found; scanning global Reddit comments...");
            } else {
                advance_search_progress("Found " + std::to_string(report.discovered_subreddits.size()) +
                                        " matching subreddit(s)...");
            }
        } else if (global_mode) {
            fallback_fast_scan_subs.insert("");
            advance_search_progress("Preparing global Reddit comment scan...");
        }

        std::vector<std::string> targeted_subs = global_mode ? directory_subs : archive_subs;

        for (const auto& sub : targeted_subs) {
            if (arctic_circuit_open) break;
            if (has_query) {
                if (!arctic_fulltext_disabled) {
                    report_pct(last_pct, "Querying Arctic Shift r/" + sub + " posts...");
                    std::string p_url =
                        "https://arctic-shift.photon-reddit.com/api/posts/search?subreddit=" +
                        url_encode(sub) + "&title=" + url_encode(options.query) + "&limit=10";
                    arctic_throttle.before_request();
                    HttpResponse p_resp = http_.get(p_url);
                    bool p_rl = arctic_throttle.record_response(p_resp);
                    advance_search_progress("Querying Arctic Shift r/" + sub + " posts...");
                    if (p_resp.ok()) {
                        try {
                            JsonValue parsed = JsonValue::parse(p_resp.body);
                            const JsonValue& data = parsed.get("data");
                            if (data.is_array()) {
                                for (const auto& item : data.as_array()) {
                                    flat_archive_items.push_back(item);
                                    const std::string& pid = item.get("id").as_string();
                                    if (!pid.empty()) {
                                        post_ids_to_crawl.insert(pid);
                                    }
                                }
                            }
                        } catch (const JsonParseError& ex) {
                            report.warnings.push_back(std::string("Arctic Shift posts JSON parse error: ") + ex.what());
                        }
                    } else if (p_rl || p_resp.status_code == 422 || p_resp.status_code >= 500) {
                        arctic_fulltext_disabled = true;
                        if (!global_mode) fallback_fast_scan_subs.insert(sub);
                        if (p_rl) arctic_throttle.wait_backoff(p_resp);
                    } else if (!global_mode) {
                        report.warnings.push_back("Arctic Shift posts query failed (" +
                                                  std::to_string(p_resp.status_code) + ") for r/" + sub +
                                                  ": " + make_snippet(p_resp.error.empty() ? p_resp.body : p_resp.error));
                    }
                } else if (!global_mode) {
                    fallback_fast_scan_subs.insert(sub);
                    advance_search_progress("Skipping slow full-text query...");
                }

                if (!arctic_fulltext_disabled) {
                    report_pct(last_pct, "Querying Arctic Shift r/" + sub + " comments...");
                    std::string c_url =
                        "https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=" +
                        url_encode(sub) + "&body=" + url_encode(options.query) + "&limit=10";
                    arctic_throttle.before_request();
                    HttpResponse c_resp = http_.get(c_url);
                    bool c_rl = arctic_throttle.record_response(c_resp);
                    advance_search_progress("Querying Arctic Shift r/" + sub + " comments...");
                    if (c_resp.ok()) {
                        try {
                            JsonValue parsed = JsonValue::parse(c_resp.body);
                            const JsonValue& data = parsed.get("data");
                            if (data.is_array()) {
                                for (const auto& item : data.as_array()) {
                                    flat_archive_items.push_back(item);
                                }
                            }
                        } catch (const JsonParseError& ex) {
                            report.warnings.push_back(std::string("Arctic Shift comments JSON parse error: ") + ex.what());
                        }
                    } else if (c_rl || c_resp.status_code == 422 || c_resp.status_code >= 500) {
                        arctic_fulltext_disabled = true;
                        if (!global_mode) fallback_fast_scan_subs.insert(sub);
                        if (c_rl) arctic_throttle.wait_backoff(c_resp);
                    } else if (!global_mode) {
                        report.warnings.push_back("Arctic Shift comments query failed (" +
                                                  std::to_string(c_resp.status_code) + ") for r/" + sub +
                                                  ": " + make_snippet(c_resp.error.empty() ? c_resp.body : c_resp.error));
                    }
                } else if (!global_mode) {
                    fallback_fast_scan_subs.insert(sub);
                    advance_search_progress("Switching to fast-index comment scan...");
                }
            } else {
                const std::vector<std::string> tg_terms = {"t.me", "joinchat"};
                for (const auto& term : tg_terms) {
                    if (arctic_fulltext_disabled) {
                        advance_search_progress("Switching to fast-index comment scan...");
                        continue;
                    }
                    report_pct(last_pct, "Searching r/" + sub + " comments for " + term + "...");
                    std::string c_url =
                        "https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=" +
                        url_encode(sub) + "&body=" + url_encode(term) + "&limit=25";
                    arctic_throttle.before_request();
                    HttpResponse c_resp = http_.get(c_url);
                    bool c_rl = arctic_throttle.record_response(c_resp);
                    advance_search_progress("Searching r/" + sub + " comments...");
                    if (c_resp.ok()) {
                        try {
                            JsonValue parsed = JsonValue::parse(c_resp.body);
                            const JsonValue& data = parsed.get("data");
                            if (data.is_array()) {
                                for (const auto& item : data.as_array()) {
                                    flat_archive_items.push_back(item);
                                }
                            }
                        } catch (const JsonParseError& ex) {
                            report.warnings.push_back(std::string("Arctic Shift comments JSON parse error: ") + ex.what());
                        }
                    } else if (c_rl || c_resp.status_code == 422 || c_resp.status_code >= 500) {
                        arctic_fulltext_disabled = true;
                        if (c_rl) arctic_throttle.wait_backoff(c_resp);
                    }
                }

                report_pct(last_pct, "Scanning recent r/" + sub + " posts & comments...");
                fallback_fast_scan_subs.insert(sub);
                advance_search_progress("Scanning recent r/" + sub + "...");
            }
        }

        // Comment-focused fast-index scan: paginates limit=100 comments using before=created_utc.
        // Empty sub ("") scans the global all-Reddit comment stream.
        int pages = std::max(1, options.max_pages);
        int post_pages = 0;
        for (const auto& s : fallback_fast_scan_subs) {
            if (!s.empty() && (has_query || options.include_posts)) {
                post_pages += (options.include_posts ? pages : 1);
            }
        }
        int total_page_steps = static_cast<int>(fallback_fast_scan_subs.size()) * pages + post_pages;
        int done_page_steps = 0;

        for (const auto& sub : fallback_fast_scan_subs) {
            if (arctic_circuit_open) break;
            bool is_global_sub = sub.empty();
            std::string sub_label = is_global_sub ? "all-Reddit" : ("r/" + sub);

            auto paginate_fast = [&](bool is_comments, int max_p) {
                std::int64_t before_ts = options.archive_before_ts;
                std::size_t sub_items = 0;
                for (int page = 0; page < max_p; ++page) {
                    if (arctic_circuit_open || (options.stop_flag && options.stop_flag->load())) break;
                    ++done_page_steps;
                    int base_pct = std::max(last_pct, 40);
                    int next_pct = 40 + (done_page_steps * 20) / std::max(1, total_page_steps);
                    std::string label =
                        "Scanning " + sub_label + (is_comments ? " comments" : " posts") +
                        " (page " + std::to_string(page + 1) + "/" + std::to_string(max_p) +
                        (sub_items > 0 ? (", " + std::to_string(sub_items) + " scanned") : "") + ")";
                    report_pct(std::max(base_pct, next_pct), label + "...");

                    std::string url =
                        std::string("https://arctic-shift.photon-reddit.com/api/") +
                        (is_comments ? "comments" : "posts") +
                        (is_global_sub ? "/search?limit=100"
                                       : ("/search?subreddit=" + url_encode(sub) + "&limit=100"));
                    if (before_ts > 0) {
                        url += "&before=" + std::to_string(before_ts);
                    }
                    if (options.archive_after_ts > 0) {
                        url += "&after=" + std::to_string(options.archive_after_ts);
                    }

                    HttpResponse resp = arctic_get_adaptive(url, label);
                    if (!resp.ok()) {
                        if (arctic_circuit_open && !(options.stop_flag && options.stop_flag->load())) {
                            report.warnings.push_back(
                                "Arctic Shift rate-limited repeatedly; returning results collected so far.");
                        }
                        break;
                    }

                    std::size_t count = 0;
                    std::int64_t oldest_ts = before_ts;
                    try {
                        JsonValue parsed = JsonValue::parse(resp.body);
                        const JsonValue& data = parsed.get("data");
                        if (data.is_array()) {
                            const auto& arr = data.as_array();
                            count = arr.size();
                            sub_items += count;
                            for (const auto& item : arr) {
                                flat_archive_items.push_back(item);
                                std::int64_t ts = item.get("created_utc").as_int(0);
                                if (ts > 0) {
                                    if (oldest_ts == 0 || ts < oldest_ts) {
                                        oldest_ts = ts;
                                    }
                                    if (ts > report.newest_created_utc) {
                                        report.newest_created_utc = ts;
                                    }
                                }
                                if (!is_comments) {
                                    const std::string& pid = item.get("id").as_string();
                                    const std::string& title = item.get("title").as_string();
                                    bool sub_discovered = !is_global_sub &&
                                                          std::find(report.discovered_subreddits.begin(),
                                                                    report.discovered_subreddits.end(),
                                                                    sub) != report.discovered_subreddits.end();
                                    if (!pid.empty() &&
                                        (!has_query || sub_discovered ||
                                         count_token_hits(title, tokenize_query(options.query)) > 0)) {
                                        if (has_query || item.get("num_comments").as_int(0) > 0) {
                                            post_ids_to_crawl.insert(pid);
                                        }
                                    }
                                }
                            }
                        }
                    } catch (const JsonParseError&) {
                        break;
                    }

                    if (is_comments && oldest_ts > 0) {
                        if (report.next_before_ts == 0 || oldest_ts < report.next_before_ts) {
                            report.next_before_ts = oldest_ts;
                        }
                    }

                    if (count < 100 || oldest_ts <= 0 || (before_ts > 0 && oldest_ts >= before_ts)) {
                        break;
                    }
                    before_ts = oldest_ts;
                }
            };

            if (!is_global_sub && options.include_posts) {
                paginate_fast(false, pages);
            } else if (!is_global_sub && has_query &&
                       std::find(report.discovered_subreddits.begin(),
                                 report.discovered_subreddits.end(),
                                 sub) == report.discovered_subreddits.end()) {
                paginate_fast(false, 1);
            }
            paginate_fast(true, pages);
        }

        // Crawl comments belonging to matched Arctic Shift posts via link_id
        int total_crawl = options.max_posts > 0
                              ? std::min(options.max_posts, static_cast<int>(post_ids_to_crawl.size()))
                              : static_cast<int>(post_ids_to_crawl.size());
        int crawled = 0;
        for (const auto& pid : post_ids_to_crawl) {
            if (arctic_circuit_open) break;
            if (options.max_posts > 0 && crawled >= options.max_posts) break;
            ++crawled;
            std::string label = "Crawling post comments (" + std::to_string(crawled) + "/" +
                                std::to_string(total_crawl) + ")";
            if (total_crawl > 0) {
                report_pct(60 + (crawled * 5) / total_crawl, label + "...");
            }

            std::string tree_url =
                "https://arctic-shift.photon-reddit.com/api/comments/search?link_id=" +
                url_encode(pid) + "&limit=100";
            HttpResponse t_resp = arctic_get_adaptive(tree_url, label);
            if (t_resp.ok()) {
                try {
                    JsonValue parsed = JsonValue::parse(t_resp.body);
                    const JsonValue& data = parsed.get("data");
                    if (data.is_array()) {
                        for (const auto& item : data.as_array()) {
                            flat_archive_items.push_back(item);
                        }
                    }
                } catch (const JsonParseError& ex) {
                    report.warnings.push_back(std::string("Arctic Shift link_id JSON parse error: ") + ex.what());
                }
            }
        }
    }

    report_pct(65, "Processing collected posts and comments...");

    JsonArray root_list;
    if (!combined_children.empty()) {
        JsonObject data_obj;
        data_obj.emplace("children", JsonValue(std::move(combined_children)));
        JsonObject listing_obj;
        listing_obj.emplace("kind", JsonValue("Listing"));
        listing_obj.emplace("data", JsonValue(std::move(data_obj)));
        root_list.emplace_back(std::move(listing_obj));
    }
    if (!flat_archive_items.empty()) {
        JsonObject archive_obj;
        archive_obj.emplace("data", JsonValue(std::move(flat_archive_items)));
        root_list.emplace_back(std::move(archive_obj));
    }

    ScrapeReport final_report = scan_json(
        JsonValue(std::move(root_list)), options, 65, 35, report.discovered_subreddits);
    final_report.next_before_ts = report.next_before_ts;
    final_report.newest_created_utc = report.newest_created_utc;
    final_report.warnings.insert(
        final_report.warnings.end(),
        report.warnings.begin(),
        report.warnings.end());
    return final_report;
}

}  // namespace link_scraper
