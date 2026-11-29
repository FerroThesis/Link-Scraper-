#include "link_scraper/auto_runner.hpp"
#include "link_scraper/json.hpp"
#include "link_scraper/output_writer.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <thread>

namespace link_scraper {

namespace {

std::string trim_ascii(std::string_view s) {
    std::size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start]))) {
        ++start;
    }
    std::size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1]))) {
        --end;
    }
    return std::string(s.substr(start, end - start));
}

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

TelegramEntityType entity_type_from_string(std::string_view s) {
    if (s == "group") return TelegramEntityType::Group;
    if (s == "channel") return TelegramEntityType::Channel;
    if (s == "user_or_bot") return TelegramEntityType::UserOrBot;
    if (s == "invalid_or_expired") return TelegramEntityType::InvalidOrExpired;
    return TelegramEntityType::Unknown;
}

struct PersistedState {
    std::unordered_map<std::string, std::int64_t> before_cursors;
    std::unordered_map<std::string, VerificationResult> verify_cache;
    std::vector<std::string> discovered_subs;
    std::size_t sub_rotation_index = 0;

    void load(const std::string& path) {
        namespace fs = std::filesystem;
        if (!fs::exists(path)) return;
        std::ifstream ifs(path, std::ios::binary);
        if (!ifs) return;
        std::ostringstream oss;
        oss << ifs.rdbuf();
        try {
            JsonValue root = JsonValue::parse(oss.str());
            if (!root.is_object()) return;

            const JsonValue& cursors = root.get("before_cursors");
            if (cursors.is_object()) {
                for (const auto& [k, v] : cursors.as_object()) {
                    before_cursors[k] = v.as_int(0);
                }
            }

            const JsonValue& vcache = root.get("verify_cache");
            if (vcache.is_object()) {
                for (const auto& [k, v] : vcache.as_object()) {
                    if (!v.is_object()) continue;
                    VerificationResult vr;
                    vr.type = entity_type_from_string(v.get("type").as_string());
                    if (vr.type == TelegramEntityType::Unknown) continue;
                    vr.title = v.get("title").as_string();
                    vr.extra = v.get("extra").as_string();
                    vr.members = static_cast<int>(v.get("members").as_int(-1));
                    vr.members_online = static_cast<int>(v.get("members_online").as_int(-1));
                    verify_cache[k] = std::move(vr);
                }
            }

            const JsonValue& dsubs = root.get("discovered_subs");
            if (dsubs.is_array()) {
                for (const auto& item : dsubs.as_array()) {
                    const std::string& s = item.as_string();
                    if (!s.empty()) discovered_subs.push_back(s);
                }
            }
            sub_rotation_index = static_cast<std::size_t>(
                std::max<std::int64_t>(0, root.get("sub_rotation_index").as_int(0)));
        } catch (const JsonParseError&) {
            // Start cleanly if state file is corrupted
        }
    }

    void save(const std::string& path) const {
        if (path.empty()) return;
        JsonObject cur_obj;
        for (const auto& [k, v] : before_cursors) {
            cur_obj.emplace(k, JsonValue(v));
        }

        JsonObject vc_obj;
        for (const auto& [k, vr] : verify_cache) {
            if (vr.type == TelegramEntityType::Unknown) continue;
            JsonObject entry;
            entry.emplace("type", JsonValue(to_string(vr.type)));
            entry.emplace("title", JsonValue(vr.title));
            entry.emplace("extra", JsonValue(vr.extra));
            entry.emplace("members", JsonValue(vr.members));
            entry.emplace("members_online", JsonValue(vr.members_online));
            vc_obj.emplace(k, JsonValue(std::move(entry)));
        }

        JsonArray sub_arr;
        for (const auto& s : discovered_subs) {
            sub_arr.emplace_back(s);
        }

        JsonObject root;
        root.emplace("before_cursors", JsonValue(std::move(cur_obj)));
        root.emplace("verify_cache", JsonValue(std::move(vc_obj)));
        root.emplace("discovered_subs", JsonValue(std::move(sub_arr)));
        root.emplace("sub_rotation_index", JsonValue(static_cast<std::int64_t>(sub_rotation_index)));

        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        if (ofs) {
            ofs << JsonValue(std::move(root)).dump(2) << '\n';
        }
    }
};

struct ScanTarget {
    std::string key;
    std::string label;
    std::string query;
    std::string subreddit;
};

void seed_telegram_subreddits(
    IHttpClient& http,
    const AutoOptions& options,
    PersistedState& state) {
    if (!state.discovered_subs.empty()) return;

    AdaptiveThrottle throttle(options.base_options.request_delay_ms, 8000);
    std::set<std::string> seen;
    for (const auto& s : state.discovered_subs) {
        seen.insert(to_lower_ascii(s));
    }

    struct CandidateSub {
        std::string name;
        std::int64_t num_comments = 0;
    };
    std::vector<CandidateSub> collected;

    const std::vector<std::string> prefixes = {"telegram"};
    for (const auto& prefix : prefixes) {
        if (options.stop_flag && options.stop_flag->load()) break;
        throttle.before_request();
        std::string url =
            "https://arctic-shift.photon-reddit.com/api/subreddits/search?subreddit_prefix=" +
            url_encode(prefix) + "&limit=50";
        HttpResponse resp = http.get(url);
        throttle.record_response(resp);
        if (!resp.ok()) continue;

        try {
            JsonValue parsed = JsonValue::parse(resp.body);
            const JsonValue& data = parsed.get("data");
            if (!data.is_array()) continue;
            for (const auto& item : data.as_array()) {
                const std::string& dname = item.get("display_name").as_string();
                if (dname.empty()) continue;
                std::string low_name = to_lower_ascii(dname);
                if (low_name.find("telegram") == std::string::npos) continue;
                std::int64_t nc = 1;
                if (item.contains("_meta") && item.get("_meta").contains("num_comments")) {
                    nc = item.get("_meta").get("num_comments").as_int(0);
                }
                if (nc <= 0) continue;
                if (seen.insert(low_name).second) {
                    collected.push_back({dname, nc});
                }
            }
        } catch (const JsonParseError&) {}
    }

    std::sort(collected.begin(), collected.end(),
              [](const CandidateSub& a, const CandidateSub& b) {
                  return a.num_comments > b.num_comments;
              });
    for (const auto& c : collected) {
        state.discovered_subs.push_back(c.name);
        if (state.discovered_subs.size() >= 16) break;
    }
}

}  // namespace

std::vector<std::string> AutoRunner::load_list_file(const std::string& path) {
    std::vector<std::string> items;
    if (path.empty()) return items;
    std::ifstream ifs(path);
    if (!ifs) {
        throw std::runtime_error("Failed to open list file: " + path);
    }
    std::string line;
    std::set<std::string> seen;
    while (std::getline(ifs, line)) {
        std::string cleaned = trim_ascii(line);
        if (cleaned.empty() || cleaned[0] == '#') continue;
        if (seen.insert(to_lower_ascii(cleaned)).second) {
            items.push_back(std::move(cleaned));
        }
    }
    return items;
}

AutoRunner::AutoRunner(IHttpClient& http) : http_(http) {}

AutoSummary AutoRunner::run(
    const AutoOptions& options,
    const BatchResultCallback& on_batch) {
    AutoSummary summary;
    PersistedState state;
    if (options.use_state && !options.state_file.empty()) {
        state.load(options.state_file);
    }

    std::vector<std::string> keywords = options.keywords;
    for (const auto& k : load_list_file(options.keywords_file)) {
        keywords.push_back(k);
    }

    std::vector<std::string> subreddits = options.subreddits;
    for (const auto& s : load_list_file(options.subreddits_file)) {
        subreddits.push_back(s);
    }

    bool first_write = true;
    std::set<std::string> seen_saved_urls;
    RedditScraper scraper(http_);

    int cycle = 0;
    while (options.cycles == 0 || cycle < options.cycles) {
        if (options.stop_flag && options.stop_flag->load()) break;
        ++cycle;

        std::vector<ScanTarget> targets;
        for (const auto& kw : keywords) {
            targets.push_back({"kw:" + to_lower_ascii(kw), "keyword \"" + kw + "\"", kw, ""});
        }
        for (const auto& sub : subreddits) {
            targets.push_back({"sub:" + to_lower_ascii(sub), "r/" + sub, "", sub});
        }

        if (options.autonomous_discovery || targets.empty()) {
            seed_telegram_subreddits(http_, options, state);
            // Always scan a slice of the global all-Reddit comment stream
            targets.push_back({"__global__", "all-Reddit comment stream", "", ""});

            // Rotate through discovered Telegram-active / hot subreddits (up to 4 per cycle)
            if (!state.discovered_subs.empty()) {
                std::size_t batch = std::min<std::size_t>(4, state.discovered_subs.size());
                for (std::size_t i = 0; i < batch; ++i) {
                    std::size_t idx = (state.sub_rotation_index + i) % state.discovered_subs.size();
                    const std::string& sub = state.discovered_subs[idx];
                    targets.push_back({"sub:" + to_lower_ascii(sub), "auto r/" + sub, "", sub});
                }
                state.sub_rotation_index =
                    (state.sub_rotation_index + batch) % state.discovered_subs.size();
            }
        }

        for (const auto& target : targets) {
            if (options.stop_flag && options.stop_flag->load()) break;

            ScrapeOptions opts = options.base_options;
            opts.query = target.query;
            opts.subreddits.clear();
            if (!target.subreddit.empty()) {
                opts.subreddits.push_back(target.subreddit);
            }
            opts.shared_verify_cache = &state.verify_cache;
            opts.stop_flag = options.stop_flag;

            auto cur_it = state.before_cursors.find(target.key);
            if (cur_it != state.before_cursors.end() && cur_it->second > 0) {
                opts.archive_before_ts = cur_it->second;
            }

            ScrapeReport report = scraper.search(opts);
            ++summary.targets_scanned;
            summary.total_posts_scanned += report.posts_scanned;
            summary.total_comments_scanned += report.comments_scanned;
            for (const auto& w : report.warnings) {
                summary.warnings.push_back(w);
            }

            // Advance backward cursor if we scanned a full batch; reset to 0 when we hit history end
            // so the next cycle catches fresh comments from the top.
            if (report.next_before_ts > 0 && report.comments_scanned >= opts.max_pages * 100) {
                state.before_cursors[target.key] = report.next_before_ts;
            } else {
                state.before_cursors[target.key] = 0;
            }

            // Pivot into any subreddit where Telegram candidate links appeared during global stream
            if (options.autonomous_discovery) {
                std::set<std::string> known;
                for (const auto& s : state.discovered_subs) known.insert(to_lower_ascii(s));
                for (const auto& cand_sub : report.candidate_subreddits) {
                    if (known.insert(to_lower_ascii(cand_sub)).second &&
                        state.discovered_subs.size() < 64) {
                        state.discovered_subs.push_back(cand_sub);
                    }
                }
            }

            int added = 0;
            if (!options.output_file.empty()) {
                bool do_overwrite = options.overwrite_output && first_write;
                added = write_results_file(options.output_file, report, do_overwrite);
                first_write = false;
            }
            summary.total_new_links_saved += added;
            for (const auto& r : report.results) {
                if (seen_saved_urls.insert(r.telegram_url).second) {
                    summary.new_results.push_back(r);
                }
            }

            if (options.use_state && !options.state_file.empty()) {
                state.save(options.state_file);
            }

            if (on_batch) {
                on_batch(cycle, target.label, report, added);
            }
        }

        ++summary.cycles_completed;
        if (options.cycles != 0 && cycle >= options.cycles) break;
        if (options.stop_flag && options.stop_flag->load()) break;

        if (options.interval_sec > 0) {
            int total_ms = options.interval_sec * 1000;
            for (int slept = 0; slept < total_ms; slept += 250) {
                if (options.stop_flag && options.stop_flag->load()) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(std::min(250, total_ms - slept)));
            }
        }
    }

    if (options.use_state && !options.state_file.empty()) {
        state.save(options.state_file);
    }
    return summary;
}

}  // namespace link_scraper
