#pragma once
// Suggestions for the Arc-style address box: your history, bookmarks and what you typed, ranked the way
// daypatch (github.com/TA3/daypatch, MIT) ranks them. Reads Dia's profile files read-only. Every function
// here may block on disk: call it off the UI thread.

#include <cstdint>
#include <string>
#include <vector>

enum class SuggestKind {
    Search,    // what was typed, searched with your search engine
    Address,   // what was typed, when it looks like an address
    Site,      // the site that what you typed starts ("git" -> github.com), or a search on one
                // ("youtube.com lofi" -> YouTube's results for lofi)
    History,
    Bookmark,
    Chat,      // what was typed, asked in a chat with Dia (Dia's own chat row does it)
};

struct Suggestion {
    SuggestKind kind = SuggestKind::Search;
    std::wstring title;   // shown first
    std::wstring detail;  // shown after it, dimmed (an address, "Search Google")
    std::wstring url;     // where it goes (the typed text itself for Search / Address)
    double score = 0;
};

// Ranked rows for what's typed, at most maxRows. Empty text gives your most visited sites.
std::vector<Suggestion> Suggest_Query(const std::wstring& text, size_t maxRows);
// The page's (or else its site's) favicon as image file bytes; empty if Dia has none.
std::vector<uint8_t> Suggest_Favicon(const std::wstring& url);
// A site search (Dia's settings > Search engines > Site search) found by its shortcut or name, as in the
// pill Dia shows once you press Tab or Space after one: the address that searches it for text, or empty.
std::wstring Suggest_SiteSearchUrl(const std::wstring& label, const std::wstring& text, std::wstring* name = nullptr);
struct SiteSearchInfo {
    std::wstring name;     // "YouTube"
    std::wstring keyword;  // its shortcut, "yt"
    std::wstring url;      // the search address with {searchTerms} in it
};
// The site search whose shortcut is what's typed, or its start up to the dot ("youtube" for youtube.com).
bool Suggest_Shortcut(const std::wstring& typed, SiteSearchInfo* out = nullptr);
// A site search's address for text; empty text gives the site's home page.
std::wstring Suggest_SiteSearchFor(const SiteSearchInfo& site, const std::wstring& text);
