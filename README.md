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

```powershell
# Optional: configure Reddit OAuth2 app credentials for oauth.reddit.com
$env:REDDIT_CLIENT_ID = "your_client_id"
$env:REDDIT_CLIENT_SECRET = "your_client_secret"

# Search Reddit for Telegram groups matching "c++ programming"
.\build\link_scraper.exe "c++ programming" -v

# Restrict to a specific subreddit and return JSON
.\build\link_scraper.exe -q "rust" -r TelegramGroups -r rust --json

# Query Arctic Shift indexed Reddit archives directly
.\build\link_scraper.exe -q "python" -r TelegramGroups --source arctic-shift -v

# Offline / fast heuristic mode (skip live t.me verification)
.\build\link_scraper.exe "machine learning" --no-verify

# Scan a saved Reddit JSON payload
.\build\link_scraper.exe --input-file thread.json -q "python" --no-verify
```
