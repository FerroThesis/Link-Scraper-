#include "link_scraper/auto_runner.hpp"
#include "link_scraper/http_client.hpp"
#include "link_scraper/json.hpp"
#include "link_scraper/output_writer.hpp"
#include "link_scraper/reddit_scraper.hpp"
#include "link_scraper/telegram_classifier.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

namespace {

std::atomic<bool> g_stop_requested{false};

void signal_handler(int) {
    g_stop_requested.store(true);
}

#ifdef _WIN32
BOOL WINAPI console_ctrl_handler(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT || ctrl_type == CTRL_CLOSE_EVENT) {
        g_stop_requested.store(true);
        return TRUE;
    }
    return FALSE;
}
#endif

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options] [keyword]\n\n"
              << "Search Reddit posts and comments for Telegram group links (including obfuscated links).\n"
              << "Provide a keyword, -r <subreddit>, --auto, --keywords-file, or --input-file.\n\n"
              << "Options:\n"
              << "  -q, --query <keyword>       Keyword or group name to search for\n"
              << "  -r, --subreddit <name>      Restrict search to a subreddit (repeatable; omit to scan all of Reddit)\n"
              << "      --global, --all         Scan all of Reddit without a keyword filter\n"
              << "      --auto                  Autonomous mode: continuously discover subreddits & hunt links\n"
              << "      --watch                 Keep repeating search cycles continuously (until Ctrl+C or --cycles)\n"
              << "      --keywords <csv>        Comma-separated keywords/names to search automatically\n"
              << "      --keywords-file <path>  File with one keyword/name per line (auto-loaded if keywords.txt exists)\n"
              << "      --subreddits-file <p>   File with one subreddit per line to scan automatically\n"
              << "      --cycles <n>            Number of cycles in --auto/--watch mode (0 = unlimited)\n"
              << "      --interval <sec>        Seconds to pause between cycles (default: 15)\n"
              << "      --state-file <path>     State file for cursors & cache (default: scraper_state.json)\n"
              << "      --no-state              Disable loading/saving scraper_state.json\n"
              << "  -o, --output <path>         Output file path (default: output.txt; appends new results)\n"
              << "      --overwrite             Overwrite output file instead of appending\n"
              << "  -s, --sort <mode>           Sort: relevance, top, new, comments (default: relevance)\n"
              << "  -t, --time <window>         Time filter: hour, day, week, month, year, all (default: all)\n"
              << "  -p, --max-posts <n>         Max Reddit threads to crawl comments from (default: 20)\n"
              << "      --max-pages <n>         Max comment pages of 100 items to scan (default: 20 = 2,000 comments)\n"
              << "      --max-subreddits <n>    Max matching subreddits to scan in keyword mode (default: 6)\n"
              << "      --include-posts         Also scan archive post pages in subreddit-only mode\n"
              << "      --include-directories   Also search r/TelegramGroups, r/Telegram, r/TelegramChannels in global mode\n"
              << "  -n, --limit <n>             Max group links to return (default: 25)\n"
              << "      --no-verify             Skip live t.me group verification (use static filters only)\n"
              << "      --include-unverified    Keep links whose t.me preview type is unknown\n"
              << "      --delay-ms <n>          Delay between API requests in ms (default: 500)\n"
              << "      --source <mode>         Source: auto (Arctic Shift), arctic-shift, reddit (default: auto)\n"
              << "      --client-id <id>        Reddit OAuth2 client ID (or REDDIT_CLIENT_ID env var)\n"
              << "      --client-secret <sec>   Reddit OAuth2 client secret (or REDDIT_CLIENT_SECRET)\n"
              << "      --token <bearer>        Pre-acquired Reddit OAuth2 bearer token (or REDDIT_BEARER_TOKEN)\n"
              << "      --input-file <path>     Scan a local Reddit JSON file instead of querying Reddit\n"
              << "      --no-progress           Disable terminal percentage progress bar\n"
              << "      --json                  Output results as JSON to stdout\n"
              << "  -v, --verbose               Show snippets, Reddit sources, and deobfuscation method\n"
              << "  -h, --help                  Show this help message\n";
}

std::string read_file_to_string(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        throw std::runtime_error("Failed to open input file: " + path);
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

std::string format_count(int value) {
    return value >= 0 ? std::to_string(value) : "N/A";
}

void print_result_item(
    std::size_t index,
    const link_scraper::GroupLinkResult& r,
    bool verbose) {
    std::cout << index << ". " << r.telegram_url
              << " | members: " << format_count(r.members)
              << " | members online: " << format_count(r.members_online);
    if (!r.group_title.empty()) {
        std::cout << "  [" << r.group_title << "]";
    }
    std::cout << "\n";

    if (verbose) {
        std::cout << "   Type: " << link_scraper::to_string(r.entity_type)
                  << " | Method: " << r.deobfuscation_method
                  << " | Raw: " << r.raw_match << "\n";
        if (!r.reddit_subreddit.empty() || !r.reddit_post_title.empty()) {
            std::cout << "   Reddit (" << r.reddit_source_type << "): r/"
                      << r.reddit_subreddit << " - " << r.reddit_post_title << "\n";
        }
        if (!r.reddit_permalink.empty()) {
            std::cout << "   Source: " << r.reddit_permalink << "\n";
        }
        if (!r.matched_snippet.empty()) {
            std::cout << "   Snippet: " << r.matched_snippet << "\n";
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);
#endif
    std::signal(SIGINT, signal_handler);

    link_scraper::ScrapeOptions options;
    if (const char* cid = std::getenv("REDDIT_CLIENT_ID")) options.reddit_client_id = cid;
    if (const char* csec = std::getenv("REDDIT_CLIENT_SECRET")) options.reddit_client_secret = csec;
    if (const char* tok = std::getenv("REDDIT_BEARER_TOKEN")) options.reddit_bearer_token = tok;

    link_scraper::AutoOptions auto_opts;
    std::string input_file;
    std::string output_file = "output.txt";
    bool overwrite_output = false;
    bool json_output = false;
    bool verbose = false;
    bool show_progress = true;
    bool global_scan = false;
    bool auto_mode = false;
    bool watch_mode = false;
    int cycles_override = -1;
    std::vector<std::string> positional;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto need_val = [&](const std::string& flag) -> std::string {
            if (i + 1 >= argc) {
                throw std::runtime_error("Missing value for argument: " + flag);
            }
            return argv[++i];
        };

        try {
            if (arg == "-h" || arg == "--help") {
                print_usage(argv[0]);
                return 0;
            } else if (arg == "-q" || arg == "--query") {
                options.query = need_val(arg);
            } else if (arg == "-r" || arg == "--subreddit") {
                options.subreddits.push_back(need_val(arg));
            } else if (arg == "-o" || arg == "--output") {
                output_file = need_val(arg);
            } else if (arg == "--overwrite") {
                overwrite_output = true;
            } else if (arg == "--auto") {
                auto_mode = true;
            } else if (arg == "--watch") {
                watch_mode = true;
            } else if (arg == "--keywords") {
                std::stringstream ss(need_val(arg));
                std::string item;
                while (std::getline(ss, item, ',')) {
                    std::size_t s = 0;
                    while (s < item.size() && std::isspace(static_cast<unsigned char>(item[s]))) ++s;
                    std::size_t e = item.size();
                    while (e > s && std::isspace(static_cast<unsigned char>(item[e - 1]))) --e;
                    if (e > s) auto_opts.keywords.push_back(item.substr(s, e - s));
                }
            } else if (arg == "--keywords-file") {
                auto_opts.keywords_file = need_val(arg);
            } else if (arg == "--subreddits-file") {
                auto_opts.subreddits_file = need_val(arg);
            } else if (arg == "--cycles") {
                cycles_override = std::stoi(need_val(arg));
            } else if (arg == "--interval") {
                auto_opts.interval_sec = std::stoi(need_val(arg));
            } else if (arg == "--state-file") {
                auto_opts.state_file = need_val(arg);
            } else if (arg == "--no-state") {
                auto_opts.use_state = false;
            } else if (arg == "-s" || arg == "--sort") {
                options.sort = need_val(arg);
            } else if (arg == "-t" || arg == "--time") {
                options.time_filter = need_val(arg);
            } else if (arg == "-p" || arg == "--max-posts") {
                options.max_posts = std::stoi(need_val(arg));
            } else if (arg == "--max-pages" || arg == "--pages") {
                options.max_pages = std::stoi(need_val(arg));
            } else if (arg == "--max-subreddits") {
                options.max_subreddits = std::stoi(need_val(arg));
            } else if (arg == "--include-posts") {
                options.include_posts = true;
            } else if (arg == "--include-directories") {
                options.include_directories = true;
            } else if (arg == "-n" || arg == "--limit") {
                options.max_results = std::stoi(need_val(arg));
            } else if (arg == "--no-verify") {
                options.verify_groups = false;
            } else if (arg == "--include-unverified") {
                options.include_unverified = true;
            } else if (arg == "--delay-ms") {
                options.request_delay_ms = std::stoi(need_val(arg));
            } else if (arg == "--source") {
                options.source = need_val(arg);
            } else if (arg == "--client-id") {
                options.reddit_client_id = need_val(arg);
            } else if (arg == "--client-secret") {
                options.reddit_client_secret = need_val(arg);
            } else if (arg == "--token") {
                options.reddit_bearer_token = need_val(arg);
            } else if (arg == "--input-file") {
                input_file = need_val(arg);
            } else if (arg == "--no-progress") {
                show_progress = false;
            } else if (arg == "--global" || arg == "--all") {
                global_scan = true;
            } else if (arg == "--json") {
                json_output = true;
            } else if (arg == "-v" || arg == "--verbose") {
                verbose = true;
            } else if (!arg.empty() && arg[0] == '-') {
                std::cerr << "Unknown option: " << arg << "\n";
                print_usage(argv[0]);
                return 1;
            } else {
                positional.push_back(arg);
            }
        } catch (const std::exception& ex) {
            std::cerr << "Argument error: " << ex.what() << "\n";
            return 1;
        }
    }

    if (options.query.empty() && !positional.empty()) {
        for (std::size_t i = 0; i < positional.size(); ++i) {
            if (i > 0) options.query.push_back(' ');
            options.query.append(positional[i]);
        }
    }

    bool use_auto_runner = auto_mode || watch_mode ||
                           !auto_opts.keywords.empty() ||
                           !auto_opts.keywords_file.empty() ||
                           !auto_opts.subreddits_file.empty();

    if (auto_mode && auto_opts.keywords_file.empty() &&
        std::filesystem::exists("keywords.txt")) {
        auto_opts.keywords_file = "keywords.txt";
    }

    if (options.query.empty() && options.subreddits.empty() &&
        input_file.empty() && !global_scan && !use_auto_runner) {
        print_usage(argv[0]);
        return 1;
    }

    std::size_t last_progress_len = 0;
    bool progress_active = show_progress && !json_output;
    if (progress_active) {
        options.on_progress = [&](int percent, std::string_view stage) {
            int pct = std::clamp(percent, 0, 100);
            constexpr int kBarWidth = 20;
            int filled = (pct * kBarWidth) / 100;
            std::ostringstream line;
            line << '[';
            for (int b = 0; b < kBarWidth; ++b) {
                line << (b < filled ? '#' : '-');
            }
            line << "] " << std::setw(3) << pct << "%  " << stage;
            std::string s = line.str();
            if (s.size() < last_progress_len) {
                s.append(last_progress_len - s.size(), ' ');
            }
            last_progress_len = s.size();
            std::cerr << '\r' << s << std::flush;
            if (pct >= 100) {
                std::cerr << '\n' << std::flush;
                last_progress_len = 0;
            }
        };
    }

    options.stop_flag = &g_stop_requested;
    link_scraper::WinHttpClient http;

    if (use_auto_runner && input_file.empty()) {
        auto_opts.base_options = options;
        if (!options.query.empty()) {
            auto_opts.keywords.push_back(options.query);
            auto_opts.base_options.query.clear();
        }
        auto_opts.subreddits = options.subreddits;
        auto_opts.base_options.subreddits.clear();
        auto_opts.output_file = output_file;
        auto_opts.overwrite_output = overwrite_output;
        auto_opts.autonomous_discovery = auto_mode ||
                                         (auto_opts.keywords.empty() &&
                                          auto_opts.subreddits.empty() &&
                                          auto_opts.keywords_file.empty() &&
                                          auto_opts.subreddits_file.empty());
        auto_opts.stop_flag = &g_stop_requested;
        if (cycles_override >= 0) {
            auto_opts.cycles = cycles_override;
        } else {
            auto_opts.cycles = (auto_mode || watch_mode) ? 0 : 1;
        }

        if (!json_output) {
            std::cout << "Auto-scraper started"
                      << (auto_opts.cycles == 0 ? " (continuous mode; press Ctrl+C to stop)" : "")
                      << " | Output: " << output_file << "\n\n";
        }

        link_scraper::AutoRunner runner(http);
        std::size_t running_idx = 0;
        link_scraper::AutoSummary summary;
        try {
            summary = runner.run(auto_opts, [&](
                int cycle,
                std::string_view target_label,
                const link_scraper::ScrapeReport& rep,
                int newly_saved) {
                if (json_output) return;
                if (progress_active && last_progress_len > 0) {
                    std::cerr << '\n';
                    last_progress_len = 0;
                }
                std::cout << "[Cycle " << cycle << " | " << target_label << "] "
                          << "comments: " << rep.comments_scanned
                          << ", posts: " << rep.posts_scanned
                          << ", groups: " << rep.results.size()
                          << " (saved +" << newly_saved << " new to " << output_file << ")\n";
                for (const auto& r : rep.results) {
                    ++running_idx;
                    print_result_item(running_idx, r, verbose);
                }
                if (verbose && !rep.warnings.empty()) {
                    for (const auto& w : rep.warnings) {
                        std::cout << "   [warn] " << w << "\n";
                    }
                }
                std::cout << std::flush;
            });
        } catch (const std::exception& ex) {
            if (progress_active && last_progress_len > 0) std::cerr << '\n';
            std::cerr << "Error: " << ex.what() << "\n";
            return 1;
        }

        if (json_output) {
            link_scraper::ScrapeReport combined;
            combined.query = options.query;
            combined.posts_scanned = summary.total_posts_scanned;
            combined.comments_scanned = summary.total_comments_scanned;
            combined.results = std::move(summary.new_results);
            combined.warnings = std::move(summary.warnings);
            std::cout << link_scraper::build_json_report(combined).dump(2) << '\n';
            return 0;
        }

        std::cout << "\nFinished " << summary.cycles_completed << " cycle(s), "
                  << summary.targets_scanned << " target(s), "
                  << summary.total_comments_scanned << " comment(s), "
                  << summary.total_new_links_saved << " new group link(s) saved to "
                  << output_file << ".\n";
        return 0;
    }

    link_scraper::RedditScraper scraper(http);
    link_scraper::ScrapeReport report;
    int appended_count = 0;

    try {
        if (!input_file.empty()) {
            std::string raw = read_file_to_string(input_file);
            auto parsed = link_scraper::JsonValue::parse(raw);
            report = scraper.scan_json(parsed, options);
        } else {
            report = scraper.search(options);
        }
        appended_count = link_scraper::write_results_file(output_file, report, overwrite_output);
    } catch (const std::exception& ex) {
        if (progress_active && last_progress_len > 0) {
            std::cerr << '\n';
        }
        std::cerr << "Error: " << ex.what() << "\n";
        return 1;
    }

    if (json_output) {
        std::cout << link_scraper::build_json_report(report).dump(2) << '\n';
        return 0;
    }

    std::cout << "Query: \"" << report.query << "\"\n";
    if (!report.discovered_subreddits.empty()) {
        std::cout << "Matched subreddits (" << report.discovered_subreddits.size() << "): ";
        for (std::size_t i = 0; i < report.discovered_subreddits.size(); ++i) {
            if (i > 0) std::cout << ", ";
            std::cout << "r/" << report.discovered_subreddits[i];
        }
        std::cout << "\n";
    }
    std::cout << "Scanned " << report.posts_scanned << " post(s) and "
              << report.comments_scanned << " comment(s) | "
              << "Candidates: " << report.raw_candidates_found
              << " | Filtered non-groups: " << report.filtered_non_group
              << " | Group links returned: " << report.results.size() << "\n";
    std::cout << "Output file: " << output_file
              << " (" << (overwrite_output ? "wrote " : "added ") << appended_count << " new)\n\n";

    if (report.results.empty()) {
        std::cout << "No matching Telegram group links found.\n";
    } else {
        for (std::size_t i = 0; i < report.results.size(); ++i) {
            print_result_item(i + 1, report.results[i], verbose);
        }
    }

    if (verbose && !report.warnings.empty()) {
        std::cout << "\nWarnings:\n";
        for (const auto& w : report.warnings) {
            std::cout << "  - " << w << "\n";
        }
    }

    return 0;
}
