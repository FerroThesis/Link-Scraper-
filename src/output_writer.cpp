#include "link_scraper/output_writer.hpp"

#include <cctype>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>

namespace link_scraper {

namespace {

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

std::string format_count(int value) {
    return value >= 0 ? std::to_string(value) : "N/A";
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

std::string read_file_bytes(const std::string& path) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) {
        throw std::runtime_error("Failed to open file: " + path);
    }
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

}  // namespace

JsonValue build_json_report(const ScrapeReport& report) {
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

int write_results_file(
    const std::string& path,
    const ScrapeReport& report,
    bool overwrite) {
    namespace fs = std::filesystem;
    bool file_has_content = !overwrite && fs::exists(path) && fs::file_size(path) > 0;

    if (ends_with_ci(path, ".json")) {
        JsonValue new_root = build_json_report(report);
        if (file_has_content) {
            try {
                std::string existing_raw = read_file_bytes(path);
                JsonValue old_root = JsonValue::parse(existing_raw);
                const auto& old_results = old_root.get("results").as_array();
                JsonArray merged = old_results;
                std::set<std::string> seen_urls;
                for (const auto& item : old_results) {
                    const std::string& u = item.get("telegram_url").as_string();
                    if (!u.empty()) seen_urls.insert(u);
                }
                int added = 0;
                for (const auto& item : new_root.get("results").as_array()) {
                    const std::string& u = item.get("telegram_url").as_string();
                    if (!u.empty() && seen_urls.insert(u).second) {
                        merged.push_back(item);
                        ++added;
                    }
                }
                JsonObject obj = new_root.as_object();
                obj.insert_or_assign("results", JsonValue(std::move(merged)));
                std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
                if (!ofs) throw std::runtime_error("Failed to open output file for writing: " + path);
                ofs << JsonValue(std::move(obj)).dump(2) << '\n';
                return added;
            } catch (const JsonParseError&) {
                // Fall back to fresh write if existing file is invalid JSON
            }
        }
        std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
        if (!ofs) throw std::runtime_error("Failed to open output file for writing: " + path);
        ofs << new_root.dump(2) << '\n';
        return static_cast<int>(report.results.size());
    }

    bool is_csv = ends_with_ci(path, ".csv");
    std::set<std::string> existing_links;
    bool needs_leading_newline = false;
    if (file_has_content) {
        std::string existing = read_file_bytes(path);
        needs_leading_newline = !existing.empty() && existing.back() != '\n';
        std::istringstream iss(existing);
        std::string line;
        while (std::getline(iss, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            std::string first_col;
            if (is_csv) {
                auto comma = line.find(',');
                first_col = (comma == std::string::npos) ? line : line.substr(0, comma);
                if (first_col.size() >= 2 && first_col.front() == '"' && first_col.back() == '"') {
                    first_col = first_col.substr(1, first_col.size() - 2);
                }
            } else {
                auto sep = line.find(" | ");
                first_col = (sep == std::string::npos) ? line : line.substr(0, sep);
            }
            if (!first_col.empty() && first_col != "link") {
                existing_links.insert(first_col);
            }
        }
    }

    std::ofstream ofs(
        path,
        std::ios::binary | (file_has_content ? std::ios::app : std::ios::trunc));
    if (!ofs) {
        throw std::runtime_error("Failed to open output file for writing: " + path);
    }

    if (!file_has_content) {
        ofs << (is_csv ? "link,members,members_online\n" : "link | members | members online\n");
    } else if (needs_leading_newline && !report.results.empty()) {
        ofs << '\n';
    }

    int added = 0;
    for (const auto& r : report.results) {
        if (!existing_links.insert(r.telegram_url).second) {
            continue;
        }
        ++added;
        if (is_csv) {
            ofs << csv_escape(r.telegram_url) << ','
                << format_count(r.members) << ','
                << format_count(r.members_online) << '\n';
        } else {
            ofs << r.telegram_url
                << " | " << format_count(r.members)
                << " | " << format_count(r.members_online) << '\n';
        }
    }
    return added;
}

}  // namespace link_scraper
