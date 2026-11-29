#pragma once

#include "link_scraper/http_client.hpp"
#include "link_scraper/reddit_scraper.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace link_scraper {

struct AutoOptions {
    ScrapeOptions base_options;
    std::vector<std::string> keywords;
    std::vector<std::string> subreddits;
    std::string keywords_file;
    std::string subreddits_file;
    std::string output_file = "output.txt";
    bool overwrite_output = false;
    std::string state_file = "scraper_state.json";
    bool use_state = true;
    bool autonomous_discovery = false;  // Discover Telegram-active subs + global stream + hot-sub pivoting
    int cycles = 1;                     // 0 = run continuously until stop_flag
    int interval_sec = 15;              // Pause between cycles when cycles != 1
    const std::atomic<bool>* stop_flag = nullptr;
};

struct AutoSummary {
    int cycles_completed = 0;
    int targets_scanned = 0;
    int total_posts_scanned = 0;
    int total_comments_scanned = 0;
    int total_new_links_saved = 0;
    std::vector<GroupLinkResult> new_results;
    std::vector<std::string> warnings;
};

using BatchResultCallback = std::function<void(
    int cycle,
    std::string_view target_label,
    const ScrapeReport& report,
    int newly_saved_count)>;

class AutoRunner {
public:
    explicit AutoRunner(IHttpClient& http);

    AutoSummary run(
        const AutoOptions& options,
        const BatchResultCallback& on_batch = {});

    // Helper: loads non-empty, non-comment (#) trimmed lines from a text file.
    static std::vector<std::string> load_list_file(const std::string& path);

private:
    IHttpClient& http_;
};

}  // namespace link_scraper
