// MTNet -- the game's network layer, in-process, as a plugin of the loader.
//
// MTNet used to be a Python reverse proxy that had to be started before the
// game: the pak pointed the game at localhost:81/82 and the proxy forwarded
// the traffic on to the real servers, tempering the responses with templates.
// As a plugin it starts with the game, in the same process, and the port it
// listens on comes from the loader's ini -- the same merged ini every other
// plugin uses, so two plugins that both want a setting cannot overwrite each
// other (see the loader's ini ownership).
//
// The game is pointed at the proxy the same way the pak did it: the two
// mh.*ServerUrl console variables in the game's own UserEngine.ini. The plugin
// writes that file (the game's config folder is not the loader's ini folder,
// so this one file is written here rather than through the store).
//
// Settings: Binaries\Win64\mt_net.ini, [MTNet]
//   Port      the host server port the game is pointed at   (default 81)
//   WebPort   the web server port                            (default 82)
//   Target    the real host server        (default https://mt.racers.co.kr/)
//   WebTarget the real web server         (default https://www.racers.co.kr)
//   Log       1 to log every request                       (default 0)
// and [CVars] -- the console variables to hand the game, key=value lines.
//
// shortcut: the proxy forwards what it does not understand, so a game that
// asks for something new still works -- it just is not tempered yet.
// CTRL+F9 opens the panel inside the game (see openPanel).

#include <winsock2.h>
#include <ws2tcpip.h>
#include <winhttp.h>
#include <windows.h>
#include <bcrypt.h>
#include <atomic>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../include/mt_plugin.hpp"
#include "../src/ini_merge.h"
#include "ingame_browser.hpp"

using namespace mt;

namespace {

constexpr wchar_t kHostUrlVar[] = L"mh.hostServerUrl";
constexpr wchar_t kWebUrlVar[] = L"mh.webServerUrl";

struct Cfg {
    int port = 81, webPort = 82;
    std::wstring target = L"https://mt.racers.co.kr/", webTarget = L"https://www.racers.co.kr";
    bool log = false;
    bool showHidden = true;  // [MTNet] ShowHidden: the server list keeps servers the backend marks hidden (hide 2: over 100 slots)
    bool dump = false;  // [MTNet] Dump=1: every exchange with the game's servers, whole, to logs/MTNet/traffic
};

Cfg g_cfg;
std::atomic<bool> g_stop{false};
std::mutex g_logLock;

std::wstring toWide(const std::string& s) {
    if (s.empty()) return std::wstring();
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), w.data(), n);
    return w;
}

std::string toNarrow(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

std::string trim(const std::string& s) {
    size_t b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return "";
    size_t e = s.find_last_not_of(" \t\r\n");
    return s.substr(b, e - b + 1);
}

std::string lower(std::string s) {
    for (char& c : s) c = (char)tolower((unsigned char)c);
    return s;
}

// The game's config folder: <game>\MotorTown\Config -- the same folder the
// MTNet pak put UserEngine.ini in, next to the game, and the folder the game
// reads its own config from at start-up.
std::wstring gameConfigDir() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    wchar_t* p = wcsrchr(exe, L'\\');   // ...MotorTown, Binaries, Win64
    if (!p) return L"";
    *p = 0;
    p = wcsrchr(exe, L'\\');             // ...MotorTown, Binaries
    if (!p) return L"";
    *p = 0;
    p = wcsrchr(exe, L'\\');             // ...MotorTown (the project folder)
    if (!p) return L"";
    *p = 0;
    return std::wstring(exe) + L"\\Config";
}

// Point the game at us: the same two console variables the pak set.
// The value has to be quoted. An ini treats // as a comment, so an unquoted
// http://localhost:82 is read as "http:" and the game never comes to us.
void setGameUrlsLive(void*);
int g_urlPort, g_urlWebPort;
// The panel's pages have their own addresses (/network, /events, ...) so a reload stays on the page.
bool isPanelPath(std::string p) {
    if (p.rfind("/panel/", 0) == 0) p = p.substr(6);  // /panel/network: the copy on the game's own web port
    static const char* const v[] = {"/", "", "/panel", "/dashboard", "/vars", "/catalogue", "/templates", "/events", "/network", "/settings"};
    for (const char* x : v) if (p == x) return true;
    return false;
}
void writeGameUrls(int port, int webPort) {
    std::wstring dir = gameConfigDir();
    if (dir.empty()) return;
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring path = dir + L"\\UserEngine.ini";
    // Only these two keys: the file also carries other plugins' sections (Motortown Connect's DirectIP).
    wchar_t host[64], web[64];
    swprintf_s(host, L"\"http://localhost:%d/\"", port);
    swprintf_s(web, L"\"http://localhost:%d\"", webPort);
    WritePrivateProfileStringW(L"ConsoleVariables", L"mh.hostServerUrl", host, path.c_str());
    WritePrivateProfileStringW(L"ConsoleVariables", L"mh.webServerUrl", web, path.c_str());
    MT_LOG("game pointed at us: hostServerUrl %ls, webServerUrl %ls", host, web);
    g_urlPort = port; g_urlWebPort = webPort;
    for (int i = 0; i < 300 && !api->game_thread_ready(); i++) Sleep(200);
    api->run_on_game_thread(setGameUrlsLive, nullptr);
}

// The ini alone stopped working (2026-11-10: the game talked to 3.38.23.46:443 directly with UserEngine.ini pointing
// at us), so the two variables are also set in the running game, "by console", which outranks any ini. Run on the game
// thread; no world context is needed, ExecuteConsoleCommand falls back to GEngine->Exec.

void execConsole(const wchar_t* cmd) {
    static uintptr_t ksl = api->find_object("KismetSystemLibrary", "Default__KismetSystemLibrary", "/Script/Engine");
    static uintptr_t fn = api->find_object("Function", "ExecuteConsoleCommand", "KismetSystemLibrary");
    if (!ksl || !fn) { MT_LOG("ExecuteConsoleCommand not found"); return; }
    unsigned char p[0x40] = {0};
    struct { const wchar_t* data; int num, max; } f = {cmd, (int)wcslen(cmd) + 1, (int)wcslen(cmd) + 1};
    memcpy(p + api->field_offset(fn, "Command"), &f, sizeof f);
    api->process_event(ksl, fn, p);
}
void setGameUrlsLive(void*) {
    wchar_t c[96];
    swprintf_s(c, L"mh.hostServerUrl http://localhost:%d/", g_urlPort); execConsole(c);
    swprintf_s(c, L"mh.webServerUrl http://localhost:%d", g_urlWebPort); execConsole(c);
    MT_LOG("game pointed at us live (console): host %d, web %d", g_urlPort, g_urlWebPort);
}

// ---- a small JSON subset: a flat object of scalars ----
// Enough for the config payloads ({"mh.x": 2.0}) without a dependency. The
// value is kept as its raw text, so a number stays a number when it is put
// back.
// A JSON string at body[i] (its opening quote), decoded into out; i is left after the closing quote.
bool readStr(const std::string& body, size_t& i, std::string& out) {
    if (i >= body.size() || body[i] != '"') return false;
    out.clear();
    for (i++; i < body.size(); i++) {
        char c = body[i];
        if (c == '"') { i++; return true; }
        if (c != '\\') { out += c; continue; }
        if (++i >= body.size()) return false;
        switch (body[i]) {
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'u': {
            if (i + 4 >= body.size()) return false;
            unsigned cp = (unsigned)strtoul(body.substr(i + 1, 4).c_str(), nullptr, 16);
            i += 4;
            if (cp >= 0xD800 && cp < 0xDC00 && i + 6 < body.size() && body[i + 1] == '\\' && body[i + 2] == 'u') {
                unsigned lo = (unsigned)strtoul(body.substr(i + 3, 4).c_str(), nullptr, 16);
                if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); i += 6; }
            }
            if (cp < 0x80) out += (char)cp;
            else if (cp < 0x800) { out += (char)(0xC0 | cp >> 6); out += (char)(0x80 | (cp & 63)); }
            else if (cp < 0x10000) { out += (char)(0xE0 | cp >> 12); out += (char)(0x80 | (cp >> 6 & 63)); out += (char)(0x80 | (cp & 63)); }
            else { out += (char)(0xF0 | cp >> 18); out += (char)(0x80 | (cp >> 12 & 63)); out += (char)(0x80 | (cp >> 6 & 63)); out += (char)(0x80 | (cp & 63)); }
            break;
        }
        default: out += body[i]; break;   // \" \\ \/
        }
    }
    return false;
}

bool parseFlatJson(const std::string& body, std::vector<std::pair<std::string, std::string>>& out) {
    size_t i = body.find('{');
    if (i == std::string::npos) return false;
    for (i++; i < body.size();) {
        while (i < body.size() && (body[i] == ',' || isspace((unsigned char)body[i]))) i++;
        if (i >= body.size() || body[i] == '}') break;
        std::string key;
        if (!readStr(body, i, key)) return false;
        while (i < body.size() && isspace((unsigned char)body[i])) i++;
        if (i >= body.size() || body[i] != ':') return false;
        i++;
        while (i < body.size() && isspace((unsigned char)body[i])) i++;
        std::string val;
        if (i < body.size() && body[i] == '"') {
            if (!readStr(body, i, val)) return false;   // the text, without the quotes
        } else {
            size_t ve = i;
            while (ve < body.size() && body[ve] != ',' && body[ve] != '}') ve++;
            val = trim(body.substr(i, ve - i));
            i = ve;
        }
        out.emplace_back(key, val);
    }
    return true;
}

std::string jsonEscape(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
        case '"':  o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n";  break;
        case '\r': o += "\\r";  break;
        case '\t': o += "\\t";  break;
        default:
            if ((unsigned char)c < 0x20) { char u[8]; snprintf(u, sizeof u, "\\u%04x", c); o += u; }
            else o += c;
            break;
        }
    }
    return o;
}

// A number, bool or null stays raw. Anything else is a string.
std::string jsonValue(const std::string& v) {
    if (v == "true" || v == "false" || v == "null") return v;
    if (!v.empty()) {
        char* end = nullptr;
        strtod(v.c_str(), &end);
        if (end && *end == 0) return v;
    }
    return "\"" + jsonEscape(v) + "\"";
}

std::string flatJson(const std::vector<std::pair<std::string, std::string>>& kv) {
    std::string out = "{";
    bool first = true;
    for (auto& p : kv) {
        if (!first) out += ",";
        first = false;
        out += "\"" + jsonEscape(p.first) + "\":" + jsonValue(p.second);
    }
    out += "}";
    return out;
}

// /config, /config/, /config?x=1 -- not /configure.
bool isConfigPath(std::wstring path) {
    size_t q = path.find(L'?');
    if (q != std::wstring::npos) path.resize(q);
    while (!path.empty() && path.back() == L'/') path.pop_back();
    return path.size() >= 7 && _wcsicmp(path.c_str() + path.size() - 7, L"/config") == 0;
}

// The object after "configs", or the body itself if it is already flat.
std::string configsObject(const std::string& body) {
    size_t at = body.find("\"configs\"");
    if (at == std::string::npos) return body;
    size_t open = body.find('{', at);
    if (open == std::string::npos) return "";
    std::string skip;
    for (size_t i = open + 1; i < body.size();) {   // the first } outside a string closes it
        if (body[i] == '"') { if (!readStr(body, i, skip)) return ""; continue; }
        if (body[i] == '}') return body.substr(open, i - open + 1);
        i++;
    }
    return "";
}

std::string readFile(const std::wstring& path) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) return {};
    std::string s;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    return s;
}

std::mutex g_cfgLock;
std::vector<std::pair<std::string, std::string>> g_serverConfigs;
std::string g_panel;               // the tablet page, served from disk

// What the server pushes at the game: the review questions ("How do you feel
// about the income generated by Company Taxis?"), the leaderboard, and the
// rest. It arrives as JSON and the game draws it in its own widgets, so there
// is no HTML to inject into -- the panel shows it instead.
struct Captured { std::string path, body; };
std::mutex g_capLock;
std::vector<Captured> g_captured;

bool looksInteresting(const std::wstring& path, const std::string& body) {
    std::string lp = lower(toNarrow(path)), lb = lower(body);
    if (lp.rfind("/event", 0) == 0) return true;
    static const char* keys[] = {"leaderboard", "leader_board", "feedback", "review", "question"};
    for (const char* k : keys)
        if (lb.find(k) != std::string::npos) return true;
    return false;
}

void capture(const std::wstring& path, const std::string& body) {
    if (body.empty() || body.size() > 200000) return;
    std::string p = toNarrow(path);
    std::lock_guard<std::mutex> g(g_capLock);
    for (auto& c : g_captured)
        if (c.path == p) { c.body = body; return; }
    g_captured.push_back({p, body});
    while (g_captured.size() > 8) g_captured.erase(g_captured.begin());
}

void rememberConfigs(const std::string& body) {
    std::vector<std::pair<std::string, std::string>> vars;
    if (!parseFlatJson(configsObject(body), vars) || vars.empty()) return;
    std::lock_guard<std::mutex> g(g_cfgLock);
    g_serverConfigs = std::move(vars);
}

std::vector<std::pair<std::string, std::string>> cvarOverrides();

std::vector<std::pair<std::string, std::string>> mergedConfigs() {
    std::vector<std::pair<std::string, std::string>> base;
    {
        std::lock_guard<std::mutex> g(g_cfgLock);
        base = g_serverConfigs;
    }
    for (auto& o : cvarOverrides()) {
        bool replaced = false;
        for (auto& s : base)
            if (s.first == o.first) { s.second = o.second; replaced = true; break; }
        if (!replaced) base.push_back(o);
    }
    return base;
}

std::wstring cfgIni() { return iniPath(L"mt_net.ini"); }

// The console variables we want the game to run with, from [CVars].
std::vector<std::pair<std::string, std::string>> cvarOverrides() {
    std::vector<std::pair<std::string, std::string>> out;
    for (std::wstring& line : ini::sectionLines(cfgIni(), L"CVars")) {
        size_t eq = line.find(L'=');
        if (eq == std::wstring::npos) continue;
        out.emplace_back(toNarrow(line.substr(0, eq)), toNarrow(line.substr(eq + 1)));
    }
    return out;
}

// Put our console variables into the config the server sent, and hand it back.
// The game reads this and applies them -- that is how MTNet has always worked:
// the numbers the game runs with come from the config, not from a local file.
std::string temperConfig(const std::string& body, const std::vector<std::pair<std::string, std::string>>& ours) {
    size_t at = body.find("\"configs\"");
    if (at == std::string::npos) return body;
    size_t open = body.find('{', at);
    if (open == std::string::npos) return body;
    size_t close = body.find('}', open);
    if (close == std::string::npos) return body;

    std::vector<std::pair<std::string, std::string>> server;
    if (!parseFlatJson(body.substr(open, close - open + 1), server)) return body;

    // Ours win over the server's, key by key.
    for (auto& o : ours) {
        bool replaced = false;
        for (auto& s : server) {
            if (s.first == o.first) { s.second = o.second; replaced = true; break; }
        }
        if (!replaced) server.push_back(o);
    }

    std::string rebuilt = "{";
    bool first = true;
    for (auto& p : server) {
        if (!first) rebuilt += ",";
        first = false;
        rebuilt += "\"" + jsonEscape(p.first) + "\":" + jsonValue(p.second);
    }
    rebuilt += "}";
    return body.substr(0, open) + rebuilt + body.substr(close + 1);
}

// The gear icon is for the client. A dedicated server has no page to inject
// into; it opens a panel on its own port, and that panel is the only place a
// password exists. The client proxy stays open -- it only listens on localhost.
bool serverExe(const wchar_t* path) { return path && wcsstr(path, L"MotorTownServer") != nullptr; }

bool dedicatedServer() {
    wchar_t exe[MAX_PATH];
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    return serverExe(exe);
}

bool sameSecret(const std::string& a, const std::string& b) {
    size_t n = a.size() > b.size() ? a.size() : b.size();
    unsigned diff = (unsigned)a.size() ^ (unsigned)b.size();
    for (size_t i = 0; i < n; i++) {
        unsigned ca = i < a.size() ? (unsigned char)a[i] : 0;
        unsigned cb = i < b.size() ? (unsigned char)b[i] : 0;
        diff |= ca ^ cb;
    }
    return diff == 0;
}

std::string randomText(int n) {
    static const char* alphabet = "ABCDEFGHJKLMNPQRSTUVWXYZabcdefghijkmnopqrstuvwxyz23456789";
    const int m = 55;
    std::string out(n, 'x');
    std::vector<unsigned char> buf(n);
    if (BCryptGenRandom(nullptr, buf.data(), (ULONG)buf.size(), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
        return "";
    for (int i = 0; i < n; i++) out[i] = alphabet[buf[i] % m];
    return out;
}
struct Template {
    std::string name, title, description, author, created;
    std::vector<std::pair<std::string, std::string>> configs;
};
std::string templateFileName(const std::string& s);
std::string templateJson(const Template& t);
std::string jsonString(const std::string& body, const char* key);
int unhide(std::string& body);
bool selfCheck() {
    std::vector<std::pair<std::string, std::string>> ours{{"mh.x", "9"}};
    std::string got = temperConfig("{\"configs\":{\"mh.x\":1,\"mh.y\":2}}", ours);
    bool ok = got.find("\"mh.x\":9") != std::string::npos &&
              got.find("\"mh.y\":2") != std::string::npos &&
              got.find("\"mh.x\":1") == std::string::npos;
    std::vector<std::pair<std::string, std::string>> parsed;
    ok = ok && parseFlatJson("{\"a\":1,\"b\":\"x\"}", parsed) && parsed.size() == 2 &&
         parsed[0].first == "a" && parsed[0].second == "1" && parsed[1].second == "x";
    ok = ok && jsonValue("9") == "9" && jsonValue("hi") == "\"hi\"";
    ok = ok && isConfigPath(L"/config") && isConfigPath(L"/config?x=1") &&
         isConfigPath(L"/v1/config/") && !isConfigPath(L"/configure");
    ok = ok && sameSecret("abc", "abc") && !sameSecret("abc", "abd") && !sameSecret("ab", "abc");
    ok = ok && serverExe(L"C:\\srv\\MotorTownServer-Win64-Shipping.exe") &&
         !serverExe(L"C:\\game\\MotorTown-Win64-Shipping.exe");
    std::string rnd = randomText(20);
    ok = ok && rnd.size() == 20;
    std::string hosts = "{\"hosts\":[{\"hide\":2,\"x\":1},{\"hide\":0},{\"hide\":12}]}";
    ok = ok && unhide(hosts) == 1 && hosts == "{\"hosts\":[{\"hide\":0,\"x\":1},{\"hide\":0},{\"hide\":12}]}";
    // template editing: escaped strings survive, names cannot leave the folder, a file reads back as it was written
    parsed.clear();
    ok = ok && parseFlatJson("{\"a \\\"b\\\"\":\"x\\\\y\\u00e9}\"}", parsed) && parsed.size() == 1 &&
         parsed[0].first == "a \"b\"" && parsed[0].second == "x\\y\xc3\xa9}";
    ok = ok && jsonString("{\"title\" : \"say \\\"hi\\\"\"}", "title") == "say \"hi\"";
    ok = ok && configsObject("{\"configs\":{\"a\":\"}\",\"b\":2},\"z\":1}") == "{\"a\":\"}\",\"b\":2}";
    ok = ok && templateFileName("..\\..\\Evil/Name x10!") == "evil_name_x10" && templateFileName("../").empty();
    Template rt{"t", "T \"q\"", "line\nbreak", "me", "2026-11-26T00:00:00", {{"mh.a", "1"}, {"r.b", "on"}}};
    std::string rtj = templateJson(rt);
    std::vector<std::pair<std::string, std::string>> rtc;
    ok = ok && jsonString(rtj, "title") == rt.title && jsonString(rtj, "description") == rt.description &&
         parseFlatJson(configsObject(rtj), rtc) && rtc == rt.configs;
    MT_LOG("self-check: %s", ok ? "ok" : "FAILED");
    return ok;
}

// Write the console variables the game is running with to a file, so they can
// be read (and changed) outside the game.
void exportCvars(const std::string& body) {
    size_t at = body.find("\"configs\"");
    if (at == std::string::npos) return;
    size_t open = body.find('{', at);
    if (open == std::string::npos) return;
    size_t close = body.find('}', open);
    if (close == std::string::npos) return;
    std::vector<std::pair<std::string, std::string>> vars;
    if (!parseFlatJson(body.substr(open, close - open + 1), vars)) return;
    std::wstring path = gameDir() + L"mt_net_cvars.txt";
    FILE* f = _wfopen(path.c_str(), L"w");
    if (!f) return;
    fprintf(f, "; the console variables the game is running with, written by MTNet\n");
    for (auto& v : vars) fprintf(f, "%s=%s\n", v.first.c_str(), v.second.c_str());
    fclose(f);
    MT_LOG("%zu console variable(s) exported to mt_net_cvars.txt", vars.size());
}

// What the gear panel asks for: {"configs": { ...server, ours win... }}.
std::string cvarJson() {
    return "{\"configs\":" + flatJson(mergedConfigs()) + "}";
}

// Save a config payload into [CVars]. The panel sends {"configs": {...}}.
// The section is rewritten, so a key the panel removed does not linger.
bool saveCvars(const std::string& body) {
    std::vector<std::pair<std::string, std::string>> kv;
    if (!parseFlatJson(configsObject(body), kv)) return false;
    std::wstring ini = cfgIni();
    WritePrivateProfileStringW(L"CVars", nullptr, nullptr, ini.c_str());
    for (auto& p : kv)
        WritePrivateProfileStringW(L"CVars", toWide(p.first).c_str(), toWide(p.second).c_str(), ini.c_str());
    MT_LOG("%zu console variable(s) saved", kv.size());
    return true;
}

// ---- HTTP, the small part of it ----
std::string panelPage();   // the panel page, read fresh on every request

struct Request {
    std::string method, target, version, headers, body;
};

std::string headerValue(const std::string& headers, const char* name) {
    std::string want = lower(name);
    size_t i = 0;
    while (i < headers.size()) {
        size_t eol = headers.find("\r\n", i);
        if (eol == std::string::npos) eol = headers.size();
        std::string line = headers.substr(i, eol - i);
        size_t colon = line.find(':');
        if (colon != std::string::npos && lower(line.substr(0, colon)) == want)
            return trim(line.substr(colon + 1));
        i = eol + 2;
    }
    return "";
}

// Read one request off a socket. Returns false if the peer hung up.
bool readRequest(SOCKET s, Request& req) {
    std::string buf;
    char tmp[8192];
    size_t headEnd = std::string::npos;
    while (headEnd == std::string::npos) {
        int n = recv(s, tmp, sizeof tmp, 0);
        if (n <= 0) return false;
        buf.append(tmp, n);
        headEnd = buf.find("\r\n\r\n");
        if (buf.size() > 1 << 20) return false;
    }
    size_t lineEnd = buf.find("\r\n");
    std::string line = buf.substr(0, lineEnd);
    size_t sp1 = line.find(' '), sp2 = line.find(' ', sp1 + 1);
    if (sp1 == std::string::npos || sp2 == std::string::npos) return false;
    req.method = line.substr(0, sp1);
    req.target = line.substr(sp1 + 1, sp2 - sp1 - 1);
    req.version = line.substr(sp2 + 1);
    size_t bodyStart = headEnd + 4;
    req.headers = buf.substr(lineEnd + 2, headEnd - lineEnd - 2);

    size_t want = 0;
    std::string len = headerValue(req.headers, "content-length");
    if (!len.empty()) want = (size_t)atoll(len.c_str());
    while (buf.size() - bodyStart < want) {
        int n = recv(s, tmp, sizeof tmp, 0);
        if (n <= 0) break;
        buf.append(tmp, n);
    }
    size_t have = buf.size() - bodyStart;
    req.body = buf.substr(bodyStart, want && have > want ? want : have);
    return true;
}

bool sendAll(SOCKET s, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        int n = send(s, data.data() + sent, (int)(data.size() - sent), 0);
        if (n <= 0) return false;
        sent += n;
    }
    return true;
}

// The client's own headers, minus the ones that belong to the hop to us.
// The session cookie is in here, so it has to go on to the real server.
std::string upstreamHeaders(const std::string& headers) {
    std::string out;
    size_t i = 0;
    while (i < headers.size()) {
        size_t eol = headers.find("\r\n", i);
        if (eol == std::string::npos) eol = headers.size();
        std::string line = headers.substr(i, eol - i);
        i = eol + 2;
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        std::string name = lower(trim(line.substr(0, colon)));
        if (name == "host" || name == "connection" || name == "content-length" ||
            name == "accept-encoding" || name == "proxy-connection")
            continue;
        out += line + "\r\n";
    }
    return out;
}

// Forward one request upstream and relay the answer.
// inject: the web port. HTML answers get the gear icon inserted.
std::string forward(const std::wstring& target, const Request& req, bool inject) {
    std::wstring t = target;
    bool secure = t.rfind(L"https://", 0) == 0;
    if (secure) t = t.substr(8);
    else if (t.rfind(L"http://", 0) == 0) t = t.substr(7);
    size_t slash = t.find(L'/');
    std::wstring host = slash == std::wstring::npos ? t : t.substr(0, slash);
    std::wstring path = slash == std::wstring::npos ? L"/" : t.substr(slash);
    if (!req.target.empty() && req.target[0] == '/') path = toWide(req.target);
    int port = secure ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT;
    size_t colon = host.find(L':');
    if (colon != std::wstring::npos) { port = _wtoi(host.c_str() + colon + 1); host = host.substr(0, colon); }

    const char* bad = "HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\n\r\n";
    HINTERNET session = WinHttpOpen(L"Mozilla/5.0 (Windows NT 10.0; Win64; x64) MTNet/1.0",
                                    WINHTTP_ACCESS_TYPE_NO_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return bad;
    // The game is waiting on our answer, so do not wait long for the real one.
    DWORD connect = 10000, receive = 15000;
    WinHttpSetOption(session, WINHTTP_OPTION_CONNECT_TIMEOUT, &connect, sizeof connect);
    WinHttpSetOption(session, WINHTTP_OPTION_RECEIVE_TIMEOUT, &receive, sizeof receive);
    HINTERNET conn = WinHttpConnect(session, host.c_str(), (INTERNET_PORT)port, 0);
    HINTERNET reqH = conn ? WinHttpOpenRequest(conn, req.method == "GET" ? L"GET" : L"POST", path.c_str(),
                                               nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                               secure ? WINHTTP_FLAG_SECURE : 0) : nullptr;
    std::string answer;
    if (reqH) {
        std::wstring type = toWide(headerValue(req.headers, "content-type"));
        if (type.empty()) type = L"application/json";
        // WinHTTP wants whole header lines -- a bare content type is an
        // invalid parameter, and every request would come back 502.
        std::wstring headers = L"Content-Type: " + type + L"\r\n";
        std::wstring extra = toWide(upstreamHeaders(req.headers));
        if (!extra.empty()) headers += extra;
        headers += L"\r\n";
        if (WinHttpSendRequest(reqH, headers.c_str(), -1, (LPVOID)req.body.data(),
                                (DWORD)req.body.size(), (DWORD)req.body.size(), 0)) {
            WinHttpReceiveResponse(reqH, nullptr);
            DWORD status = 0, size = sizeof status;
            WinHttpQueryHeaders(reqH, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                WINHTTP_HEADER_NAME_BY_INDEX, &status, &size, WINHTTP_NO_HEADER_INDEX);
            DWORD len = 0;
            WinHttpQueryDataAvailable(reqH, &len);
            std::string body;
            while (len > 0) {
                DWORD got = 0;
                std::vector<char> chunk(len);
                if (!WinHttpReadData(reqH, chunk.data(), len, &got)) break;
                body.append(chunk.data(), got);
                len = 0;
                WinHttpQueryDataAvailable(reqH, &len);
            }
            if (looksInteresting(path, body)) capture(path, body);
            wchar_t ctypeW[256] = {0};
            DWORD ctLen = sizeof ctypeW;
            std::string contentType = "application/octet-stream";
            if (WinHttpQueryHeaders(reqH, WINHTTP_QUERY_CONTENT_TYPE, WINHTTP_HEADER_NAME_BY_INDEX,
                                    ctypeW, &ctLen, WINHTTP_NO_HEADER_INDEX) && ctypeW[0])
                contentType = toNarrow(ctypeW);
            std::string typeLow = lower(contentType);
            // The config is where the console variables live: ours go into it,
            // and what the game ends up running with is written out.
            if (isConfigPath(path) || (typeLow.find("json") != std::string::npos &&
                                       body.find("\"configs\"") != std::string::npos)) {
                rememberConfigs(body);
                body = temperConfig(body, cvarOverrides());
                exportCvars(body);
                MT_LOG("config: status %lu, %zu bytes", status, body.size());
            }
            if (g_cfg.showHidden && req.target.substr(0, req.target.find('?')) == "/hosts") {
                int shown = unhide(body);
                if (shown) MT_LOG("server list: %d hidden server(s) shown", shown);
            }
            // Give the game its cookies back.
            wchar_t cookie[2048] = {0};
            DWORD clen = sizeof cookie;
            std::string extraOut;
            if (WinHttpQueryHeaders(reqH, WINHTTP_QUERY_SET_COOKIE, WINHTTP_HEADER_NAME_BY_INDEX,
                                    cookie, &clen, WINHTTP_NO_HEADER_INDEX) && cookie[0])
                extraOut = "Set-Cookie: " + toNarrow(cookie) + "\r\n";
            answer = "HTTP/1.1 " + std::to_string(status) + " OK\r\n" + extraOut +
                     "Content-Type: " + contentType + "\r\nContent-Length: " +
                     std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
        } else {
            MT_LOG("upstream %ls: send failed (%lu)", host.c_str(), GetLastError());
        }
        WinHttpCloseHandle(reqH);
    } else {
        MT_LOG("upstream %ls: no request (%lu)", host.c_str(), GetLastError());
    }
    if (conn) WinHttpCloseHandle(conn);
    WinHttpCloseHandle(session);
    return answer.empty() ? std::string(bad) : answer;
}

// A response with the headers a client needs, for pages we serve ourselves.
std::string httpRaw(const std::string& status, const std::string& type, const std::string& body, const std::string& extra = "");

// ---- the templates: the player's saved configurations ----
// They live in mt_net_templates\*.json next to the game exe, in MTNet's own
// format: {"title": "...", "configs": {...}}.
std::wstring templatesDir() { return gameDir() + L"mt_net_templates"; }

std::string jsonString(const std::string& body, const char* key) {
    std::string pat = std::string("\"") + key + "\"";
    size_t at = body.find(pat);
    if (at == std::string::npos) return "";
    size_t i = at + pat.size();
    while (i < body.size() && isspace((unsigned char)body[i])) i++;
    if (i >= body.size() || body[i] != ':') return "";
    for (i++; i < body.size() && isspace((unsigned char)body[i]); i++) {}
    std::string out;
    return readStr(body, i, out) ? out : "";
}


std::vector<Template> loadTemplates() {
    std::vector<Template> out;
    WIN32_FIND_DATAW fd;
    std::wstring pattern = templatesDir() + L"\\*.json";
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        std::wstring path = templatesDir() + L"\\" + fd.cFileName;
        std::string body = readFile(path);
        if (body.empty()) continue;
        Template t;
        std::wstring file = fd.cFileName;
        t.name = toNarrow(file.substr(0, file.find(L'.')));
        t.title = jsonString(body, "title");
        t.description = jsonString(body, "description");
        t.author = jsonString(body, "author");
        t.created = jsonString(body, "created");
        if (!parseFlatJson(configsObject(body), t.configs)) t.configs.clear();
        out.push_back(t);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

// ---- editing templates from the panel (2026-11-26) ----
// A new name becomes a file name: lower case, [a-z0-9_] only, so nothing can leave the folder. An existing
// template is only ever found by its name in the folder listing, never by a path built from the request.
std::string templateFileName(const std::string& s) {
    std::string o;
    for (char c : s) {
        char l = (char)tolower((unsigned char)c);
        bool ok = (l >= 'a' && l <= 'z') || (l >= '0' && l <= '9');
        if (ok) o += l;
        else if (!o.empty() && o.back() != '_') o += '_';
        if (o.size() >= 60) break;
    }
    while (!o.empty() && o.back() == '_') o.pop_back();
    return o;
}

std::string templateJson(const Template& t) {
    std::string o = "{\n  \"title\": \"" + jsonEscape(t.title) + "\",\n  \"description\": \"" + jsonEscape(t.description) +
                    "\",\n  \"author\": \"" + jsonEscape(t.author) + "\",\n  \"created\": \"" + jsonEscape(t.created) +
                    "\",\n  \"configs\": {";
    for (size_t i = 0; i < t.configs.size(); i++)
        o += std::string(i ? "," : "") + "\n    \"" + jsonEscape(t.configs[i].first) + "\": " + jsonValue(t.configs[i].second);
    return o + (t.configs.empty() ? "}\n}\n" : "\n  }\n}\n");
}

bool templateExists(const std::string& name) {
    return GetFileAttributesW((templatesDir() + L"\\" + toWide(name) + L".json").c_str()) != INVALID_FILE_ATTRIBUTES;
}

bool writeTemplate(const Template& t) {
    CreateDirectoryW(templatesDir().c_str(), nullptr);
    std::wstring path = templatesDir() + L"\\" + toWide(t.name) + L".json", tmp = path + L".tmp";
    FILE* f = _wfopen(tmp.c_str(), L"wb");
    if (!f) return false;
    std::string body = templateJson(t);
    bool ok = fwrite(body.data(), 1, body.size(), f) == body.size();
    ok = fclose(f) == 0 && ok;
    if (ok) ok = MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING) != 0;
    if (!ok) DeleteFileW(tmp.c_str());
    return ok;
}

const Template* findTemplate(const std::vector<Template>& ts, const std::string& name) {
    for (auto& t : ts) if (!name.empty() && t.name == name) return &t;
    return nullptr;
}

std::string nowIso() {
    SYSTEMTIME st;
    GetLocalTime(&st);
    char b[32];
    snprintf(b, sizeof b, "%04d-%02d-%02dT%02d:%02d:%02d", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return b;
}

std::string tplAnswer(const char* status, const std::string& message, const std::string& name = "") {
    return std::string("{\"status\":\"") + status + "\",\"message\":\"" + jsonEscape(message) + "\"" +
           (name.empty() ? "" : ",\"name\":\"" + jsonEscape(name) + "\"") + "}";
}

// {"original": "<name or empty>", "name", "title", "description", "author", "configs": {...}, "overwrite": true}
// No original: a new template. Original = name: saved in place. Original != name: renamed (new file, old one removed).
std::string saveTemplate(const std::string& body) {
    Template t;
    t.title = trim(jsonString(body, "title"));
    t.description = jsonString(body, "description");
    t.author = trim(jsonString(body, "author"));
    std::string original = jsonString(body, "original");
    std::string wanted = jsonString(body, "name");
    t.name = templateFileName(wanted.empty() ? t.title : wanted);
    bool overwrite = body.find("\"overwrite\":true") != std::string::npos;
    if (t.name.empty()) return tplAnswer("error", "Give the template a name (letters or digits).");
    if (body.find("\"configs\"") == std::string::npos || !parseFlatJson(configsObject(body), t.configs))
        return tplAnswer("error", "Could not read the template's variables.");
    for (auto& p : t.configs) {   // applying writes them as ini lines: key=value
        bool ok = p.first.find('.') != std::string::npos;
        for (char c : p.first) ok = ok && (isalnum((unsigned char)c) || c == '_' || c == '.');
        if (!ok) return tplAnswer("error", "\"" + p.first + "\" is not a console variable name.");
        if (p.second.find_first_of("\r\n") != std::string::npos)
            return tplAnswer("error", "The value of " + p.first + " has a line break in it.");
    }
    if (t.title.empty()) t.title = t.name;
    std::vector<Template> ts = loadTemplates();
    const Template* old = findTemplate(ts, original);
    if (!original.empty() && !old) return tplAnswer("error", "There is no template called " + original + " any more.");
    if ((!old || old->name != t.name) && findTemplate(ts, t.name) && !overwrite)
        return tplAnswer("exists", "A template called " + t.name + " already exists.", t.name);
    t.created = old && !old->created.empty() ? old->created : nowIso();
    if (!writeTemplate(t)) return tplAnswer("error", "Could not write " + t.name + ".json.");
    if (old && old->name != t.name) DeleteFileW((templatesDir() + L"\\" + toWide(old->name) + L".json").c_str());
    MT_LOG("template %s %s: %zu variable(s)", t.name.c_str(), old ? (old->name != t.name ? "renamed" : "saved") : "created",
           t.configs.size());
    return tplAnswer("saved", t.title + " saved.", t.name);
}

std::string duplicateTemplate(const std::string& body) {
    std::vector<Template> ts = loadTemplates();
    const Template* src = findTemplate(ts, jsonString(body, "name"));
    if (!src) return tplAnswer("error", "No template called that.");
    Template t = *src;
    std::string base = templateFileName(src->name + "_copy");
    t.name = base;
    for (int n = 2; findTemplate(ts, t.name) || templateExists(t.name); n++) t.name = base + std::to_string(n);
    t.title = (src->title.empty() ? src->name : src->title) + " (copy)";
    t.created = nowIso();
    if (!writeTemplate(t)) return tplAnswer("error", "Could not write " + t.name + ".json.");
    MT_LOG("template %s duplicated as %s", src->name.c_str(), t.name.c_str());
    return tplAnswer("saved", t.title + " created.", t.name);
}

std::string deleteTemplate(const std::string& body) {
    std::vector<Template> ts = loadTemplates();
    const Template* t = findTemplate(ts, jsonString(body, "name"));
    if (!t) return tplAnswer("error", "No template called that.");
    if (!DeleteFileW((templatesDir() + L"\\" + toWide(t->name) + L".json").c_str()))
        return tplAnswer("error", "Could not delete " + t->name + ".json.");
    MT_LOG("template %s deleted", t->name.c_str());
    return tplAnswer("deleted", (t->title.empty() ? t->name : t->title) + " deleted.", t->name);
}

// The file as it is on disk, for Copy JSON.
std::string exportTemplate(const std::string& body) {
    std::vector<Template> ts = loadTemplates();
    const Template* t = findTemplate(ts, jsonString(body, "name"));
    if (!t) return tplAnswer("error", "No template called that.");
    return "{\"status\":\"ok\",\"name\":\"" + jsonEscape(t->name) + "\",\"json\":\"" +
           jsonEscape(readFile(templatesDir() + L"\\" + toWide(t->name) + L".json")) + "\"}";
}

// ---- the engine's console variables ----
// They are registered by FName, so their names are entries in the engine's
// name pool -- not strings in the binary (an earlier version scanned the exe
// and found 149 dotted strings that were not console variables at all).
// A console variable's name is a short lower-case prefix, a dot, and a name:
// r.ScreenPercentage, t.MaxFPS, fx.NiagaraAllowComputeShaders.
bool isCVarName(const std::string& s) {
    size_t dot = s.find('.');
    if (dot == std::string::npos || dot == 0 || dot > 6) return false;
    for (size_t i = 0; i < dot; i++) {
        char c = s[i];
        if (c < 'a' || c > 'z') return false;
    }
    for (size_t i = dot + 1; i < s.size(); i++) {
        char c = s[i];
        if (!isalnum((unsigned char)c) && c != '_') return false;
    }
    return true;
}

int collectCVar(const char* name, void* ctx) {
    auto* out = (std::vector<std::string>*)ctx;
    std::string s(name);
    if (isCVarName(s)) out->push_back(s);
    return 0;
}

std::vector<std::string> engineCVars() {
    // Not cached: the game registers console variables as their modules load,
    // so the catalogue grows while it runs (t.* and wp.* appear once the
    // world and the engine's own modules are up). Each request walks the
    // pool again, which is a few milliseconds on a background thread.
    std::vector<std::string> out;
    api->pool_names(collectCVar, &out);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    MT_LOG("engine catalogue: %zu console variable name(s) out of the name pool", out.size());
    return out;
}

// A catalogue name is stricter than a live FName hit: the module scan sees a
// lot of dotted tokens, so a name must look like a real cvar -- a PascalCase
// word with at least two lower-case letters (drops hash-like junk: t.0E, a.a4a).
bool catalogueName(const std::string& s) {
    size_t dot = s.find('.');
    if (dot == std::string::npos || dot == 0 || dot > 6) return false;
    if (s.find('.', dot + 1) != std::string::npos) return false;
    for (size_t i = 0; i < dot; i++) if (s[i] < 'a' || s[i] > 'z') return false;
    std::string n = s.substr(dot + 1);
    if (n.size() < 3 || !isalpha((unsigned char)n[0])) return false;
    int lower = 0;
    for (char c : n) {
        if (!isalnum((unsigned char)c) && c != '_') return false;
        if (c >= 'a' && c <= 'z') lower++;
    }
    return lower >= 2;
}

void harvestCVars(const std::string& run, std::vector<std::string>& out) {
    size_t i = 0, n = run.size();
    while (i < n) {
        char c = run[i];
        if (!(isalnum((unsigned char)c) || c == '_' || c == '.')) { i++; continue; }
        size_t j = i;
        while (j < n && (isalnum((unsigned char)run[j]) || run[j] == '_' || run[j] == '.')) j++;
        std::string t = run.substr(i, j - i);
        if (t.size() >= 3 && t.size() <= 48 && catalogueName(t)) out.push_back(t);
        i = j;
    }
}

// The engine's full console-variable catalogue (2500+ names, Motor Town's own
// mh.* among them) lives as string literals in the game module -- names the
// FName pool never holds. Scanned by shape from the data sections, no offsets.
// Cached once: compiled-in literals do not change after load.
std::vector<std::string> moduleCVars() {
    static std::vector<std::string> cache;
    static std::once_flag once;
    std::call_once(once, [] {
        auto base = (const uint8_t*)api->module_base();
        if (!base) return;
        auto nt = (const IMAGE_NT_HEADERS*)(base + ((const IMAGE_DOS_HEADER*)base)->e_lfanew);
        auto sec = IMAGE_FIRST_SECTION(nt);
        std::vector<std::string> hits;
        for (int s = 0; s < nt->FileHeader.NumberOfSections; s++, sec++) {
            // String literals live in the data sections; .text is code (noise)
            // and .pdata is unwind tables.
            if (memcmp(sec->Name, ".text", 5) == 0) continue;
            if (memcmp(sec->Name, ".pdata", 6) == 0) continue;
            const uint8_t* lo = base + sec->VirtualAddress;
            size_t n = sec->Misc.VirtualSize;
            std::string run;
            for (size_t i = 0; i < n; i++) {               // 8-bit strings
                uint8_t b = lo[i];
                if (b >= 0x20 && b < 0x7f) run.push_back((char)b);
                else { if (run.size() >= 3) harvestCVars(run, hits); run.clear(); }
            }
            if (run.size() >= 3) harvestCVars(run, hits);
            run.clear();
            for (size_t i = 0; i + 1 < n; i += 2) {        // UTF-16LE strings
                if (lo[i + 1] == 0 && lo[i] >= 0x20 && lo[i] < 0x7f) run.push_back((char)lo[i]);
                else { if (run.size() >= 3) harvestCVars(run, hits); run.clear(); }
            }
            if (run.size() >= 3) harvestCVars(run, hits);
        }
        std::sort(hits.begin(), hits.end());
        hits.erase(std::unique(hits.begin(), hits.end()), hits.end());
        cache.swap(hits);
        MT_LOG("engine catalogue: %zu console variable name(s) scanned from the game module", cache.size());
    });
    return cache;
}

// ---- temper: requests answered here instead of going to the game's server ----
// The Python MTNet's "silence" templates, rebuilt: blocking the game's metrics posts was worth 12-20% fps to the
// user. A rule is "METHOD /path", * a wildcard, kept in mt_net.ini [Temper] as key=1/0; [MTNet] Temper is the master
// switch. Both change live from the panel's Network page. Every request is counted, with how long the real server
// took to answer, so a new candidate shows up there before anyone writes a rule for it.
struct Rule { std::string key; bool on; long hits; };
struct Seen { long count = 0, silenced = 0; long long bytes = 0; double ms = 0, worstMs = 0; DWORD last = 0; };
std::mutex g_tLock;
std::vector<Rule> g_rules;
std::map<std::string, Seen> g_seen;
std::atomic<bool> g_temper{true};
const char* const kDefaultRules[] = {"POST /event/*", "POST /log", "POST /workshop/installed", "POST /vehicles",
                                     "POST /character", "POST /building", "POST /account_modify",
                                     "POST /add_playtime"};

bool globMatch(const char* p, const char* s) {
    if (!*p) return !*s;
    if (*p == '*') return globMatch(p + 1, s) || (*s && globMatch(p, s + 1));
    return *s == *p && globMatch(p + 1, s + 1);
}
void loadRules() {
    std::vector<wchar_t> buf(32768);
    DWORD n = GetPrivateProfileSectionW(L"Temper", buf.data(), (DWORD)buf.size(), cfgIni().c_str());
    std::lock_guard<std::mutex> g(g_tLock);
    g_rules.clear();
    for (const wchar_t* e = buf.data(); n && *e; e += wcslen(e) + 1) {
        std::string line = toNarrow(e);
        size_t eq = line.rfind('=');
        if (eq == std::string::npos) continue;
        g_rules.push_back({trim(line.substr(0, eq)), trim(line.substr(eq + 1)) != "0", 0});
    }
    if (g_rules.empty())
        for (const char* k : kDefaultRules) {
            g_rules.push_back({k, true, 0});
            WritePrivateProfileStringW(L"Temper", toWide(k).c_str(), L"1", cfgIni().c_str());
        }
    g_temper = iniNum(L"mt_net.ini", L"MTNet", L"Temper", 1) != 0;
    MT_LOG("temper %s: %zu rule(s)", g_temper ? "on" : "OFF", g_rules.size());
}
// The rule that silences this request, or "" to forward it.
std::string silencedBy(const std::string& key) {
    if (!g_temper) return "";
    std::lock_guard<std::mutex> g(g_tLock);
    for (auto& r : g_rules)
        if (r.on && globMatch(r.key.c_str(), key.c_str())) { r.hits++; return r.key; }
    return "";
}
void countRequest(const std::string& key, size_t bytes, bool silenced, double ms) {
    std::lock_guard<std::mutex> g(g_tLock);
    if (g_seen.size() > 300 && !g_seen.count(key)) return;  // ids in paths would grow it without end
    Seen& s = g_seen[key];
    s.count++; s.bytes += bytes; s.last = GetTickCount();
    if (silenced) s.silenced++;
    else { s.ms += ms; if (ms > s.worstMs) s.worstMs = ms; }
}
std::string temperJson() {
    std::lock_guard<std::mutex> g(g_tLock);
    std::string out = std::string("{\"on\":") + (g_temper ? "true" : "false") + ",\"rules\":[";
    for (size_t i = 0; i < g_rules.size(); i++) {
        if (i) out += ",";
        out += "{\"key\":\"" + jsonEscape(g_rules[i].key) + "\",\"on\":" + (g_rules[i].on ? "true" : "false") +
               ",\"hits\":" + std::to_string(g_rules[i].hits) + "}";
    }
    out += "],\"seen\":[";
    DWORD now = GetTickCount();
    bool first = true;
    for (auto& [k, v] : g_seen) {
        long fwd = v.count - v.silenced;
        char b[256];
        snprintf(b, sizeof b, ",\"count\":%ld,\"silenced\":%ld,\"bytes\":%lld,\"avgMs\":%.0f,\"worstMs\":%.0f,\"agoS\":%lu}",
                 v.count, v.silenced, v.bytes, fwd ? v.ms / fwd : 0.0, v.worstMs, (unsigned long)((now - v.last) / 1000));
        out += std::string(first ? "" : ",") + "{\"key\":\"" + jsonEscape(k) + "\"" + b;
        first = false;
    }
    return out + "]}";
}
std::string temperSet(const std::string& body) {
    bool on = body.find("\"on\":true") != std::string::npos;
    std::string key = jsonString(body, "key");
    if (key.empty()) {  // the master switch
        g_temper = on;
        WritePrivateProfileStringW(L"MTNet", L"Temper", on ? L"1" : L"0", cfgIni().c_str());
        MT_LOG("temper switched %s", on ? "ON" : "OFF");
        return temperJson();
    }
    {
        std::lock_guard<std::mutex> g(g_tLock);
        auto it = std::find_if(g_rules.begin(), g_rules.end(), [&](const Rule& r) { return r.key == key; });
        if (it == g_rules.end()) g_rules.push_back({key, on, 0});
        else it->on = on;
    }
    WritePrivateProfileStringW(L"Temper", toWide(key).c_str(), on ? L"1" : L"0", cfgIni().c_str());
    MT_LOG("temper rule %s %s", key.c_str(), on ? "on" : "off");
    return temperJson();
}

// ---- the API the pak's UI talks to ----
std::string apiAnswer(const Request& req) {
    std::string path = req.target;
    size_t q = path.find('?');
    if (q != std::string::npos) path = path.substr(0, q);
    if (path == "/api/get-config") return cvarJson();
    if (path == "/api/temper") return temperJson();
    if (path == "/api/temper-set") return temperSet(req.body);
    if (path == "/api/save-config")
        return saveCvars(req.body)
            ? "{\"status\":\"saved\",\"message\":\"Configuration saved! Restart the game for the numbers to apply.\"}"
            : "{\"status\":\"error\",\"message\":\"could not read that config\"}";
    if (path == "/api/reset-config") {
        WritePrivateProfileStringW(L"CVars", nullptr, nullptr, cfgIni().c_str());
        return "{\"status\":\"reset\",\"message\":\"Configuration reset.\"}";
    }
    if (path == "/api/all-vars") {
        std::vector<std::string> names = moduleCVars();     // the compiled-in catalogue
        std::vector<std::string> live = engineCVars();      // plus whatever is live now
        names.insert(names.end(), live.begin(), live.end());
        std::sort(names.begin(), names.end());
        names.erase(std::unique(names.begin(), names.end()), names.end());
        std::string out = "[";
        for (size_t i = 0; i < names.size(); i++) {
            if (i) out += ",";
            out += "\"" + jsonEscape(names[i]) + "\"";
        }
        out += "]";
        return out;
    }
    if (path == "/api/templates") {
        std::string out = "[";
        std::vector<Template> ts = loadTemplates();
        for (size_t i = 0; i < ts.size(); i++) {
            if (i) out += ",";
            out += "{\"name\":\"" + jsonEscape(ts[i].name) + "\",\"title\":\"" + jsonEscape(ts[i].title) +
                   "\",\"description\":\"" + jsonEscape(ts[i].description) + "\",\"author\":\"" + jsonEscape(ts[i].author) +
                   "\",\"created\":\"" + jsonEscape(ts[i].created) + "\",\"variables\":" + std::to_string(ts[i].configs.size()) +
                   ",\"configs\":" + flatJson(ts[i].configs) + "}";
        }
        out += "]";
        return out;
    }
    if (path == "/api/apply-template") {
        std::string name = jsonString(req.body, "name");
        std::vector<Template> ts = loadTemplates();
        for (auto& t : ts) {
            if (t.name != name) continue;
            WritePrivateProfileStringW(L"CVars", nullptr, nullptr, cfgIni().c_str());
            for (auto& p : t.configs)
                WritePrivateProfileStringW(L"CVars", toWide(p.first).c_str(), toWide(p.second).c_str(), cfgIni().c_str());
            MT_LOG("template %s applied: %zu variable(s)", t.name.c_str(), t.configs.size());
            return "{\"status\":\"applied\",\"message\":\"" +
                   jsonEscape(t.title.empty() ? t.name : t.title) + " applied. It takes effect on the next game start.\"}";
        }
        return "{\"status\":\"error\",\"message\":\"no template called that\"}";
    }
    if (path == "/api/last-events") {
        std::lock_guard<std::mutex> g(g_capLock);
        std::string out = "[";
        for (size_t i = 0; i < g_captured.size(); i++) {
            if (i) out += ",";
            out += "{\"path\":\"" + jsonEscape(g_captured[i].path) + "\",\"body\":\"" +
                   jsonEscape(g_captured[i].body) + "\"}";
        }
        out += "]";
        return out;
    }
    if (path == "/api/template-save") return saveTemplate(req.body);
    if (path == "/api/template-duplicate") return duplicateTemplate(req.body);
    if (path == "/api/template-delete") return deleteTemplate(req.body);
    if (path == "/api/template-export") return exportTemplate(req.body);
    if (path == "/api/ini-cvars") return "{\"configs\":" + flatJson(cvarOverrides()) + "}";   // what [CVars] holds now
    return "";
}

// A response, with the headers a client needs. One request per connection:
// the game is not a browser and does not want keep-alive.
// A response, with the headers a client needs. One request per connection:
// the game is not a browser and does not want keep-alive. Nothing is cached:
// the panel is a page that changes under the player's hands.
// The backend's /hosts marks some servers "hide":2 (2026-11-20: a server with more than 100 slots; full, passworded
// and modded servers stay 0) and the game leaves those out of its list. Rewritten to 0 here: same length, so nothing
// else in the response moves.
int unhide(std::string& body) {
    int n = 0;
    for (size_t at = body.find("\"hide\":"); at != std::string::npos; at = body.find("\"hide\":", at + 7)) {
        size_t v = at + 7;
        if (v < body.size() && body[v] >= '1' && body[v] <= '9' && (v + 1 >= body.size() || !isdigit((unsigned char)body[v + 1]))) { body[v] = '0'; n++; }
    }
    return n;
}

std::string httpAnswer(const std::string& body, const char* status = "200 OK") {
    return "HTTP/1.1 " + std::string(status) + "\r\nContent-Type: application/json\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n" + body;
}

// [MTNet] Dump=1: one file per exchange (request line, headers, body; then the whole response as sent back to the
// game), in plugins\logs\MTNet\traffic\<session start>\, plus index.tsv. The user's own analysis of what goes over
// the wire. Off by default: the files carry the session's auth headers.
std::mutex g_dumpLock;
void dumpExchange(const Request& req, const std::string& answer, const char* what, double ms) {
    static std::wstring dir;
    static int n = 0;
    std::lock_guard<std::mutex> g(g_dumpLock);
    if (dir.empty()) {
        SYSTEMTIME t; GetLocalTime(&t);
        wchar_t stamp[32]; swprintf(stamp, 32, L"%04d-%02d-%02d_%02d-%02d-%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        std::wstring d = gameDir() + L"plugins\\logs";
        CreateDirectoryW(d.c_str(), nullptr); d += L"\\MTNet"; CreateDirectoryW(d.c_str(), nullptr);
        d += L"\\traffic"; CreateDirectoryW(d.c_str(), nullptr); d += L"\\"; d += stamp; CreateDirectoryW(d.c_str(), nullptr);
        dir = d + L"\\";
    }
    std::string path = req.target.substr(0, req.target.find('?')), slug;
    for (char c : path) slug += isalnum((unsigned char)c) ? c : '_';
    if (slug.size() > 60) slug.resize(60);
    char name[128]; snprintf(name, sizeof name, "%05d_%s%s.txt", ++n, req.method.c_str(), slug.c_str());
    SYSTEMTIME t; GetLocalTime(&t);
    char when[32]; snprintf(when, sizeof when, "%02d:%02d:%02d.%03d", t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    if (FILE* f = _wfopen((dir + toWide(name)).c_str(), L"wb")) {
        fprintf(f, "=== %s REQUEST (%s)\n%s %s %s\n%s\n", when, what, req.method.c_str(), req.target.c_str(), req.version.c_str(), req.headers.c_str());
        fwrite(req.body.data(), 1, req.body.size(), f);
        fprintf(f, "\n\n=== RESPONSE (%.0f ms, %zu bytes)\n", ms, answer.size());
        fwrite(answer.data(), 1, answer.size(), f);
        fclose(f);
    }
    size_t sp = answer.find(' '), sp2 = sp == std::string::npos ? sp : answer.find(' ', sp + 1);
    std::string status = sp2 == std::string::npos ? "?" : answer.substr(sp + 1, sp2 - sp - 1);
    if (FILE* f = _wfopen((dir + L"index.tsv").c_str(), L"ab")) {
        if (n == 1) fputs("file\ttime\tmethod\ttarget\thandled\tstatus\tms\trequest_bytes\tresponse_bytes\n", f);
        fprintf(f, "%s\t%s\t%s\t%s\t%s\t%s\t%.0f\t%zu\t%zu\n", name, when, req.method.c_str(), req.target.c_str(), what, status.c_str(), ms, req.body.size(), answer.size());
        fclose(f);
    }
}

void serve(SOCKET client, const std::wstring& target, bool inject) {
    Request req;
    if (!readRequest(client, req)) {
        MT_LOG("accept: a client connected and left without a request");
        closesocket(client);
        return;
    }
    if (g_cfg.log || inject) {
        static std::atomic<int> seen{0};
        if (g_cfg.log || seen.fetch_add(1) < 12) {
            std::lock_guard<std::mutex> g(g_logLock);
            MT_LOG("%s %s", req.method.c_str(), req.target.c_str());
        }
    }
    std::string answer = apiAnswer(req);
    if (!answer.empty()) {
        answer = httpAnswer(answer);                    // our own API
        MT_LOG("api %s -> %zu bytes", req.target.c_str(), answer.size());
    } else if (req.target == "/" || req.target == "/panel" || (req.target.rfind("/panel/", 0) == 0 && isPanelPath(req.target.substr(0, req.target.find('?'))))) {
        // only /panel...: every other path belongs to the real web server
        std::string page = panelPage();
        answer = page.empty() ? httpAnswer("{\"error\":\"panel missing\"}", "404 Not Found")
                              : httpRaw("200 OK", "text/html; charset=utf-8", page);
    } else if (req.target.rfind("/api/", 0) == 0) {
        answer = httpAnswer("{\"error\":\"not found\"}", "404 Not Found");
    } else {
        std::string path = req.target.substr(0, req.target.find('?'));
        std::string key = req.method + " " + path;
        std::string rule = silencedBy(key);
        LARGE_INTEGER f, a, b;
        QueryPerformanceFrequency(&f); QueryPerformanceCounter(&a);
        if (!rule.empty()) {
            answer = httpAnswer("{\"status\":\"silenced\",\"message\":\"Request silenced\"}");
            if (g_cfg.log) MT_LOG("silenced %s (%s, %zu bytes): %.300s", key.c_str(), rule.c_str(), req.body.size(), req.body.c_str());
        } else answer = forward(target, req, inject);   // already a whole response
        QueryPerformanceCounter(&b);
        double ms = 1000.0 * (b.QuadPart - a.QuadPart) / f.QuadPart;
        countRequest(key, req.body.size(), !rule.empty(), ms);
        if (g_cfg.dump) dumpExchange(req, answer, rule.empty() ? "forwarded" : "silenced", ms);
    }
    sendAll(client, answer);
    shutdown(client, SD_SEND);
    closesocket(client);
}

void listener(int port, const std::wstring& target, bool inject) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) { MT_LOG("socket failed"); return; }
    BOOL yes = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof yes);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);   // the game, on this machine
    addr.sin_port = htons((u_short)port);
    if (bind(s, (sockaddr*)&addr, sizeof addr) == SOCKET_ERROR) {
        MT_LOG("port %d is taken -- not listening on it", port);
        closesocket(s);
        return;
    }
    if (listen(s, 16) == SOCKET_ERROR) { closesocket(s); return; }
    MT_LOG("listening on 127.0.0.1:%d -> %ls", port, target.c_str());
    while (!g_stop) {
        SOCKET client = accept(s, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;
        std::thread(serve, client, target, inject).detach();
    }
    closesocket(s);
}

std::string g_password, g_session;

std::string urlDecode(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '+') o += ' ';
        else if (s[i] == '%' && i + 2 < s.size()) {
            o += (char)strtol(s.substr(i + 1, 2).c_str(), nullptr, 16);
            i += 2;
        } else o += s[i];
    }
    return o;
}

std::string postedPassword(const Request& req) {
    std::string h = headerValue(req.headers, "x-mtnet-password");
    if (!h.empty()) return h;
    size_t j = req.body.find("\"password\"");
    if (j != std::string::npos) {
        size_t q = req.body.find('"', req.body.find(':', j) + 1);
        if (q != std::string::npos) {
            size_t e = req.body.find('"', q + 1);
            if (e != std::string::npos) return req.body.substr(q + 1, e - q - 1);
        }
    }
    size_t i = req.body.find("password=");
    if (i == std::string::npos) return "";
    i += 9;
    size_t e = req.body.find('&', i);
    return urlDecode(req.body.substr(i, e == std::string::npos ? std::string::npos : e - i));
}

std::string cookieToken(const std::string& headers) {
    std::string c = headerValue(headers, "cookie");
    size_t i = c.find("mtnet=");
    if (i == std::string::npos) return "";
    i += 6;
    size_t e = c.find(';', i);
    return trim(c.substr(i, e == std::string::npos ? std::string::npos : e - i));
}

bool panelAuthed(const Request& req) {
    if (sameSecret(cookieToken(req.headers), g_session) && !g_session.empty()) return true;
    std::string h = headerValue(req.headers, "x-mtnet-password");
    return !h.empty() && sameSecret(h, g_password);
}

std::string httpRaw(const std::string& status, const std::string& type, const std::string& body, const std::string& extra) {
    return "HTTP/1.1 " + status + "\r\nContent-Type: " + type + "\r\n" + extra +
           "Content-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
}

std::string loginPage(bool wrong) {
    std::string body =
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><title>MTNet</title></head>"
        "<body style=\"font-family:sans-serif;background:#111;color:#eee;padding:40px\">"
        "<h3>MTNet server</h3>"
        "<form method=\"POST\" action=\"/login\"><input name=\"password\" type=\"password\" autofocus>"
        "<button>Log in</button></form>";
    if (wrong) body += "<p style=\"color:#f66\">wrong password</p>";
    body += "</body></html>";
    return httpRaw(wrong ? "401 Unauthorized" : "200 OK", "text/html; charset=utf-8", body);
}

static const unsigned char kPanel[] = {
#include "mt_net_panel.inc"
};

static std::string panelHtml() {
    std::string page = readFile(gameDir() + L"mt_net_panel.html");
    return page.empty() ? std::string((const char*)kPanel, sizeof kPanel) : page;
}

std::string panelPage() {
    // Fresh from disk every request: edit mt_net_panel.html, reload, no restart.
    // Returns the body only; callers frame it.
    return panelHtml();
}

void servePanel(SOCKET client) {
    Request req;
    if (!readRequest(client, req)) { closesocket(client); return; }
    std::string path = req.target;
    size_t q = path.find('?');
    if (q != std::string::npos) path = path.substr(0, q);
    std::string answer;
    if (path == "/login" && req.method == "POST") {
        if (sameSecret(postedPassword(req), g_password)) {
            answer = "HTTP/1.1 302 Found\r\nSet-Cookie: mtnet=" + g_session +
                     "; HttpOnly; Path=/\r\nLocation: /\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        } else {
            answer = loginPage(true);
        }
    } else if (!panelAuthed(req)) {
        answer = path.rfind("/api/", 0) == 0 ? httpAnswer("{\"error\":\"login\"}", "401 Unauthorized") : loginPage(false);
    } else if (isPanelPath(path)) {
        std::string page = panelPage();
        answer = page.empty() ? httpAnswer("{\"error\":\"panel missing\"}", "404 Not Found")
                              : httpRaw("200 OK", "text/html; charset=utf-8", page);
    } else {
        std::string api = apiAnswer(req);
        answer = api.empty() ? httpAnswer("{\"error\":\"not found\"}", "404 Not Found") : httpAnswer(api);
    }
    sendAll(client, answer);
    shutdown(client, SD_SEND);
    closesocket(client);
}

void panelListener(int port) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return;
    BOOL yes = TRUE;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&yes, sizeof yes);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((u_short)port);
    if (bind(s, (sockaddr*)&addr, sizeof addr) == SOCKET_ERROR) {
        MT_LOG("panel port %d is taken", port);
        closesocket(s);
        return;
    }
    if (listen(s, 8) == SOCKET_ERROR) { closesocket(s); return; }
    MT_LOG("server panel on 0.0.0.0:%d -- password is in mt_net.ini [MTNet] Password", port);
    MT_LOG("panel password: %s", g_password.c_str());
    // shortcut: the panel is HTTP. A password on cleartext is not safe on the
    // open internet -- do not publish this port until the panel speaks TLS.
    while (!g_stop) {
        SOCKET client = accept(s, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;
        std::thread(servePanel, client).detach();
    }
    closesocket(s);
}

// ---- the panel: our own page, on our own port, local only ----
// CTRL+F9 shows it inside the game (ingame_browser.hpp), or in the player's own
// browser with [MTNet] InGame=0, or when the in-game window cannot be made.
int g_panelPort = 0;

  void serveLocal(SOCKET client) {
    Request req;
    if (!readRequest(client, req)) { closesocket(client); return; }
    std::string answer = apiAnswer(req);
    if (!answer.empty()) {
        answer = httpAnswer(answer);
    } else if (isPanelPath(req.target.substr(0, req.target.find('?')))) {
        std::string page = panelPage();
        answer = page.empty() ? httpAnswer("{\"error\":\"panel missing\"}", "404 Not Found")
                              : httpRaw("200 OK", "text/html; charset=utf-8", page);
    } else {
        answer = httpAnswer("{\"error\":\"not found\"}", "404 Not Found");
    }
    sendAll(client, answer);
    shutdown(client, SD_SEND);
    closesocket(client);
  }

  // The first free port from the one we are told to start at; the last try is port 0, any free port: Windows (Hyper-V /
  // WinNAT) can reserve a whole range at boot, and on 12-22 8081-8380 was taken, so Ctrl+F9 had nothing to open.
void panelServer(int firstPort) {
    for (int port = firstPort; port < firstPort + 32; port++) {
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (s == INVALID_SOCKET) return;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons((u_short)(port == firstPort + 31 ? 0 : port));
        if (bind(s, (sockaddr*)&addr, sizeof addr) == SOCKET_ERROR || listen(s, 16) == SOCKET_ERROR) {
            closesocket(s);
            continue;
        }
        int al = sizeof addr;
        getsockname(s, (sockaddr*)&addr, &al);
        port = ntohs(addr.sin_port);
        g_panelPort = port;
        MT_LOG("panel: http://127.0.0.1:%d/panel", port);
        while (!g_stop) {
            SOCKET client = accept(s, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;
            std::thread(serveLocal, client).detach();
        }
        closesocket(s);
        return;
    }
    MT_LOG("panel: no free port from %d", firstPort);
}

bool g_inGame = true;   // [MTNet] InGame

void openPanel() {
    if (!g_panelPort) { MT_LOG("panel: not up yet"); return; }
    wchar_t url[128];
    swprintf(url, 128, L"http://127.0.0.1:%d/panel", g_panelPort);
    if (g_inGame && gamebrowser::toggle(url)) return;
    ShellExecuteW(nullptr, L"open", url, nullptr, nullptr, SW_SHOWNORMAL);
    MT_LOG("panel: opened %ls", url);
}

// CTRL+F9, polled on our own thread: the game's input stack is not ours to
// touch, and a key we read ourselves costs nothing.
void keyThread() {
    bool down = false;
    while (!g_stop) {
        bool f9 = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
        bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        if (f9 && ctrl && !down) {
            down = true;
            HWND fg = GetForegroundWindow();
            DWORD pid = 0;
            if (fg) GetWindowThreadProcessId(fg, &pid);
            if (pid == GetCurrentProcessId()) {
                MT_LOG("CTRL+F9 pressed");
                openPanel();
            } else {
                MT_LOG("CTRL+F9 pressed, but the foreground window is not the game (pid %lu)", pid);
            }
        }
        if (!f9) down = false;
        gamebrowser::tick();
        Sleep(30);
    }
}

// Can we reach the real server? If not, the game is better off on its own
// than pointed at a proxy that cannot forward.
bool upstreamOk(const std::wstring& target) {
    Request probe;
    probe.method = "GET";
    probe.target = "/";
    return forward(target, probe, false).rfind("HTTP/1.1 502", 0) != 0;
}

}  // namespace

static DWORD WINAPI run(LPVOID) {
    MT_LOG("MTNet loaded: the game's network layer, in this process");
    selfCheck();
    // On by default: installing the plugin is asking for it. It only listens
    // and points the game at itself -- the traffic it forwards is the game's
    // own, unchanged, until something in [CVars] says otherwise.
    if (iniNum(L"mt_net.ini", L"MTNet", L"Enabled", 1) == 0) {
        MT_LOG("MTNet is off (Enabled=0 in mt_net.ini)");
        return 0;
    }
    g_cfg.port = (int)iniNum(L"mt_net.ini", L"MTNet", L"Port", 81);
    g_cfg.webPort = (int)iniNum(L"mt_net.ini", L"MTNet", L"WebPort", 82);
    std::wstring t = iniGet(L"mt_net.ini", L"MTNet", L"Target");
    std::wstring wt = iniGet(L"mt_net.ini", L"MTNet", L"WebTarget");
    if (!t.empty()) g_cfg.target = t;
    if (!wt.empty()) g_cfg.webTarget = wt;
    g_cfg.log = iniNum(L"mt_net.ini", L"MTNet", L"Log", 0) != 0;
    g_cfg.dump = iniNum(L"mt_net.ini", L"MTNet", L"Dump", 0) != 0;
    g_cfg.showHidden = iniNum(L"mt_net.ini", L"MTNet", L"ShowHidden", 1) != 0;
    if (g_cfg.dump) MT_LOG("dump on: every exchange goes to plugins/logs/MTNet/traffic");
    loadRules();
    MT_LOG("host %d -> %ls, web %d -> %ls", g_cfg.port, g_cfg.target.c_str(), g_cfg.webPort, g_cfg.webTarget.c_str());

    bool server = dedicatedServer();
    g_panel = panelHtml();
    if (g_panel.empty())
        MT_LOG("mt_net_panel.html is missing from the game folder -- no tablet");
    else
        MT_LOG("tablet page loaded (%zu bytes)", g_panel.size());
    if (server) {
        g_password = toNarrow([&] {
            wchar_t b[128] = {0};
            GetPrivateProfileStringW(L"MTNet", L"Password", L"", b, 128, cfgIni().c_str());
            return std::wstring(b);
        }());
        if (g_password.size() < 8) {
            g_password = randomText(20);
            WritePrivateProfileStringW(L"MTNet", L"Password", toWide(g_password).c_str(), cfgIni().c_str());
        }
        g_session = randomText(32);
        MT_LOG("dedicated server -- panel requires the password");
    }

    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { MT_LOG("WSAStartup failed -- MTNet is off"); return 0; }
    std::thread web(listener, g_cfg.webPort, g_cfg.webTarget, !server);
    std::thread host(listener, g_cfg.port, g_cfg.target, false);
    std::thread panel;
    if (server) {
        int panelPort = (int)iniNum(L"mt_net.ini", L"MTNet", L"PanelPort", 8091);
        panel = std::thread(panelListener, panelPort);
    }
    g_inGame = iniNum(L"mt_net.ini", L"MTNet", L"InGame", 1) != 0;
    MT_LOG("CTRL+F9 opens the panel %s", g_inGame ? "in the game" : "in your browser");
    std::thread(panelServer, (int)iniNum(L"mt_net.ini", L"MTNet", L"UiPort", 8090)).detach();
    std::thread(keyThread).detach();
    if (upstreamOk(g_cfg.target)) {
        writeGameUrls(g_cfg.port, g_cfg.webPort);
        Request cfg;
        cfg.method = "POST";
        cfg.target = "/config";
        cfg.body = "{\"account_id\":0,\"version\":\"0\"}";
        cfg.headers = "content-type: application/json";
        forward(g_cfg.target, cfg, false);   // cache the catalogue for the gear panel
    } else {
        MT_LOG("the real server is not reachable -- the game is left pointing where it was");
    }
    host.join();
    web.join();
    if (panel.joinable()) panel.join();
    WSACleanup();
    return 0;
}

extern "C" __declspec(dllexport) int PluginInit(const MtApi* a) {
    if (!attach(a)) return 1;
    if (iniDisabled(L"mt_net.ini")) return 0;
    CloseHandle(CreateThread(nullptr, 0, run, nullptr, 0, nullptr));
    return 0;
}
