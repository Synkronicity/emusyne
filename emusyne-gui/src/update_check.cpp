#include "update_check.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <type_traits>

#if defined(_WIN32)
#include <windows.h>
#include <winhttp.h>
#ifndef WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY
#define WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY 4
#endif
#else
#include <dlfcn.h>
#endif

namespace {

constexpr const char *releases_host = "api.github.com";
constexpr const char *releases_path = "/repos/raddad772/emusyne/releases?per_page=30";
constexpr long timeout_seconds = 15;

// --- The answer's JSON: just enough of it to walk a list of objects and read their strings and booleans.

struct json_value {
    enum kind_t { null_v, boolean, number, string, array, object } kind = null_v;
    bool b{};
    std::string s;
    std::vector<json_value> items;                          // an array's
    std::vector<std::pair<std::string, json_value>> fields; // an object's
    const json_value *field(std::string_view name) const {
        for (const auto &f : fields)
            if (f.first == name) return &f.second;
        return nullptr;
    }
};

struct json_reader {
    std::string_view text;
    size_t at = 0;
    int depth = 0;

    void space() { while (at < text.size() && std::isspace(static_cast<unsigned char>(text[at]))) ++at; }
    bool take(char c) {
        space();
        if (at < text.size() && text[at] == c) { ++at; return true; }
        return false;
    }
    static void put_utf8(std::string &out, unsigned cp) {
        if (cp < 0x80) out += static_cast<char>(cp);
        else if (cp < 0x800) { out += static_cast<char>(0xc0 | cp >> 6); out += static_cast<char>(0x80 | (cp & 0x3f)); }
        else if (cp < 0x10000) {
            out += static_cast<char>(0xe0 | cp >> 12); out += static_cast<char>(0x80 | (cp >> 6 & 0x3f));
            out += static_cast<char>(0x80 | (cp & 0x3f));
        } else {
            out += static_cast<char>(0xf0 | cp >> 18); out += static_cast<char>(0x80 | (cp >> 12 & 0x3f));
            out += static_cast<char>(0x80 | (cp >> 6 & 0x3f)); out += static_cast<char>(0x80 | (cp & 0x3f));
        }
    }
    bool hex4(unsigned &v) {
        if (at + 4 > text.size()) return false;
        v = 0;
        for (int i = 0; i < 4; ++i) {
            const char c = text[at++];
            v <<= 4;
            if (c >= '0' && c <= '9') v |= static_cast<unsigned>(c - '0');
            else if (c >= 'a' && c <= 'f') v |= static_cast<unsigned>(c - 'a' + 10);
            else if (c >= 'A' && c <= 'F') v |= static_cast<unsigned>(c - 'A' + 10);
            else return false;
        }
        return true;
    }
    bool string_body(std::string &out) {
        while (at < text.size()) {
            const char c = text[at++];
            if (c == '"') return true;
            if (c != '\\') { out += c; continue; }
            if (at >= text.size()) return false;
            switch (const char e = text[at++]) {
            case '"': case '\\': case '/': out += e; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                unsigned cp;
                if (!hex4(cp)) return false;
                if (cp >= 0xd800 && cp < 0xdc00 && at + 6 <= text.size() && text[at] == '\\' && text[at + 1] == 'u') {
                    at += 2;
                    unsigned low;
                    if (!hex4(low)) return false;
                    cp = 0x10000 + ((cp - 0xd800) << 10) + (low - 0xdc00);
                }
                put_utf8(out, cp);
                break;
            }
            default: return false;
            }
        }
        return false;
    }
    bool literal(std::string_view word) {
        if (text.substr(at, word.size()) != word) return false;
        at += word.size();
        return true;
    }
    bool value(json_value &v) {
        space();
        if (at >= text.size() || ++depth > 64) return false;
        bool ok = true;
        const char c = text[at];
        if (c == '{') {
            ++at;
            v.kind = json_value::object;
            if (!take('}')) {
                do {
                    std::string name;
                    if (!take('"') || !string_body(name) || !take(':')) { ok = false; break; }
                    v.fields.emplace_back(std::move(name), json_value{});
                    if (!value(v.fields.back().second)) { ok = false; break; }
                } while (take(','));
                ok = ok && take('}');
            }
        } else if (c == '[') {
            ++at;
            v.kind = json_value::array;
            if (!take(']')) {
                do {
                    v.items.emplace_back();
                    if (!value(v.items.back())) { ok = false; break; }
                } while (take(','));
                ok = ok && take(']');
            }
        } else if (c == '"') {
            ++at;
            v.kind = json_value::string;
            ok = string_body(v.s);
        } else if (literal("true")) { v.kind = json_value::boolean; v.b = true; }
        else if (literal("false")) { v.kind = json_value::boolean; }
        else if (literal("null")) { v.kind = json_value::null_v; }
        else if (c == '-' || (c >= '0' && c <= '9')) {
            v.kind = json_value::number;
            while (at < text.size() && std::strchr("+-.eE0123456789", text[at])) ++at;
        } else ok = false;
        --depth;
        return ok;
    }
};

std::string_view string_of(const json_value &o, std::string_view name) {
    const json_value *v = o.field(name);
    return v && v->kind == json_value::string ? std::string_view(v->s) : std::string_view();
}
bool true_of(const json_value &o, std::string_view name) {
    const json_value *v = o.field(name);
    return v && v->kind == json_value::boolean && v->b;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

// The notes' line that starts "Urgent:" (or "**Urgent:**", Markdown's bold), its text without Markdown's marks.
std::string urgent_line(std::string_view notes) {
    while (!notes.empty()) {
        const size_t end = notes.find('\n');
        std::string_view line = trim(notes.substr(0, end));
        notes = end == std::string_view::npos ? std::string_view() : notes.substr(end + 1);
        if (line.substr(0, 2) == "- " || line.substr(0, 2) == "* ") line = trim(line.substr(2));
        std::string plain;
        for (const char c : line)
            if (c != '*' && c != '`' && c != '_') plain += c;
        std::string_view rest = trim(plain);
        if (rest.size() < 7) continue;
        std::string head(rest.substr(0, 7));
        std::transform(head.begin(), head.end(), head.begin(), [](unsigned char c) { return std::tolower(c); });
        if (head != "urgent:") continue;
        rest = trim(rest.substr(7));
        return rest.empty() ? std::string("This update fixes a serious problem.") : std::string(rest);
    }
    return {};
}

// --- The question itself: HTTPS GET of the releases, the system's own HTTP library (WinHTTP; libcurl, loaded
// when asked, on macOS and Linux), so nothing is bundled and no program is started.

#if defined(_WIN32)
std::wstring wide(std::string_view s) {
    std::wstring w;
    for (const char c : s) w += static_cast<wchar_t>(static_cast<unsigned char>(c));
    return w;
}

bool https_get(std::string_view user_agent, std::string &body) {
    HINTERNET session = WinHttpOpen(wide(user_agent).c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session)
        session = WinHttpOpen(wide(user_agent).c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return false;
    const int ms = static_cast<int>(timeout_seconds * 1000);
    WinHttpSetTimeouts(session, ms, ms, ms, ms);
    bool ok = false;
    if (HINTERNET connection = WinHttpConnect(session, wide(releases_host).c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0)) {
        if (HINTERNET request = WinHttpOpenRequest(connection, L"GET", wide(releases_path).c_str(), nullptr,
                                                   WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                   WINHTTP_FLAG_SECURE)) {
            const wchar_t *headers = L"Accept: application/vnd.github+json\r\n";
            DWORD status = 0, size = sizeof(status);
            if (WinHttpSendRequest(request, headers, static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(request, nullptr) &&
                WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX) &&
                status == 200) {
                ok = true;
                for (;;) {
                    DWORD available = 0, read = 0;
                    if (!WinHttpQueryDataAvailable(request, &available)) { ok = false; break; }
                    if (!available) break;
                    const size_t was = body.size();
                    body.resize(was + available);
                    if (!WinHttpReadData(request, body.data() + was, available, &read)) { ok = false; break; }
                    body.resize(was + read);
                    if (body.size() > (8u << 20)) { ok = false; break; }
                }
            }
            WinHttpCloseHandle(request);
        }
        WinHttpCloseHandle(connection);
    }
    WinHttpCloseHandle(session);
    return ok;
}
#else
// libcurl's option and information numbers (curl/curl.h), stable across its versions.
enum : int {
    curlopt_writedata = 10001, curlopt_url = 10002, curlopt_useragent = 10018, curlopt_httpheader = 10023,
    curlopt_writefunction = 20011, curlopt_timeout = 13, curlopt_connecttimeout = 78, curlopt_followlocation = 52,
    curlopt_nosignal = 99,
};
constexpr int curlinfo_response_code = 0x200002;

struct libcurl {
    void *(*easy_init)();
    int (*easy_setopt)(void *, int, ...);
    int (*easy_perform)(void *);
    int (*easy_getinfo)(void *, int, ...);
    void (*easy_cleanup)(void *);
    void *(*slist_append)(void *, const char *);
    void (*slist_free_all)(void *);
    bool loaded = false;

    libcurl() {
#if defined(__APPLE__)
        const char *names[] = {"/usr/lib/libcurl.4.dylib", "libcurl.4.dylib"};
#else
        const char *names[] = {"libcurl.so.4", "libcurl.so", "libcurl-gnutls.so.4"};
#endif
        void *lib = nullptr;
        for (const char *name : names)
            if ((lib = dlopen(name, RTLD_NOW | RTLD_LOCAL))) break;
        if (!lib) return;
        const auto get = [lib](auto &fn, const char *name) {
            fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib, name));
            return fn != nullptr;
        };
        loaded = get(easy_init, "curl_easy_init") && get(easy_setopt, "curl_easy_setopt") &&
                 get(easy_perform, "curl_easy_perform") && get(easy_getinfo, "curl_easy_getinfo") &&
                 get(easy_cleanup, "curl_easy_cleanup") && get(slist_append, "curl_slist_append") &&
                 get(slist_free_all, "curl_slist_free_all");
    }
};

size_t take_body(char *data, size_t size, size_t count, void *out) {
    auto &body = *static_cast<std::string *>(out);
    if (body.size() > (8u << 20)) return 0; // a releases list is far smaller: stop
    body.append(data, size * count);
    return size * count;
}

bool https_get(std::string_view user_agent, std::string &body) {
    static const libcurl curl; // loaded once, never unloaded
    if (!curl.loaded) return false;
    void *easy = curl.easy_init();
    if (!easy) return false;
    const std::string url = std::string("https://") + releases_host + releases_path;
    const std::string agent(user_agent);
    void *headers = curl.slist_append(nullptr, "Accept: application/vnd.github+json");
    size_t (*writer)(char *, size_t, size_t, void *) = &take_body;
    curl.easy_setopt(easy, curlopt_url, url.c_str());
    curl.easy_setopt(easy, curlopt_useragent, agent.c_str());
    curl.easy_setopt(easy, curlopt_httpheader, headers);
    curl.easy_setopt(easy, curlopt_writefunction, writer);
    curl.easy_setopt(easy, curlopt_writedata, &body);
    curl.easy_setopt(easy, curlopt_timeout, timeout_seconds);
    curl.easy_setopt(easy, curlopt_connecttimeout, timeout_seconds);
    curl.easy_setopt(easy, curlopt_followlocation, 1L);
    curl.easy_setopt(easy, curlopt_nosignal, 1L);
    long status = 0;
    const bool ok = curl.easy_perform(easy) == 0 && curl.easy_getinfo(easy, curlinfo_response_code, &status) == 0 &&
                    status == 200;
    curl.easy_cleanup(easy);
    curl.slist_free_all(headers);
    return ok;
}
#endif

} // namespace

int compare_versions(std::string_view a, std::string_view b) {
    if (!a.empty() && (a.front() == 'v' || a.front() == 'V')) a.remove_prefix(1);
    if (!b.empty() && (b.front() == 'v' || b.front() == 'V')) b.remove_prefix(1);
    const auto part = [](std::string_view &s) {
        unsigned long n = 0;
        while (!s.empty() && s.front() >= '0' && s.front() <= '9') {
            n = n * 10 + static_cast<unsigned long>(s.front() - '0');
            s.remove_prefix(1);
        }
        while (!s.empty() && s.front() != '.') s.remove_prefix(1); // a suffix (-rc1) is not a number
        if (!s.empty()) s.remove_prefix(1);
        return n;
    };
    while (!a.empty() || !b.empty()) {
        const unsigned long x = part(a), y = part(b);
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

bool newer_releases(std::string_view json, std::string_view current, std::vector<update_release> &newer) {
    json_reader reader{json};
    json_value list;
    if (!reader.value(list) || list.kind != json_value::array) return false;
    for (const json_value &release : list.items) {
        if (release.kind != json_value::object || true_of(release, "draft") || true_of(release, "prerelease")) continue;
        std::string_view tag = string_of(release, "tag_name");
        if (tag.empty() || compare_versions(tag, current) <= 0) continue;
        if (tag.front() == 'v' || tag.front() == 'V') tag.remove_prefix(1);
        std::string url(string_of(release, "html_url"));
        if (url.rfind("https://github.com/", 0) != 0) url = update_releases_page; // only ever the project's page
        newer.push_back({std::string(tag), std::move(url), urgent_line(string_of(release, "body"))});
    }
    std::sort(newer.begin(), newer.end(),
              [](const update_release &x, const update_release &y) { return compare_versions(x.version, y.version) > 0; });
    return true;
}

void ask_for_updates(std::shared_ptr<update_answer> answer, std::string current) {
    std::thread([answer = std::move(answer), current = std::move(current)] {
        std::string body;
        if (https_get("Emusyne/" + current, body)) answer->ok = newer_releases(body, current, answer->newer);
        answer->done.store(true, std::memory_order_release);
    }).detach();
}
