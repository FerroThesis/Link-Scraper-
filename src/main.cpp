#include "link_scraper/http_client.hpp"
#include "link_scraper/json.hpp"
#include "link_scraper/reddit_scraper.hpp"
#include "link_scraper/telegram_classifier.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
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

void print_usage(const char* prog) {
    std::cout << "Usage: " << prog << " [options] [keyword]\n\n"
              << "Search Reddit posts and comments for Telegram group links (including obfuscated links).\n"
              << "Provide a keyword, one or more -r <subreddit> flags, or --input-file.\n\n"
              << "Options:\n"
              << "  -q, --query <keyword>       Keyword or group name to search for\n"
              << "  -r, --subreddit <name>      Restrict search to a subreddit (repeatable; omit to scan all of Reddit)\n"
              << "      --global, --all         Scan all of Reddit without a keyword filter\n"
              << "  -o, --output <path>         Output file path (default: output.txt; supports .txt, .csv, .json)\n"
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

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

bool ends_with_ci(std::string_view s, std::string_view suffix) {
    if (s.size() < suffix.size()) return false;
    return to_lower_ascii(s.substr(s.size() - suffix.size())) == to_lower_ascii(suffix);
}

std::string csv_escape(std::string_view field) {
    bool need_quotes = field.find_first_of(",\"\r\n") != std::string_view::npos;
    if (!need_quotes) return std::string(field);
    std::string out = "\"";
    for (char c : field) {
        if (c == '"') out.push_back('"');
        out.push_back(c);
    }
    out.push_back('"');
    return out;
}

link_scraper::JsonValue build_json_report(const link_scraper::ScrapeReport& report) {
    using namespace link_scraper;
    JsonArray results_arr;
    for (const auto& r : report.results) {
        JsonObject item;
        item.emplace("telegram_url", JsonValue(r.telegram_url));
        item.emplace("members", r.members >= 0 ? JsonValue(r.members) : JsonValue(nullptr));
        item.emplace("members_online", r.members_online >= 0 ? JsonValue(r.members_online) : JsonValue(nullptr));
        item.emplace("entity_type", JsonValue(to_string(r.entity_type)));
        item.emplace("group_title", JsonValue(r.group_title));
        item.emplace("group_extra", JsonValue(r.group_extra));
        item.emplace("group_description", JsonValue(r.group_description));
        item.emplace("raw_match", JsonValue(r.raw_match));
        item.emplace("deobfuscation_method", JsonValue(r.deobfuscation_method));
        item.emplace("reddit_source_type", JsonValue(r.reddit_source_type));
        item.emplace("reddit_subreddit", JsonValue(r.reddit_subreddit));
        item.emplace("reddit_post_title", JsonValue(r.reddit_post_title));
        item.emplace("reddit_permalink", JsonValue(r.reddit_permalink));
        item.emplace("reddit_author", JsonValue(r.reddit_author));
        item.emplace("reddit_score", JsonValue(r.reddit_score));
        item.emplace("matched_snippet", JsonValue(r.matched_snippet));
        item.emplace("relevance_score", JsonValue(r.relevance_score));
        results_arr.emplace_back(std::move(item));
    }

    JsonArray warn_arr;
    for (const auto& w : report.warnings) {
        warn_arr.emplace_back(w);
    }

    JsonArray disc_arr;
    for (const auto& s : report.discovered_subreddits) {
        disc_arr.emplace_back(s);
    }

    JsonObject root;
    root.emplace("query", JsonValue(report.query));
    root.emplace("posts_scanned", JsonValue(report.posts_scanned));
    root.emplace("comments_scanned", JsonValue(report.comments_scanned));
    root.emplace("raw_candidates_found", JsonValue(report.raw_candidates_found));
    root.emplace("filtered_non_group", JsonValue(report.filtered_non_group));
    root.emplace("discovered_subreddits", JsonValue(std::move(disc_arr)));
    root.emplace("results", JsonValue(std::move(results_arr)));
    root.emplace("warnings", JsonValue(std::move(warn_arr)));

    return JsonValue(std::move(root));
}

void write_results_file(const std::string& path, const link_scraper::ScrapeReport& report) {
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs) {
        throw std::runtime_error("Failed to open output file for writing: " + path);
    }

    if (ends_with_ci(path, ".json")) {
        ofs << build_json_report(report).dump(2) << '\n';
        return;
    }

    if (ends_with_ci(path, ".csv")) {
        ofs << "link,members,members_online\n";
        for (const auto& r : report.results) {
            ofs << csv_escape(r.telegram_url) << ','
                << format_count(r.members) << ','
                << format_count(r.members_online) << '\n';
        }
        return;
    }

    ofs << "link | members | members online\n";
    for (const auto& r : report.results) {
        ofs << r.telegram_url
            << " | " << format_count(r.members)
            << " | " << format_count(r.members_online) << '\n';
    }
}

void print_json_report(const link_scraper::ScrapeReport& report) {
    std::cout << build_json_report(report).dump(2) << '\n';
}

}  // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
#endif

    link_scraper::ScrapeOptions options;
    if (const char* cid = std::getenv("REDDIT_CLIENT_ID")) options.reddit_client_id = cid;
    if (const char* csec = std::getenv("REDDIT_CLIENT_SECRET")) options.reddit_client_secret = csec;
    if (const char* tok = std::getenv("REDDIT_BEARER_TOKEN")) options.reddit_bearer_token = tok;
    std::string input_file;
    std::string output_file = "output.txt";
    bool json_output = false;
    bool verbose = false;
    bool show_progress = true;
    bool global_scan = false;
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

    if (options.query.empty() && options.subreddits.empty() && input_file.empty() && !global_scan) {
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
            }
        };
    }

    link_scraper::WinHttpClient http;
    link_scraper::RedditScraper scraper(http);
    link_scraper::ScrapeReport report;

    try {
        if (!input_file.empty()) {
            std::string raw = read_file_to_string(input_file);
            auto parsed = link_scraper::JsonValue::parse(raw);
            report = scraper.scan_json(parsed, options);
        } else {
            report = scraper.search(options);
        }
        write_results_file(output_file, report);
    } catch (const std::exception& ex) {
        if (progress_active && last_progress_len > 0) {
            std::cerr << '\n';
        }
        std::cerr << "Error: " << ex.what() << "\n";
        return 1;
    }

    if (json_output) {
        print_json_report(report);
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
    std::cout << "Output file: " << output_file << "\n\n";

    if (report.results.empty()) {
        std::cout << "No matching Telegram group links found.\n";
    } else {
        for (std::size_t i = 0; i < report.results.size(); ++i) {
            const auto& r = report.results[i];
            std::cout << (i + 1) << ". " << r.telegram_url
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
    }

    if (verbose && !report.warnings.empty()) {
        std::cout << "\nWarnings:\n";
        for (const auto& w : report.warnings) {
            std::cout << "  - " << w << "\n";
        }
    }

    return 0;
}
