#include "link_scraper/auto_runner.hpp"
#include "link_scraper/deobfuscator.hpp"
#include "link_scraper/http_client.hpp"
#include "link_scraper/json.hpp"
#include "link_scraper/output_writer.hpp"
#include "link_scraper/reddit_scraper.hpp"
#include "link_scraper/telegram_classifier.hpp"

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace link_scraper;

int g_failures = 0;

void check(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

bool contains_url(const std::vector<ExtractedLink>& links, const std::string& url) {
    for (const auto& l : links) {
        if (l.canonical_url == url) return true;
    }
    return false;
}

class MockHttpClient final : public IHttpClient {
public:
    std::map<std::string, HttpResponse> routes;
    std::map<std::string, std::vector<HttpResponse>> seq_routes;
    std::map<std::string, HttpResponse> post_routes;

    HttpResponse get(
        std::string_view url,
        const std::map<std::string, std::string>& = {}) override {
        auto seq_it = seq_routes.find(std::string(url));
        if (seq_it != seq_routes.end() && !seq_it->second.empty()) {
            HttpResponse r = seq_it->second.front();
            if (seq_it->second.size() > 1) {
                seq_it->second.erase(seq_it->second.begin());
            }
            return r;
        }
        auto it = routes.find(std::string(url));
        if (it != routes.end()) {
            return it->second;
        }
        return HttpResponse{404, "", ""};
    }

    HttpResponse post_form(
        std::string_view url,
        std::string_view,
        const std::map<std::string, std::string>& = {}) override {
        auto it = post_routes.find(std::string(url));
        if (it != post_routes.end()) {
            return it->second;
        }
        return HttpResponse{404, "", ""};
    }
};

void test_json_parser() {
    const std::string payload = R"({
        "kind": "Listing",
        "data": {
            "count": 2,
            "flag": true,
            "none": null,
            "unicode": "\u0048\u0069 \uD83D\uDE00",
            "children": [10, -3.5, "text"]
        }
    })";
    JsonValue v = JsonValue::parse(payload);
    check(v.is_object(), "JSON root should be object");
    check(v.get("kind").as_string() == "Listing", "JSON kind field");
    check(v["data"]["count"].as_int() == 2, "JSON int field");
    check(v["data"]["flag"].as_bool() == true, "JSON bool field");
    check(v["data"]["none"].is_null(), "JSON null field");
    check(v["data"]["children"].as_array().size() == 3, "JSON array size");
    std::string dumped = v.dump();
    JsonValue reparsed = JsonValue::parse(dumped);
    check(reparsed["data"]["count"].as_int() == 2, "JSON round-trip dump/parse");
}

void test_deobfuscator_variants() {
    LinkDeobfuscator deob;

    // 1. Direct links
    {
        auto res = deob.extract("Join us at https://t.me/+AbCdEfGh123456 or https://t.me/joinchat/ZzYyXx998877");
        check(contains_url(res, "https://t.me/+AbCdEfGh123456"), "Direct invite link");
        check(contains_url(res, "https://t.me/joinchat/ZzYyXx998877"), "Direct legacy joinchat link");
    }

    // 2. Bracketed / word dot & slash & hxxps obfuscation
    {
        auto res = deob.extract("Link: hxxps://t[.]me/+InviteHash98765 and t(dot)me(slash)cpp_group_chat");
        check(contains_url(res, "https://t.me/+InviteHash98765"), "hxxps + t[.]me obfuscation");
        check(contains_url(res, "https://t.me/cpp_group_chat"), "t(dot)me(slash) obfuscation");
    }

    // 3. Spaced domain / slash / plus + Reddit markdown escaping
    {
        auto res = deob.extract(R"(Try t . me / + SpaceInvite1234 and t\.me/rust\_learners)");
        check(contains_url(res, "https://t.me/+SpaceInvite1234"), "Spaced t . me / + obfuscation");
        check(contains_url(res, "https://t.me/rust_learners"), "Markdown backslash escape");
    }

    // 4. Zero-width characters & Cyrillic homoglyphs
    {
        std::string zw = "https://t" "\xE2\x80\x8B" ".m" "\xE2\x80\x8C" "e/+ZeroWidth998877";
        auto res1 = deob.extract(zw);
        check(contains_url(res1, "https://t.me/+ZeroWidth998877"), "Zero-width char stripping");

        // Cyrillic 'т' (\xD1\x82) and 'е' (\xD0\xB5) and 'м' (\xD0\xBC)
        std::string homo = "https://" "\xD1\x82" "." "\xD0\xBC\xD0\xB5" "/+Homoglyph12345";
        auto res2 = deob.extract(homo);
        check(contains_url(res2, "https://t.me/+Homoglyph12345"), "Cyrillic homoglyph normalization");
    }

    // 5. Base64 (single and double)
    {
        // "https://t.me/+Base64Invite12" -> aHR0cHM6Ly90Lm1lLytCYXNlNjRJbnZpdGUxMg==
        auto res = deob.extract("To avoid automod, decode this: aHR0cHM6Ly90Lm1lLytCYXNlNjRJbnZpdGUxMg==");
        check(contains_url(res, "https://t.me/+Base64Invite12"), "Base64 obfuscated link");
    }

    // 6. Hex encoded
    {
        // "https://t.me/hex_group_chat" -> 68747470733a2f2f742e6d652f6865785f67726f75705f63686174
        auto res = deob.extract("hex: 68747470733a2f2f742e6d652f6865785f67726f75705f63686174");
        check(contains_url(res, "https://t.me/hex_group_chat"), "Hex obfuscated link");
    }

    // 7. ROT13 encoded
    {
        // "https://t.me/+Rot13Group99" -> "uggcf://g.zr/+Ebg13Tebhc99"
        auto res = deob.extract("rot13: uggcf://g.zr/+Ebg13Tebhc99");
        check(contains_url(res, "https://t.me/+Rot13Group99"), "ROT13 obfuscated link");
    }

    // 8. Reversed string
    {
        // "https://t.me/rev_group" reversed -> "puorg_ver/em.t//:sptth"
        auto res = deob.extract("puorg_ver/em.t//:sptth");
        check(contains_url(res, "https://t.me/rev_group"), "Reversed string obfuscation");
    }

    // 9. Partial joinchat / contextual +invite / tg://
    {
        auto res = deob.extract("Search Telegram for +CtxInviteHash12345 or joinchat/PartialJoin9988 or tg://resolve?domain=tg_scheme_group");
        check(contains_url(res, "https://t.me/+CtxInviteHash12345"), "Contextual +invite hash");
        check(contains_url(res, "https://t.me/joinchat/PartialJoin9988"), "Partial joinchat/<hash>");
        check(contains_url(res, "https://t.me/tg_scheme_group"), "tg://resolve scheme");
    }

    // 10. Non-telegram domain false positive check
    {
        auto res = deob.extract("Check out https://not.me/someuser and https://chat.me/+1234567890");
        check(res.empty(), "Should not match not.me or chat.me");
    }
}

void test_group_classification() {
    LinkDeobfuscator deob;

    // Static filter checks
    {
        auto preview = deob.extract("https://t.me/s/my_news_channel");
        check(!preview.empty() && !TelegramClassifier::passes_static_group_filter(preview[0], true),
              "Reject /s/ channel preview");

        auto msg = deob.extract("https://t.me/c/123456789/42");
        check(!msg.empty() && !TelegramClassifier::passes_static_group_filter(msg[0], true),
              "Reject /c/ private message link");

        auto bot_start = deob.extract("https://t.me/helper_bot?start=ref123");
        check(!bot_start.empty() && !TelegramClassifier::passes_static_group_filter(bot_start[0], true),
              "Reject ?start= bot link");
    }

    // HTML preview classification
    const std::string group_html = R"(
        <div class="tgme_page_title"><span dir="auto">C++ Devs Hangout</span></div>
        <div class="tgme_page_extra">1 420 members, 35 online</div>
        <div class="tgme_page_description">Discuss modern C++20/23.</div>
        <a class="tgme_action_button_new" href="tg://resolve?domain=cpp_hangout">View in Telegram</a>
    )";
    auto g_res = TelegramClassifier::classify_preview_html(group_html, TelegramLinkKind::PublicHandle, "cpp_hangout");
    check(g_res.type == TelegramEntityType::Group, "Classify members HTML as Group");
    check(g_res.title == "C++ Devs Hangout", "Extract group title");
    check(g_res.members == 1420, "Parse grouped members count (1 420 -> 1420)");
    check(g_res.members_online == 35, "Parse members online count (35)");

    const std::string channel_html = R"(
        <div class="tgme_page_title"><span dir="auto">Daily Tech News</span></div>
        <div class="tgme_page_extra">54 000 subscribers</div>
        <a class="tgme_action_button_new" href="tg://resolve?domain=dailytech">View in Telegram</a>
    )";
    auto c_res = TelegramClassifier::classify_preview_html(channel_html, TelegramLinkKind::PublicHandle, "dailytech");
    check(c_res.type == TelegramEntityType::Channel, "Classify subscribers HTML as Channel");

    const std::string bot_html = R"(
        <div class="tgme_page_title"><span dir="auto">Cool Helper Bot</span></div>
        <div class="tgme_page_extra">@cool_helper_bot</div>
        <a class="tgme_action_button_new" href="tg://resolve?domain=cool_helper_bot">Send Message</a>
    )";
    auto b_res = TelegramClassifier::classify_preview_html(bot_html, TelegramLinkKind::PublicHandle, "cool_helper_bot");
    check(b_res.type == TelegramEntityType::UserOrBot, "Classify @handle + Send Message as UserOrBot");

    const std::string expired_html = R"(
        <div class="tgme_page_icon tgme_page_icon_error"></div>
        <div class="tgme_page_description">This invite link has expired.</div>
    )";
    auto e_res = TelegramClassifier::classify_preview_html(expired_html, TelegramLinkKind::PrivateInvite, "DeadHash12345");
    check(e_res.type == TelegramEntityType::InvalidOrExpired, "Classify expired invite as InvalidOrExpired");
}

void test_reddit_comment_tree_and_filtering() {
    const std::string reddit_thread_json = R"([
      {
        "kind": "Listing",
        "data": {
          "children": [
            {
              "kind": "t3",
              "data": {
                "title": "Any active C++ study Telegram groups?",
                "selftext": "Looking for a C++ group chat.",
                "url": "https://www.reddit.com/r/cpp/comments/abc123/",
                "subreddit": "cpp",
                "permalink": "/r/cpp/comments/abc123/any_active_cpp_groups/",
                "author": "op_user",
                "score": 25
              }
            }
          ]
        }
      },
      {
        "kind": "Listing",
        "data": {
          "children": [
            {
              "kind": "t1",
              "data": {
                "author": "commenter1",
                "body": "Here is our C++ study group: t[.]me/+CppGroupInvite99",
                "score": 12,
                "permalink": "/r/cpp/comments/abc123/comment/c1/",
                "replies": {
                  "kind": "Listing",
                  "data": {
                    "children": [
                      {
                        "kind": "t1",
                        "data": {
                          "author": "commenter2",
                          "body": "Also check this broadcast channel https://t.me/cpp_news_channel and bot https://t.me/cpp_helper_bot",
                          "score": 4,
                          "permalink": "/r/cpp/comments/abc123/comment/c2/",
                          "replies": ""
                        }
                      },
                      {
                        "kind": "t1",
                        "data": {
                          "author": "commenter3",
                          "body": "Obfuscated backup link (base64): aHR0cHM6Ly90Lm1lL2pvaW5jaGF0L0NwcEJhY2t1cEhhc2gx",
                          "score": 9,
                          "permalink": "/r/cpp/comments/abc123/comment/c3/",
                          "replies": ""
                        }
                      }
                    ]
                  }
                }
              }
            }
          ]
        }
      }
    ])";

    MockHttpClient mock;
    mock.routes["https://t.me/+CppGroupInvite99"] = HttpResponse{
        200,
        R"(<div class="tgme_page_title">C++ Study Group</div><div class="tgme_page_extra">310 members, 14 online</div><a class="tgme_action_button_new">Join Group</a>)",
        ""
    };
    mock.routes["https://t.me/joinchat/CppBackupHash1"] = HttpResponse{
        200,
        R"(<div class="tgme_page_title">C++ Backup Chat</div><div class="tgme_page_extra">85 members</div><a class="tgme_action_button_new">Join Group</a>)",
        ""
    };
    mock.routes["https://t.me/cpp_news_channel"] = HttpResponse{
        200,
        R"(<div class="tgme_page_title">C++ News</div><div class="tgme_page_extra">12,000 subscribers</div><a class="tgme_action_button_new">Join Channel</a>)",
        ""
    };
    mock.routes["https://t.me/cpp_helper_bot"] = HttpResponse{
        200,
        R"(<div class="tgme_page_title">C++ Bot</div><div class="tgme_page_extra">@cpp_helper_bot</div><a class="tgme_action_button_new">Send Message</a>)",
        ""
    };

    RedditScraper scraper(mock);
    ScrapeOptions opts;
    opts.query = "C++";
    opts.verify_groups = true;

    ScrapeReport report = scraper.scan_json(JsonValue::parse(reddit_thread_json), opts);

    check(report.posts_scanned == 1, "Scanned 1 post");
    check(report.comments_scanned == 3, "Scanned 3 nested comments");
    check(report.results.size() == 2, "Returned strictly 2 verified group links (channel & bot filtered out)");

    bool found_primary = false;
    bool found_backup = false;
    for (const auto& r : report.results) {
        if (r.telegram_url == "https://t.me/+CppGroupInvite99") found_primary = true;
        if (r.telegram_url == "https://t.me/joinchat/CppBackupHash1") found_backup = true;
        check(r.entity_type == TelegramEntityType::Group, "Every returned result must be a Group");
    }
    check(found_primary, "Found deobfuscated primary group invite from comment");
    check(found_backup, "Found base64-encoded backup group invite from nested reply");
}

void test_oauth_and_arctic_shift_formats() {
    // Arctic Shift flat data array format
    const std::string arctic_json = R"({
      "data": [
        {
          "subreddit": "TelegramGroups",
          "author": "arch_user",
          "body": "Join Python group: t . me / +PythonArchive99",
          "permalink": "/r/TelegramGroups/comments/xyz/comment/1/",
          "score": 7
        },
        {
          "subreddit": "TelegramGroups",
          "author": "spam_user",
          "body": "Python news channel only: https://t.me/python_broadcast",
          "permalink": "/r/TelegramGroups/comments/xyz/comment/2/",
          "score": 1
        }
      ]
    })";

    MockHttpClient mock;
    mock.routes["https://t.me/+PythonArchive99"] = HttpResponse{
        200,
        R"(<div class="tgme_page_title">Python Learners</div><div class="tgme_page_extra">500 members</div><a class="tgme_action_button_new">Join Group</a>)",
        ""
    };
    mock.routes["https://t.me/python_broadcast"] = HttpResponse{
        200,
        R"(<div class="tgme_page_title">Python Broadcast</div><div class="tgme_page_extra">9,000 subscribers</div><a class="tgme_action_button_new">Join Channel</a>)",
        ""
    };

    RedditScraper scraper(mock);
    ScrapeOptions opts;
    opts.query = "Python";
    opts.verify_groups = true;

    ScrapeReport report = scraper.scan_json(JsonValue::parse(arctic_json), opts);
    check(report.comments_scanned == 2, "Scanned 2 Arctic Shift flat comments");
    check(report.results.size() == 1, "Filtered Arctic Shift results down to 1 group link");
    if (!report.results.empty()) {
        check(report.results[0].telegram_url == "https://t.me/+PythonArchive99", "Arctic Shift group link extracted");
    }

    // OAuth2 client-credentials + oauth.reddit.com flow
    mock.post_routes["https://www.reddit.com/api/v1/access_token"] = HttpResponse{
        200,
        R"({"access_token": "mock_token_123", "token_type": "bearer"})",
        ""
    };
    mock.routes["https://oauth.reddit.com/r/TelegramGroups/search.json?q=python+telegram&restrict_sr=1&sort=relevance&t=all&limit=25&raw_json=1"] = HttpResponse{
        200,
        R"({
          "kind": "Listing",
          "data": {
            "children": [
              {
                "kind": "t3",
                "data": {
                  "title": "Python Telegram group",
                  "selftext": "t(dot)me/+OAuthPythonGrp1",
                  "url": "https://oauth.reddit.com/r/TelegramGroups/comments/111/",
                  "subreddit": "TelegramGroups",
                  "permalink": "/r/TelegramGroups/comments/111/",
                  "author": "oauth_op",
                  "score": 15
                }
              }
            ]
          }
        })",
        ""
    };
    mock.routes["https://t.me/+OAuthPythonGrp1"] = HttpResponse{
        200,
        R"(<div class="tgme_page_title">Python OAuth Group</div><div class="tgme_page_extra">210 members</div><a class="tgme_action_button_new">Join Group</a>)",
        ""
    };

    ScrapeOptions oauth_opts;
    oauth_opts.query = "python";
    oauth_opts.subreddits = {"TelegramGroups"};
    oauth_opts.reddit_client_id = "cid";
    oauth_opts.reddit_client_secret = "csec";
    oauth_opts.request_delay_ms = 0;

    ScrapeReport oauth_report = scraper.search(oauth_opts);
    check(oauth_report.results.size() == 1, "OAuth2 Reddit search returned 1 verified group link");
    if (!oauth_report.results.empty()) {
        check(oauth_report.results[0].telegram_url == "https://t.me/+OAuthPythonGrp1", "OAuth2 extracted group link");
    }

    // Comment inherits keyword context from parent t3 post title in [PostListing, CommentListing] thread JSON
    const std::string inherited_ctx_json = R"([
      {
        "kind": "Listing",
        "data": {
          "children": [
            {
              "kind": "t3",
              "data": {
                "name": "t3_p99",
                "title": "Any C++ Telegram study groups?",
                "selftext": "",
                "url": "https://www.reddit.com/r/cpp/comments/p99/",
                "subreddit": "cpp",
                "permalink": "/r/cpp/comments/p99/",
                "author": "op",
                "score": 10
              }
            }
          ]
        }
      },
      {
        "kind": "Listing",
        "data": {
          "children": [
            {
              "kind": "t1",
              "data": {
                "author": "helper",
                "body": "Join here: hxxps://t[.]me/+InheritedGroup1",
                "score": 5,
                "permalink": "/r/cpp/comments/p99/comment/1/",
                "replies": ""
              }
            }
          ]
        }
      }
    ])";
    ScrapeOptions no_verify_opts;
    no_verify_opts.query = "C++";
    no_verify_opts.verify_groups = false;
    ScrapeReport inherited_report = scraper.scan_json(JsonValue::parse(inherited_ctx_json), no_verify_opts);
    check(inherited_report.results.size() == 1, "Comment inherits keyword context from parent post title");
    if (!inherited_report.results.empty()) {
        check(inherited_report.results[0].telegram_url == "https://t.me/+InheritedGroup1",
              "Inherited context group URL matches");
    }

    // Arctic Shift post search + link_id comment crawl + PullPush fallback
    {
        MockHttpClient arch_mock;
        arch_mock.routes["https://arctic-shift.photon-reddit.com/api/posts/search?subreddit=TelegramGroups&title=python&limit=10"] = HttpResponse{
            200,
            R"({"data":[{"id":"p42","title":"Python Study Telegram Group","selftext":"","subreddit":"TelegramGroups","permalink":"/r/TelegramGroups/comments/p42/","author":"op","score":9}]})",
            ""
        };
        arch_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=TelegramGroups&body=python&limit=10"] = HttpResponse{
            200,
            R"({"data":[]})",
            ""
        };
        arch_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?link_id=p42&limit=100"] = HttpResponse{
            200,
            R"({"data":[{"id":"c42","link_id":"t3_p42","body":"Link is t(dot)me/+ArcticLinkId99","author":"commenter","score":4}]})",
            ""
        };
        arch_mock.routes["https://t.me/+ArcticLinkId99"] = HttpResponse{
            200,
            R"(<div class="tgme_page_title">Python Arctic Group</div><div class="tgme_page_extra">120 members</div><a class="tgme_action_button_new">Join Group</a>)",
            ""
        };

        RedditScraper arch_scraper(arch_mock);
        ScrapeOptions arch_opts;
        arch_opts.query = "python";
        arch_opts.subreddits = {"TelegramGroups"};
        arch_opts.source = "arctic-shift";
        arch_opts.request_delay_ms = 0;

        std::vector<int> pcts;
        arch_opts.on_progress = [&](int pct, std::string_view) {
            pcts.push_back(pct);
        };

        ScrapeReport arch_report = arch_scraper.search(arch_opts);
        check(!pcts.empty() && pcts.front() == 0 && pcts.back() == 100,
              "Progress callback starts at 0% and finishes at 100%");
        bool monotonic = true;
        for (std::size_t i = 1; i < pcts.size(); ++i) {
            if (pcts[i] < pcts[i - 1]) monotonic = false;
        }
        check(monotonic, "Progress percentages are monotonic");
        check(arch_report.results.size() == 1, "Arctic Shift post + link_id comment crawl returned 1 group link");
        if (!arch_report.results.empty()) {
            check(arch_report.results[0].telegram_url == "https://t.me/+ArcticLinkId99",
                  "Arctic Shift link_id comment extracted obfuscated group link");
            check(arch_report.results[0].reddit_post_title == "Python Study Telegram Group",
                  "Arctic Shift comment inherited post title via link_id");
            check(arch_report.results[0].members == 120, "GroupResult carries parsed members count");
            check(arch_report.results[0].members_online == -1, "GroupResult uses -1 when online count absent");
        }
    }

    // Spaceless query matching & Arctic Shift 422 fast-index fallback
    {
        MockHttpClient fb_mock;
        fb_mock.routes["https://arctic-shift.photon-reddit.com/api/posts/search?subreddit=TestSub&title=annashumate&limit=10"] = HttpResponse{
            422, R"({"data":null,"error":"Timeout"})", ""
        };
        fb_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=TestSub&body=annashumate&limit=10"] = HttpResponse{
            422, R"({"data":null,"error":"Timeout"})", ""
        };
        fb_mock.routes["https://arctic-shift.photon-reddit.com/api/posts/search?subreddit=TestSub&limit=100"] = HttpResponse{
            200,
            R"({"data":[{"id":"p777","title":"Anna Shumate discussion","selftext":"","subreddit":"TestSub","permalink":"/r/TestSub/comments/p777/","author":"op","score":3}]})",
            ""
        };
        fb_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=TestSub&limit=100"] = HttpResponse{
            200, R"({"data":[]})", ""
        };
        fb_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?link_id=p777&limit=100"] = HttpResponse{
            200,
            R"({"data":[{"id":"c777","link_id":"t3_p777","body":"t[.]me/+FallbackGroup77","author":"u1","score":2}]})",
            ""
        };
        fb_mock.routes["https://t.me/+FallbackGroup77"] = HttpResponse{
            200,
            R"(<div class="tgme_page_title">Community Group</div><div class="tgme_page_extra">90 members, 5 online</div><a class="tgme_action_button_new">Join Group</a>)",
            ""
        };

        RedditScraper fb_scraper(fb_mock);
        ScrapeOptions fb_opts;
        fb_opts.query = "annashumate";
        fb_opts.subreddits = {"TestSub"};
        fb_opts.source = "arctic-shift";
        fb_opts.request_delay_ms = 0;

        ScrapeReport fb_report = fb_scraper.search(fb_opts);
        check(fb_report.results.size() == 1, "422 fast-index fallback + spaceless match returned 1 group");
        if (!fb_report.results.empty()) {
            check(fb_report.results[0].telegram_url == "https://t.me/+FallbackGroup77",
                  "Spaceless query matched spaced post title via fast-index fallback");
            check(fb_report.results[0].members == 90 && fb_report.results[0].members_online == 5,
                  "Parsed members and online counts on fallback result");
        }
    }

    // Subreddit-only mode (no keyword query: scans subreddit for any Telegram group links)
    {
        MockHttpClient sub_mock;
        sub_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=InfluencerNSFW_global&body=t.me&limit=25"] = HttpResponse{
            200,
            R"({"data":[{"id":"c901","link_title":"Some Post","subreddit":"InfluencerNSFW_global","body":"https://t.me/+SubOnlyGroup1","author":"u1","score":5}]})",
            ""
        };
        sub_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=InfluencerNSFW_global&body=joinchat&limit=25"] = HttpResponse{
            200, R"({"data":[]})", ""
        };
        sub_mock.routes["https://arctic-shift.photon-reddit.com/api/posts/search?subreddit=InfluencerNSFW_global&limit=100"] = HttpResponse{
            200, R"({"data":[]})", ""
        };
        sub_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=InfluencerNSFW_global&limit=100"] = HttpResponse{
            200, R"({"data":[]})", ""
        };
        sub_mock.routes["https://t.me/+SubOnlyGroup1"] = HttpResponse{
            200,
            R"(<div class="tgme_page_title">Sub Only Group</div><div class="tgme_page_extra">250 members, 12 online</div><a class="tgme_action_button_new">Join Group</a>)",
            ""
        };

        RedditScraper sub_scraper(sub_mock);
        ScrapeOptions sub_opts;
        sub_opts.subreddits = {"InfluencerNSFW_global"};
        sub_opts.source = "arctic-shift";
        sub_opts.request_delay_ms = 0;

        ScrapeReport sub_report = sub_scraper.search(sub_opts);
        check(sub_report.results.size() == 1, "Subreddit-only mode returned group link without -q keyword");
        if (!sub_report.results.empty()) {
            check(sub_report.results[0].telegram_url == "https://t.me/+SubOnlyGroup1",
                  "Subreddit-only mode extracted expected URL");
        }
    }

    // Multi-page pagination (>100 items via before=created_utc)
    {
        MockHttpClient page_mock;
        // Build 100 dummy comments on page 1 so pagination continues to page 2
        std::string page1 = R"({"data":[)";
        for (int i = 0; i < 100; ++i) {
            if (i > 0) page1.push_back(',');
            page1 += R"({"id":"d)" + std::to_string(i) + R"(","created_utc":)" +
                     std::to_string(2000 - i) + R"(,"body":"nothing here","author":"u","score":1})";
        }
        page1 += "]}";

        page_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=BigSub&body=t.me&limit=25"] = HttpResponse{
            422, R"({"data":null,"error":"Timeout"})", ""
        };
        page_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=BigSub&body=joinchat&limit=25"] = HttpResponse{
            422, R"({"data":null,"error":"Timeout"})", ""
        };
        page_mock.routes["https://arctic-shift.photon-reddit.com/api/posts/search?subreddit=BigSub&limit=100"] = HttpResponse{
            200, R"({"data":[]})", ""
        };
        page_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=BigSub&limit=100"] = HttpResponse{
            200, page1, ""
        };
        page_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=BigSub&limit=100&before=1901"] = HttpResponse{
            200,
            R"({"data":[{"id":"c_page2","created_utc":1850,"body":"Group: t[.]me/+Page2Group99","author":"u2","score":3}]})",
            ""
        };
        page_mock.routes["https://t.me/+Page2Group99"] = HttpResponse{
            200,
            R"(<div class="tgme_page_title">Page 2 Group</div><div class="tgme_page_extra">450 members, 9 online</div><a class="tgme_action_button_new">Join Group</a>)",
            ""
        };

        RedditScraper page_scraper(page_mock);
        ScrapeOptions page_opts;
        page_opts.subreddits = {"BigSub"};
        page_opts.source = "arctic-shift";
        page_opts.max_pages = 3;
        page_opts.request_delay_ms = 0;

        ScrapeReport page_report = page_scraper.search(page_opts);
        check(page_report.comments_scanned == 101, "Multi-page pagination scanned 101 comments (>100)");
        check(page_report.results.size() == 1 && page_report.results[0].telegram_url == "https://t.me/+Page2Group99",
              "Multi-page pagination extracted group link from page 2");
    }

    // Global all-Reddit comment stream scan (no -r subreddit restriction)
    {
        MockHttpClient global_mock;
        global_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?limit=100"] = HttpResponse{
            200,
            R"({"data":[{"id":"g1","subreddit":"RandomSub","link_title":"Crypto chat","body":"Join t(dot)me/+GlobalCryptoGroup1","author":"u9","score":8}]})",
            ""
        };
        global_mock.routes["https://t.me/+GlobalCryptoGroup1"] = HttpResponse{
            200,
            R"(<div class="tgme_page_title">Global Crypto</div><div class="tgme_page_extra">700 members, 20 online</div><a class="tgme_action_button_new">Join Group</a>)",
            ""
        };

        RedditScraper global_scraper(global_mock);
        ScrapeOptions global_opts;
        global_opts.query = "crypto";
        global_opts.source = "arctic-shift";
        global_opts.max_pages = 1;
        global_opts.request_delay_ms = 0;

        ScrapeReport global_report = global_scraper.search(global_opts);
        check(global_report.results.size() == 1 &&
                  global_report.results[0].telegram_url == "https://t.me/+GlobalCryptoGroup1",
              "Global all-Reddit comment stream found group across arbitrary subreddit");
    }

    // AdaptiveThrottle AIMD pacing + 429 per-page retry recovery
    {
        AdaptiveThrottle throttle(500, 8000);
        HttpResponse ok_resp{200, "", ""};
        HttpResponse rl_resp{429, "", ""};
        check(throttle.record_response(rl_resp) == true, "Throttle flags 429 as rate limit");
        check(throttle.current_delay_ms() >= 1500, "Throttle backs off on 429");
        int backed_off = throttle.current_delay_ms();
        throttle.record_response(ok_resp);
        throttle.record_response(ok_resp);
        throttle.record_response(ok_resp);
        check(throttle.current_delay_ms() < backed_off, "Throttle recovers delay after consecutive OKs");

        MockHttpClient retry_mock;
        std::string p1 = R"({"data":[)";
        for (int i = 0; i < 100; ++i) {
            if (i > 0) p1.push_back(',');
            p1 += R"({"id":"r)" + std::to_string(i) + R"(","created_utc":)" +
                  std::to_string(3000 - i) + R"(,"body":"none","author":"u","score":1})";
        }
        p1 += "]}";
        retry_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=RetrySub&body=t.me&limit=25"] =
            HttpResponse{422, R"({"data":null,"error":"Timeout"})", ""};
        retry_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=RetrySub&limit=100"] =
            HttpResponse{200, p1, ""};
        retry_mock.seq_routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=RetrySub&limit=100&before=2901"] = {
            HttpResponse{429, "rate limited", ""},
            HttpResponse{200, R"({"data":[{"id":"r_p2","created_utc":2850,"body":"t[.]me/+RecoveredGroup429","author":"u2","score":4}]})", ""}
        };
        retry_mock.routes["https://t.me/+RecoveredGroup429"] = HttpResponse{
            200,
            R"(<div class="tgme_page_title">Recovered Group</div><div class="tgme_page_extra">300 members, 7 online</div><a class="tgme_action_button_new">Join Group</a>)",
            ""
        };

        RedditScraper retry_scraper(retry_mock);
        ScrapeOptions retry_opts;
        retry_opts.subreddits = {"RetrySub"};
        retry_opts.source = "arctic-shift";
        retry_opts.max_pages = 2;
        retry_opts.request_delay_ms = 0;

        ScrapeReport retry_report = retry_scraper.search(retry_opts);
        check(retry_report.comments_scanned == 101, "429 retry recovery preserved pagination and scanned 101 comments");
        check(retry_report.results.size() == 1 &&
                  retry_report.results[0].telegram_url == "https://t.me/+RecoveredGroup429",
              "429 retry recovery extracted group link from retried page 2");
    }

    // Keyword -> subreddit discovery -> comment scanning on matched subreddits
    {
        MockHttpClient disc_mock;
        disc_mock.routes["https://arctic-shift.photon-reddit.com/api/subreddits/search?subreddit_prefix=annashumate&limit=25"] = HttpResponse{
            200,
            R"({"data":[{"display_name":"annashumateeeee","title":"Anna Shumate","public_description":"","subscribers":5000,"_meta":{"num_comments":250}}]})",
            ""
        };
        disc_mock.routes["https://arctic-shift.photon-reddit.com/api/subreddits/search?subreddit_prefix=anna_shumate&limit=25"] = HttpResponse{
            200, R"({"data":[]})", ""
        };
        disc_mock.routes["https://arctic-shift.photon-reddit.com/api/subreddits/search?subreddit_prefix=anna&limit=100"] = HttpResponse{
            200,
            R"({"data":[{"display_name":"Annabananaxdddd","title":"Anna Shumate Fan Sub","public_description":"Community","subscribers":9000,"_meta":{"num_comments":400}}]})",
            ""
        };
        disc_mock.routes["https://arctic-shift.photon-reddit.com/api/subreddits/search?subreddit_prefix=shumate&limit=50"] = HttpResponse{
            200, R"({"data":[]})", ""
        };
        disc_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=annashumateeeee&limit=100"] = HttpResponse{
            200,
            R"({"data":[{"id":"dc1","subreddit":"annashumateeeee","body":"New link: t[.]me/+DiscoveredGroup1","author":"u1","score":5}]})",
            ""
        };
        disc_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=Annabananaxdddd&limit=100"] = HttpResponse{
            200,
            R"({"data":[{"id":"dc2","subreddit":"Annabananaxdddd","body":"Backup: https://t.me/+DiscoveredGroup2","author":"u2","score":7}]})",
            ""
        };
        disc_mock.routes["https://t.me/+DiscoveredGroup1"] = HttpResponse{
            200,
            R"(<div class="tgme_page_title">VIP Lounge</div><div class="tgme_page_extra">800 members, 40 online</div><a class="tgme_action_button_new">Join Group</a>)",
            ""
        };
        disc_mock.routes["https://t.me/+DiscoveredGroup2"] = HttpResponse{
            200,
            R"(<div class="tgme_page_title">Fan Chat</div><div class="tgme_page_extra">120 members, 3 online</div><a class="tgme_action_button_new">Join Group</a>)",
            ""
        };

        RedditScraper disc_scraper(disc_mock);
        ScrapeOptions disc_opts;
        disc_opts.query = "anna shumate";
        disc_opts.source = "arctic-shift";
        disc_opts.max_pages = 2;
        disc_opts.request_delay_ms = 0;

        ScrapeReport disc_report = disc_scraper.search(disc_opts);
        check(disc_report.discovered_subreddits.size() == 2,
              "Keyword search discovered 2 matching subreddits");
        check(disc_report.results.size() == 2,
              "Scanned comments of discovered subreddits and returned both verified group links");
    }

    // Autonomous AutoRunner: discovers Telegram subs, pivots from global stream, advances cursor, deduplicates output
    {
        namespace fs = std::filesystem;
        const std::string test_out = "test_auto_out.txt";
        const std::string test_state = "test_auto_state.json";
        fs::remove(test_out);
        fs::remove(test_state);

        MockHttpClient auto_mock;
        auto_mock.routes["https://arctic-shift.photon-reddit.com/api/subreddits/search?subreddit_prefix=telegram&limit=50"] = HttpResponse{
            200,
            R"({"data":[{"display_name":"TelegramAutoSub1","subscribers":1000,"_meta":{"num_comments":50}},{"display_name":"television","subscribers":999999,"_meta":{"num_comments":99999}}]})",
            ""
        };
        auto_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?limit=100"] = HttpResponse{
            200,
            R"({"data":[{"id":"ag1","created_utc":5000,"subreddit":"HotSubFromGlobal","body":"Join t[.]me/+AutoGlobalGroup1","author":"u1","score":3}]})",
            ""
        };
        auto_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=TelegramAutoSub1&body=t.me&limit=25"] = HttpResponse{
            422, R"({"data":null,"error":"Timeout"})", ""
        };
        auto_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=TelegramAutoSub1&limit=100"] = HttpResponse{
            200,
            R"({"data":[{"id":"as1","created_utc":4000,"subreddit":"TelegramAutoSub1","body":"https://t.me/+AutoSubGroup2","author":"u2","score":6}]})",
            ""
        };
        auto_mock.routes["https://arctic-shift.photon-reddit.com/api/comments/search?subreddit=HotSubFromGlobal&limit=100"] = HttpResponse{
            200,
            R"({"data":[{"id":"hs1","created_utc":3900,"subreddit":"HotSubFromGlobal","body":"Backup: https://t.me/+HotSubGroup3","author":"u3","score":9}]})",
            ""
        };
        auto_mock.routes["https://t.me/+AutoGlobalGroup1"] = HttpResponse{
            200, R"(<div class="tgme_page_title">Global Group</div><div class="tgme_page_extra">200 members, 10 online</div><a class="tgme_action_button_new">Join Group</a>)", ""
        };
        auto_mock.routes["https://t.me/+AutoSubGroup2"] = HttpResponse{
            200, R"(<div class="tgme_page_title">Sub Group</div><div class="tgme_page_extra">300 members, 15 online</div><a class="tgme_action_button_new">Join Group</a>)", ""
        };
        auto_mock.routes["https://t.me/+HotSubGroup3"] = HttpResponse{
            200, R"(<div class="tgme_page_title">Hot Group</div><div class="tgme_page_extra">400 members, 20 online</div><a class="tgme_action_button_new">Join Group</a>)", ""
        };

        AutoRunner runner(auto_mock);
        AutoOptions auto_opts;
        auto_opts.autonomous_discovery = true;
        auto_opts.cycles = 2;
        auto_opts.interval_sec = 0;
        auto_opts.output_file = test_out;
        auto_opts.state_file = test_state;
        auto_opts.base_options.source = "arctic-shift";
        auto_opts.base_options.max_pages = 1;
        auto_opts.base_options.request_delay_ms = 0;

        AutoSummary sum = runner.run(auto_opts);
        check(sum.cycles_completed == 2, "AutoRunner completed 2 autonomous cycles");
        check(sum.total_new_links_saved == 3, "AutoRunner saved 3 unique groups across global stream, seeded sub, and pivoted hot sub");

        std::ifstream ifs(test_out);
        std::string contents((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        ifs.close();
        check(contents.find("https://t.me/+AutoGlobalGroup1 | 200 | 10") != std::string::npos,
              "AutoRunner output file includes global stream group with counts");
        check(contents.find("https://t.me/+HotSubGroup3 | 400 | 20") != std::string::npos,
              "AutoRunner pivoted to HotSubFromGlobal on cycle 2 and saved its group");

        fs::remove(test_out);
        fs::remove(test_state);
    }
}

}  // namespace

int main() {
    test_json_parser();
    test_deobfuscator_variants();
    test_group_classification();
    test_reddit_comment_tree_and_filtering();
    test_oauth_and_arctic_shift_formats();

    if (g_failures == 0) {
        std::cout << "All unit tests passed!\n";
        return 0;
    }
    std::cerr << g_failures << " test(s) failed.\n";
    return 1;
}
