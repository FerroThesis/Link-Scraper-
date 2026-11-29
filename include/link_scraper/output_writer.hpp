#pragma once

#include "link_scraper/json.hpp"
#include "link_scraper/reddit_scraper.hpp"

#include <string>

namespace link_scraper {

// Builds the JSON representation of a ScrapeReport.
JsonValue build_json_report(const ScrapeReport& report);

// Writes (appending by default, deduplicating by telegram_url) results to .txt, .csv, or .json.
// Returns the number of newly added links.
int write_results_file(
    const std::string& path,
    const ScrapeReport& report,
    bool overwrite = false);

}  // namespace link_scraper
