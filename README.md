# Link Scraper (C++20)

A C++20 CLI tool and library that searches Reddit posts and nested comment trees for Telegram **group** links matching a keyword or name, deobfuscates links disguised to evade Reddit's anti-link filters, and verifies targets so **only group links** are returned.

## Features

- **Reddit Search & Comment Tree Crawling**: Queries Reddit search JSON endpoints (globally or scoped to subreddits) and recursively walks nested `t1` comment trees.
- **Link Deobfuscation Engine**:
  - `hxxp://` / `hxxps://` / `h**p://` scheme fixes
  - `[dot]`, `(dot)`, `{dot}`, `dot`, `[slash]`, `(slash)`, `[plus]` replacements
  - Spaced domains and paths (`t . me / +AbCdEf`)
  - Reddit markdown escaping (`t\.me/\+AbCd\_Ef`)
  - Zero-width / invisible Unicode stripping (`U+200B`, `U+200C`, `U+200D`, `U+FEFF`, etc.)
  - Fullwidth & Cyrillic homoglyph normalization
  - HTML entity and URL percent-decoding
  - Base64 (including URL-safe & nested), Hex, ROT13, and reversed-string decoding
  - `tg://join?invite=...`, `tg://resolve?domain=...`, partial `joinchat/...`, and contextual `+invite` / `@handle` extraction
- **Group-Only Filtering**:
  - Statically filters out `/s/` channel previews, `/c/` private post links, message ID links, `?start=` bot links, and Telegram reserved paths.
  - Live-verifies candidate `t.me` preview pages (`tgme_page_extra` / `tgme_action_button_new`) to accept **groups** (`members` / `Join Group`) and exclude **channels** (`subscribers`), **users/bots** (`@handle` / `Send Message`), and **expired** invites.

## Build (Windows / MSVC + CMake)

```powershell
cmake -S . -B build -G Ninja
cmake --build build
ctest --test-dir build --output-on-failure
```

## Usage

By default (`--source auto`), `link_scraper` uses **Arctic Shift** (`arctic-shift.photon-reddit.com`) exclusively without requiring any Reddit API keys. If `REDDIT_CLIENT_ID` and `REDDIT_CLIENT_SECRET` are set, it uses `oauth.reddit.com`.

All matched group links are automatically **appended** to `output.txt` across runs (deduplicating already-saved links; pass `--overwrite` to reset it, or `-o` for a custom `.txt`, `.csv`, or `.json` path) with `link`, `members`, and `members online`.

```powershell
# Autonomous continuous hunting mode: discovers Telegram-active subreddits + sweeps global Reddit
# comments + pivots into hot subreddits, appending every verified group to output.txt until Ctrl+C
.\build\link_scraper.exe --auto -v

# Batch scan a list of keywords/names from keywords.txt (one per line) and keep watching
.\build\link_scraper.exe --keywords-file keywords.txt --watch -v

# Keyword search: automatically discovers matching subreddits (e.g. r/Anna_Shumatepics, r/annashumateeeee)
# and scans all comments inside those subreddits
.\build\link_scraper.exe "anna shumate" -v

# Customize how many matching subreddits (--max-subreddits) and comment pages (--max-pages) to scan
.\build\link_scraper.exe "anna shumate" --max-subreddits 10 --max-pages 50 -v

# Scan ALL of Reddit for any Telegram group links without a keyword filter
.\build\link_scraper.exe --global --max-pages 50 -v

# Save results to a custom CSV or JSON file
.\build\link_scraper.exe -q "python" -r TelegramGroups --include-posts -o groups.csv
.\build\link_scraper.exe -q "python" -r TelegramGroups --include-posts -o groups.json

# Focus on comments: default scans up to 20 comment pages (2,000 comments); raise with --max-pages
.\build\link_scraper.exe -r InfluencerNSFW_global --max-pages 50 -v

# Query Arctic Shift specifically on a subreddit with a keyword
.\build\link_scraper.exe -q "python" -r TelegramGroups --include-posts -v

# Search multiple subreddits and output JSON
.\build\link_scraper.exe -q "c++" -r cpp -r TelegramGroups -n 10 --json

# Optional: use official Reddit OAuth2 (oauth.reddit.com)
$env:REDDIT_CLIENT_ID = "your_client_id"
$env:REDDIT_CLIENT_SECRET = "your_client_secret"
.\build\link_scraper.exe "c++ programming" -v

# Offline / fast heuristic mode (skip live t.me verification)
.\build\link_scraper.exe "machine learning" --no-verify

# Scan a saved Reddit JSON payload
.\build\link_scraper.exe --input-file tests/sample_reddit_thread.json -q "C++" --no-verify -v
```
