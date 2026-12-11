// suggest.cpp - what the Arc-style address box lists (see suggest.h).
// Sources, all in Dia's profile folder and opened read-only (SQLite's immutable mode takes no locks, so
// Dia's own use of the files is never disturbed):
//   History    every page you visited: visit count, typed count, last visit
//   Bookmarks  JSON
//   Favicons   the icons Dia keeps for pages
//   Web Data + Preferences   the name of your search engine
// Ranking follows daypatch (github.com/TA3/daypatch, MIT): every typed word must match the title or the
// address; site and title prefixes count most; then "frecency", log-scaled visits and typed visits plus a
// bonus for recent ones, so the site you use thousands of times leads ("g" -> Google).

#include <windows.h>
#include <shlobj.h>
#include <winsqlite/winsqlite3.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Data.Json.h>

#include <algorithm>
#include <cmath>
#include <map>
#include <mutex>
#include <set>

#include "engine.h"
#include "suggest.h"

namespace wdj = winrt::Windows::Data::Json;

// ---------------------------------------------------------------- text helpers

static std::string Utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

static std::wstring Wide(const char* s, int len = -1) {
    if (!s || !len) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s, len, nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, len, w.data(), n);
    if (len < 0 && !w.empty() && w.back() == L'\0') w.pop_back();
    return w;
}

static std::wstring Lower(std::wstring s) {
    if (!s.empty()) CharLowerBuffW(s.data(), (DWORD)s.size());
    return s;
}

static std::wstring Upper(std::wstring s) {
    if (!s.empty()) CharUpperBuffW(s.data(), (DWORD)s.size());
    return s;
}

static std::wstring Trim(const std::wstring& s) {
    size_t a = 0, b = s.size();
    while (a < b && iswspace(s[a])) a++;
    while (b > a && iswspace(s[b - 1])) b--;
    return s.substr(a, b - a);
}

static bool StartsWith(const std::wstring& s, const std::wstring& p) { return s.size() >= p.size() && s.compare(0, p.size(), p) == 0; }

// "https://www.github.com:8080/x" -> host "www.github.com:8080" (as written, with the port).
static std::wstring Authority(const std::wstring& url) {
    auto p = url.find(L"://");
    if (p == std::wstring::npos) return {};
    p += 3;
    auto e = url.find_first_of(L"/?#", p);
    auto h = url.substr(p, e == std::wstring::npos ? std::wstring::npos : e - p);
    if (auto at = h.find(L'@'); at != std::wstring::npos) h = h.substr(at + 1);
    return Lower(h);
}

// The site as you'd type it: no "www.", the port kept ("localhost:3000").
static std::wstring SiteOf(const std::wstring& url) {
    auto h = Authority(url);
    return StartsWith(h, L"www.") ? h.substr(4) : h;
}

// The host alone, for matching (no port, no "www.").
static std::wstring HostOf(const std::wstring& url) {
    auto h = SiteOf(url);
    if (auto c = h.rfind(L':'); c != std::wstring::npos && h.find(L']') == std::wstring::npos) h.resize(c);
    return h;
}

static std::wstring SchemeOf(const std::wstring& url) {
    auto p = url.find(L"://");
    return p == std::wstring::npos ? L"https" : Lower(url.substr(0, p));
}

static std::vector<std::wstring> Words(const std::wstring& q) {
    std::vector<std::wstring> out;
    std::wstring cur;
    for (wchar_t c : q) {
        if (iswspace(c)) {
            if (!cur.empty()) out.push_back(cur), cur.clear();
        } else {
            cur += c;
        }
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

// ---------------------------------------------------------------- Dia's profile folder

static std::string ReadFileBytes(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    std::string s;
    LARGE_INTEGER size{};
    if (GetFileSizeEx(f, &size) && size.QuadPart > 0 && size.QuadPart < (64ll << 20)) {
        s.resize((size_t)size.QuadPart);
        DWORD got = 0;
        if (!ReadFile(f, s.data(), (DWORD)s.size(), &got, nullptr)) got = 0;
        s.resize(got);
    }
    CloseHandle(f);
    return s;
}

static wdj::JsonObject ParseJson(const std::wstring& path) {
    auto bytes = ReadFileBytes(path);
    wdj::JsonObject o{nullptr};
    if (bytes.empty()) return o;
    try {
        if (!wdj::JsonObject::TryParse(winrt::hstring(Wide(bytes.data(), (int)bytes.size())), o)) o = nullptr;
    } catch (...) {
        o = nullptr;
    }
    return o;
}

// Dia keeps its "User Data" in its package's LocalCache (seen from inside Dia as %LOCALAPPDATA%\Dia).
static std::wstring UserDataDir() {
    static std::once_flag once;
    static std::wstring dir;
    std::call_once(once, [] {
        std::wstring la;
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p))) la = p;
        CoTaskMemFree(p);
        WIN32_FIND_DATAW fd;
        HANDLE h = FindFirstFileW((la + L"\\Packages\\TheBrowserCompany.Dia_*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                auto d = la + L"\\Packages\\" + fd.cFileName + L"\\LocalCache\\Local\\Dia\\User Data";
                if (GetFileAttributesW((d + L"\\Local State").c_str()) != INVALID_FILE_ATTRIBUTES) {
                    dir = d;
                    break;
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        if (dir.empty()) dir = la + L"\\Dia\\User Data";
        Engine_Log("suggest: profile data in %ls", dir.c_str());
    });
    return dir;
}

// The profile used last (Local State -> profile.last_used), else Default. Looked up again after a while.
static std::wstring ProfileDir() {
    static std::mutex m;
    static std::wstring dir;
    static ULONGLONG at = 0;
    std::lock_guard lock(m);
    if (!dir.empty() && GetTickCount64() - at < 15000) return dir;
    auto root = UserDataDir();
    std::wstring name = L"Default";
    try {
        if (auto st = ParseJson(root + L"\\Local State"))
            if (auto prof = st.GetNamedObject(L"profile", nullptr)) {
                std::wstring last(prof.GetNamedString(L"last_used", L""));
                if (!last.empty() && last.find_first_of(L"\\/.") == std::wstring::npos &&
                    GetFileAttributesW((root + L"\\" + last).c_str()) != INVALID_FILE_ATTRIBUTES)
                    name = last;
            }
    } catch (...) {
    }
    dir = root + L"\\" + name;
    at = GetTickCount64();
    return dir;
}

// ---------------------------------------------------------------- SQLite, read-only

// file:///C:/Users/.../History?immutable=1 (spaces and other bytes percent-encoded).
static std::string FileUri(const std::wstring& path) {
    std::string p = Utf8(path), out = "file:///";
    static const char* hex = "0123456789ABCDEF";
    for (unsigned char c : p) {
        if (c == '\\') out += '/';
        else if (isalnum(c) || strchr("-._~/:", c)) out += (char)c;
        else out += '%', out += hex[c >> 4], out += hex[c & 15];
    }
    return out + "?immutable=1";
}

template <class F>
static bool Sql(const wchar_t* file, const char* sql, const std::vector<std::string>& args, F&& row) {
    sqlite3* db = nullptr;
    std::string uri = FileUri(ProfileDir() + L"\\" + file);
    if (sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return false;
    }
    sqlite3_stmt* st = nullptr;
    bool ok = false;
    if (sqlite3_prepare_v2(db, sql, -1, &st, nullptr) == SQLITE_OK) {
        for (size_t i = 0; i < args.size(); i++) sqlite3_bind_text(st, (int)i + 1, args[i].c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(st) == SQLITE_ROW) row(st);
        ok = true;
    } else {
        static int warned = 0;
        if (warned++ < 3) Engine_Log("suggest: %ls: %s", file, sqlite3_errmsg(db));
    }
    sqlite3_finalize(st);
    sqlite3_close(db);
    return ok;
}

static std::wstring Col(sqlite3_stmt* s, int i) {
    auto t = (const char*)sqlite3_column_text(s, i);
    return t ? Wide(t, sqlite3_column_bytes(s, i)) : std::wstring();
}

// ---------------------------------------------------------------- sources

struct Candidate {
    Suggestion s;
    double frecency = 0;
};

// Chromium's time: microseconds since 1601-01-01.
static double NowChromeUs() {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    return (double)(((ULONGLONG)ft.dwHighDateTime << 32) | ft.dwLowDateTime) / 10.0;
}

// Log-scaled and uncapped, so a site visited thousands of times clearly outranks one visited dozens of times.
static double Frecency(double visits, double typed, double lastVisit) {
    double ageDays = (std::max)(0.0, (NowChromeUs() - lastVisit) / 8.64e10);
    return std::log2(visits + 1) * 0.6 + std::log2(typed + 1) * 0.8 + 1.5 / (1 + ageDays / 7.0);
}

static std::string LikeEscape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '\\' || c == '%' || c == '_') o += '\\';
        o += c;
    }
    return o;
}

static const char* kHistoryCols = "SELECT url, title, visit_count, typed_count, last_visit_time FROM urls WHERE hidden = 0";

static Candidate HistoryRow(sqlite3_stmt* s) {
    Candidate c;
    c.s.kind = SuggestKind::History;
    c.s.url = Col(s, 0);
    c.s.title = Col(s, 1);
    if (c.s.title.empty()) c.s.title = c.s.url;
    c.frecency = Frecency(sqlite3_column_int(s, 2), sqlite3_column_int(s, 3), (double)sqlite3_column_int64(s, 4));
    return c;
}

// Pages where every word appears in the address or the title.
static std::vector<Candidate> History(const std::vector<std::wstring>& words) {
    std::string where;
    std::vector<std::string> args;
    for (auto& w : words) {
        // SQLite's LIKE folds ASCII case only: other words also try their upper and capitalized forms.
        std::vector<std::wstring> forms{w};
        if (std::any_of(w.begin(), w.end(), [](wchar_t c) { return c > 127; })) {
            forms.push_back(Upper(w));
            std::wstring cap = w;
            cap[0] = Upper(std::wstring(1, w[0]))[0];
            forms.push_back(cap);
        }
        std::string any;
        for (auto& f : forms) {
            args.push_back("%" + LikeEscape(Utf8(f)) + "%");
            auto n = std::to_string(args.size());
            any += (any.empty() ? "" : " OR ") + std::string("url LIKE ?") + n + " ESCAPE '\\' OR title LIKE ?" + n + " ESCAPE '\\'";
        }
        where += " AND (" + any + ")";
    }
    std::string sql = std::string(kHistoryCols) + where +
                      " ORDER BY typed_count * 2 + visit_count DESC, last_visit_time DESC LIMIT 80";
    std::vector<Candidate> out;
    Sql(L"History", sql.c_str(), args, [&](sqlite3_stmt* s) { out.push_back(HistoryRow(s)); });
    return out;
}

struct BookmarkCache {
    std::mutex m;
    FILETIME written{};
    std::wstring from;
    std::vector<Candidate> items;
};

static void WalkBookmarks(const wdj::JsonObject& node, std::vector<Candidate>& out) {
    if (node.GetNamedString(L"type", L"") == L"url") {
        Candidate c;
        c.s.kind = SuggestKind::Bookmark;
        c.s.title = node.GetNamedString(L"name", L"");
        c.s.url = node.GetNamedString(L"url", L"");
        if (c.s.title.empty()) c.s.title = c.s.url;
        c.frecency = 1.0;
        if (!c.s.url.empty()) out.push_back(c);
    }
    if (auto kids = node.GetNamedArray(L"children", nullptr))
        for (auto const& k : kids)
            if (k.ValueType() == wdj::JsonValueType::Object) WalkBookmarks(k.GetObject(), out);
}

// Read again only when the file changes.
static std::vector<Candidate> Bookmarks() {
    static BookmarkCache cache;
    std::lock_guard lock(cache.m);
    auto path = ProfileDir() + L"\\Bookmarks";
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return {};
    if (path == cache.from && CompareFileTime(&fa.ftLastWriteTime, &cache.written) == 0) return cache.items;
    cache.items.clear();
    try {
        if (auto json = ParseJson(path))
            if (auto roots = json.GetNamedObject(L"roots", nullptr))
                for (auto const& kv : roots)
                    if (kv.Value().ValueType() == wdj::JsonValueType::Object) WalkBookmarks(kv.Value().GetObject(), cache.items);
    } catch (...) {
    }
    cache.from = path;
    cache.written = fa.ftLastWriteTime;
    return cache.items;
}

// Your default search engine (Preferences -> its id, Web Data -> its name and address template).
struct Engine {
    std::wstring name = L"Google", url = L"https://www.google.com/search?q={searchTerms}";  // Dia's default
};
static Engine SearchEngine() {
    static std::mutex m;
    static Engine e;
    static ULONGLONG at = 0;
    std::lock_guard lock(m);
    if (at && GetTickCount64() - at < 60000) return e;
    e = Engine();
    try {
        if (auto prefs = ParseJson(ProfileDir() + L"\\Preferences"))
            if (auto dsp = prefs.GetNamedObject(L"default_search_provider", nullptr)) {
                std::string guid = Utf8(std::wstring(dsp.GetNamedString(L"guid", L"")));
                if (!guid.empty())
                    Sql(L"Web Data", "SELECT short_name, url FROM keywords WHERE sync_guid = ?1 LIMIT 1", {guid},
                        [&](sqlite3_stmt* s) {
                            auto name = Col(s, 0), url = Col(s, 1);
                            if (!name.empty() && url.find(L"{searchTerms}") != std::wstring::npos) e.name = name, e.url = url;
                        });
            }
    } catch (...) {
    }
    at = GetTickCount64();
    return e;
}

// The address for the text in a search template: {searchTerms} filled in, Chromium's other placeholders dropped.
static std::wstring FillTemplate(const std::wstring& u, const std::wstring& text);
static std::wstring SearchUrl(const std::wstring& text) { return FillTemplate(SearchEngine().url, text); }

// Your site search shortcuts (dia://settings/searchEngines): "youtube.com" searches YouTube, "@history"
// your history, ... Read again after a minute.
struct SiteSearch {
    std::wstring name, keyword, url;
};
static std::vector<SiteSearch> SiteSearches() {
    static std::mutex m;
    static std::vector<SiteSearch> list;
    static ULONGLONG at = 0;
    std::lock_guard lock(m);
    if (at && GetTickCount64() - at < 60000) return list;
    list.clear();
    Sql(L"Web Data", "SELECT short_name, keyword, url FROM keywords WHERE url LIKE '%{searchTerms}%'", {}, [&](sqlite3_stmt* s) {
        SiteSearch e{Col(s, 0), Lower(Col(s, 1)), Col(s, 2)};
        if (!e.keyword.empty()) list.push_back(e);
    });
    at = GetTickCount64();
    return list;
}

// The shortcut a site search label or keyword names: "YouTube", "youtube.com", "Search YouTube".
static const SiteSearch* FindSiteSearch(const std::vector<SiteSearch>& list, const std::wstring& label) {
    auto l = Lower(Trim(label));
    const SiteSearch* best = nullptr;
    for (auto& e : list) {
        auto n = Lower(e.name);
        if (l == e.keyword || l == n) return &e;
        if ((!n.empty() && l.find(n) != std::wstring::npos) || l.find(e.keyword) != std::wstring::npos)
            if (!best || e.name.size() > best->name.size()) best = &e;
    }
    return best;
}

std::wstring Suggest_SiteSearchUrl(const std::wstring& label, const std::wstring& text, std::wstring* name) {
    auto list = SiteSearches();
    auto e = FindSiteSearch(list, label);
    if (!e) return {};
    if (name) *name = e->name;
    return FillTemplate(e->url, text);
}

bool Suggest_Shortcut(const std::wstring& typed, SiteSearchInfo* out) {
    auto t = Lower(Trim(typed));
    if (t.empty() || t.find(L' ') != std::wstring::npos) return false;
    auto list = SiteSearches();
    const SiteSearch* hit = nullptr;
    for (auto& e : list) {
        if (e.keyword == t) {
            hit = &e;
            break;
        }
        if (!hit && e.keyword.size() > t.size() && StartsWith(e.keyword, t) && e.keyword[t.size()] == L'.') hit = &e;
    }
    if (!hit) return false;
    if (out) *out = {hit->name, hit->keyword, hit->url};
    return true;
}

std::wstring Suggest_SiteSearchFor(const SiteSearchInfo& site, const std::wstring& text) {
    if (!Trim(text).empty()) return FillTemplate(site.url, Trim(text));
    auto a = Authority(site.url);
    return a.empty() ? std::wstring() : SchemeOf(site.url) + L"://" + a + L"/";
}

static std::wstring FillTemplate(const std::wstring& u, const std::wstring& text) {
    std::string q;
    static const char* hex = "0123456789ABCDEF";
    for (unsigned char c : Utf8(text)) {
        if (isalnum(c) || strchr("-._~", c)) q += (char)c;
        else if (c == ' ') q += '+';
        else q += '%', q += hex[c >> 4], q += hex[c & 15];
    }
    std::wstring out;
    for (size_t i = 0; i < u.size();) {
        if (u[i] != L'{') {
            out += u[i++];
            continue;
        }
        auto end = u.find(L'}', i);
        if (end == std::wstring::npos) break;
        auto key = u.substr(i + 1, end - i - 1);
        if (key == L"searchTerms") out += Wide(q.c_str());
        else if (key == L"google:baseURL") out += L"https://www.google.com/";
        i = end + 1;
    }
    // Parameters left empty by dropped placeholders ("&ie=") go too.
    auto qm = out.find(L'?');
    if (qm == std::wstring::npos) return out;
    std::wstring kept, part;
    std::wstring params = out.substr(qm + 1) + L"&";
    for (wchar_t c : params) {
        if (c != L'&') {
            part += c;
            continue;
        }
        if (!part.empty() && part.back() != L'=') kept += (kept.empty() ? L"" : L"&") + part;
        part.clear();
    }
    return out.substr(0, qm + 1) + kept;
}

// Sites (all their pages together) whose address starts with what you typed, by their combined visits:
// "g" -> google.com, from hundreds of searches, though no single Google page is visited much.
struct SiteHit {
    std::wstring site, root, title;
    double frecency = 0;
};
static SiteHit BestSite(const std::wstring& word) {
    std::string w = LikeEscape(Utf8(word));
    std::map<std::wstring, std::tuple<double, double, double, std::wstring>> sites;  // visits, typed, last, root url
    Sql(L"History",
        "SELECT url, visit_count, typed_count, last_visit_time FROM urls WHERE hidden = 0 AND ("
        "url LIKE 'https://' || ?1 || '%' ESCAPE '\\' OR url LIKE 'http://' || ?1 || '%' ESCAPE '\\' OR "
        "url LIKE 'https://www.' || ?1 || '%' ESCAPE '\\' OR url LIKE 'http://www.' || ?1 || '%' ESCAPE '\\') LIMIT 5000",
        {w}, [&](sqlite3_stmt* s) {
            auto url = Col(s, 0);
            auto site = SiteOf(url);
            if (!StartsWith(site, word)) return;  // matched in the user name or path, not the site
            auto& [visits, typed, last, root] = sites[site];
            visits += sqlite3_column_int(s, 1);
            typed += sqlite3_column_int(s, 2);
            last = (std::max)(last, (double)sqlite3_column_int64(s, 3));
            if (root.empty()) root = SchemeOf(url) + L"://" + Authority(url) + L"/";
        });
    SiteHit best;
    for (auto& [site, v] : sites) {
        auto& [visits, typed, last, root] = v;
        double f = Frecency(visits, typed, last);
        if (f > best.frecency) best = {site, root, L"", f};
    }
    if (!best.root.empty())
        Sql(L"History", "SELECT title FROM urls WHERE url = ?1 LIMIT 1", {Utf8(best.root)},
            [&](sqlite3_stmt* s) { best.title = Col(s, 0); });
    return best;
}

// ---------------------------------------------------------------- ranking

// How well the words match: every word must appear in the title or the address; site and title prefixes
// count most, a match inside a word least.
static double MatchScore(const std::vector<std::wstring>& words, const std::wstring& title, const std::wstring& url) {
    std::wstring t = Lower(title), u = Lower(url), host = HostOf(url);
    double score = 0;
    for (auto& w : words) {
        double best = 0;
        if (StartsWith(host, w) || StartsWith(t, w)) best = 4;
        else if (t.find(L" " + w) != std::wstring::npos) best = 3;
        else if (t.find(w) != std::wstring::npos || host.find(w) != std::wstring::npos) best = 1.5;
        else if (u.find(w) != std::wstring::npos) best = 0.8;
        if (best == 0) return 0;
        score += best;
    }
    std::wstring q;
    for (auto& w : words) q += (q.empty() ? L"" : L" ") + w;
    if (t == q) score += 4;
    else if (StartsWith(t, q)) score += 2;
    return score;
}

static bool IsPrivateHost(const std::wstring& h) {
    static const wchar_t* ends[] = {L".local", L".lan", L".home.arpa", L".internal", L".test", L".localhost"};
    if (h == L"localhost" || StartsWith(h, L"127.") || StartsWith(h, L"10.") || StartsWith(h, L"192.168.") || StartsWith(h, L"[::1]"))
        return true;
    for (auto e : ends)
        if (h.size() > wcslen(e) && h.compare(h.size() - wcslen(e), wcslen(e), e) == 0) return true;
    return false;
}

// "github.com", "localhost:3000", "https://x", "192.168.1.2/admin": something to open rather than search.
static bool LooksLikeAddress(const std::wstring& text) {
    auto q = Lower(Trim(text));
    if (q.empty() || q.find_first_of(L" \t") != std::wstring::npos) return false;
    if (q.find(L"://") != std::wstring::npos) return true;
    for (auto p : {L"about:", L"chrome:", L"dia:", L"file:", L"view-source:", L"mailto:"})
        if (StartsWith(q, p)) return true;
    auto host = q.substr(0, q.find_first_of(L"/?#"));
    if (auto c = host.rfind(L':'); c != std::wstring::npos) {
        auto port = host.substr(c + 1);
        if (!port.empty() && std::all_of(port.begin(), port.end(), iswdigit)) return true;  // nas:5000
        host.resize(c);
    }
    if (IsPrivateHost(host)) return true;
    auto dot = host.rfind(L'.');
    if (dot == std::wstring::npos || dot == 0) return false;
    auto tld = host.substr(dot + 1);
    if (std::all_of(tld.begin(), tld.end(), iswdigit)) return std::count(host.begin(), host.end(), L'.') == 3;  // an IPv4
    return tld.size() >= 2 && std::all_of(tld.begin(), tld.end(), [](wchar_t c) { return iswalpha(c) || c > 127; });
}

std::vector<Suggestion> Suggest_Query(const std::wstring& text, size_t maxRows) {
    std::vector<Suggestion> out;
    std::wstring typed = Trim(text), q = Lower(typed);
    auto words = Words(q);
    std::vector<Candidate> all;

    if (words.empty()) {
        // Nothing typed: the sites you visit most, one row each.
        Sql(L"History", (std::string(kHistoryCols) + " AND (url LIKE 'http%') ORDER BY typed_count * 2 + visit_count DESC LIMIT 200").c_str(),
            {}, [&](sqlite3_stmt* s) { all.push_back(HistoryRow(s)); });
        std::sort(all.begin(), all.end(), [](auto& a, auto& b) { return a.frecency > b.frecency; });
        std::set<std::wstring> sites;
        for (auto& c : all) {
            if (out.size() >= maxRows) break;
            if (!sites.insert(SiteOf(c.s.url)).second) continue;
            c.s.detail = SiteOf(c.s.url);
            out.push_back(c.s);
        }
        return out;
    }

    auto add = [&](std::vector<Candidate> list, double minMatch, double weight) {
        for (auto& c : list) {
            double m = MatchScore(words, c.s.title, c.s.url);
            if (m < minMatch) continue;
            c.s.score = m * weight + c.frecency;
            all.push_back(std::move(c));
        }
    };
    add(Bookmarks(), 1.0, 1.1);
    add(History(words), 0.8, 1.0);
    std::stable_sort(all.begin(), all.end(), [](auto& a, auto& b) { return a.s.score > b.s.score; });

    // One row per address (a bookmark beats the same page in history), at most two per site or per title.
    std::vector<Suggestion> ranked;
    std::set<std::wstring> urls;
    std::map<std::wstring, int> perSite, perTitle;
    for (auto& c : all) {
        auto key = c.s.url;
        while (!key.empty() && key.back() == L'/') key.pop_back();
        if (!urls.insert(key).second) continue;
        auto site = SiteOf(c.s.url);
        if (perTitle[c.s.title] >= 1 || (c.s.kind == SuggestKind::History && perSite[site] >= 2)) continue;
        // Old search result pages: the search row covers those.
        if (c.s.kind == SuggestKind::History && (c.s.url.find(L"/search?") != std::wstring::npos || c.s.url.find(L"/imgres?") != std::wstring::npos))
            continue;
        perSite[site]++;
        perTitle[c.s.title]++;
        c.s.detail = c.s.url;
        ranked.push_back(c.s);
    }

    Suggestion typedRow;
    bool address = LooksLikeAddress(typed);
    typedRow.kind = address ? SuggestKind::Address : SuggestKind::Search;
    typedRow.title = typed;
    if (!address) {
        typedRow.url = SearchUrl(typed);
    } else if (typed.find(L':') != std::wstring::npos && (typed.find(L"://") != std::wstring::npos || !iswdigit(typed[typed.find(L':') + 1]))) {
        typedRow.url = typed;  // has its scheme (https://..., about:...)
    } else {
        // Local addresses over http (localhost:3000, nas.local), the rest over https.
        auto host = Lower(typed.substr(0, typed.find_first_of(L"/?#:")));
        typedRow.url = (IsPrivateHost(host) || typed.find(L':') != std::wstring::npos ? L"http://" : L"https://") + typed;
    }
    typedRow.detail = address ? L"Open" : L"Search " + SearchEngine().name;

    // A site search shortcut and what to search: "youtube.com lofi" -> "lofi — Search YouTube" first.
    if (words.size() >= 2) {
        for (auto& e : SiteSearches())
            if (e.keyword == words[0]) {
                Suggestion s;
                s.kind = SuggestKind::Site;  // with the site's icon
                s.title = Trim(typed.substr(q.find(words[0]) + words[0].size()));
                s.detail = L"Search " + e.name;
                s.url = FillTemplate(e.url, s.title);
                out.push_back(s);
                out.push_back(typedRow);
                break;
            }
    }

    // "git" -> github.com: the site you use most among those starting with what you typed goes first.
    if (out.empty() && words.size() == 1 && !address) {
        auto best = BestSite(q);
        if (!best.root.empty() && best.site.size() > q.size()) {
            Suggestion s;
            s.kind = SuggestKind::Site;
            s.title = best.site;
            s.url = best.root;
            s.detail = best.title;
            s.score = best.frecency;
            ranked.erase(std::remove_if(ranked.begin(), ranked.end(), [&](auto& r) { return r.url == s.url; }), ranked.end());
            out.push_back(s);
            out.push_back(typedRow);
        }
    }
    if (out.empty()) {
        // What you typed comes second when the top match is strong, else first.
        bool strongTop = !ranked.empty() && ranked[0].score >= 5;
        if (strongTop) out.push_back(ranked[0]), ranked.erase(ranked.begin());
        out.push_back(typedRow);
    }
    for (auto& r : ranked) {
        if (out.size() >= maxRows) break;
        out.push_back(r);
    }
    return out;
}

std::vector<uint8_t> Suggest_Favicon(const std::wstring& url) {
    static std::mutex m;
    static std::map<std::wstring, std::vector<uint8_t>> cache;  // by site, misses included
    auto site = Authority(url);
    if (site.empty()) return {};
    {
        std::lock_guard lock(m);
        if (auto it = cache.find(site); it != cache.end()) return it->second;
    }
    std::vector<uint8_t> png;
    // The page itself, else any page on the same site.
    Sql(L"Favicons",
        "SELECT b.image_data FROM icon_mapping m JOIN favicon_bitmaps b ON b.icon_id = m.icon_id "
        "WHERE (m.page_url = ?1 OR m.page_url LIKE ?2) AND length(b.image_data) > 0 "
        "ORDER BY (m.page_url = ?1) DESC, b.width DESC LIMIT 1",
        {Utf8(url), "%://" + Utf8(site) + "/%"}, [&](sqlite3_stmt* s) {
            auto p = (const uint8_t*)sqlite3_column_blob(s, 0);
            png.assign(p, p + sqlite3_column_bytes(s, 0));
        });
    std::lock_guard lock(m);
    cache[site] = png;
    return png;
}
