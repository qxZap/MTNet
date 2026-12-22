// A page of ours inside the game: the game's leaderboard widget (W_Leaderboard) is a web browser on a canvas; one is made,
// pointed at our page and shown with the mouse. The same approach as CB Radio's panel (cb_radio.cpp), which keeps its own
// copy: that one is made at world start and tied to its world scan. Works in a world and on the main menu.
//   toggle(url)  from the plugin's key thread: shows or hides it; false = not possible, open the page some other way
//   tick()       from the same thread, about every 30 ms: Esc, focus, and keeping the leaderboard's own page out
#pragma once
#include <atomic>
#include <map>
#include <string>
#include "../include/mt_plugin.hpp"

namespace gamebrowser {
using namespace mt;

struct FStr { const wchar_t* d; int n, m; };
inline double width = 80, height = 88;          // percent of the screen
inline std::atomic<bool> shown{false};
inline std::atomic<int> result{0};              // of the last request: 0 pending, 1 done, -1 failed
inline uintptr_t pc, widget, web; inline int pcIdx = -1, widgetIdx = -1;
inline std::wstring url;
inline bool hadCursor;                          // the mouse was already up (a menu): it stays up after closing
inline DWORD focusAt, upAt, keptAt;

inline uintptr_t fn(const char* name, const char* outer) {   // find_object walks every object: hits are kept
    static std::map<std::string, uintptr_t> cache;
    uintptr_t& f = cache[std::string(outer) + "." + name];
    if (!f) f = api->find_object("Function", name, outer);
    return f;
}
inline uintptr_t cdo(const char* cls, const char* pkg) {
    static std::map<std::string, uintptr_t> cache;
    uintptr_t& o = cache[cls];
    if (!o) o = api->find_object(cls, (std::string("Default__") + cls).c_str(), pkg);
    return o;
}
inline bool alive(uintptr_t o, int idx) { return o && idx >= 0 && api->object(idx) == o && !(get<uint32_t>(o + L().obj_flags) & 0x18000); }

inline bool findPC() {   // the local player's controller; key thread, it walks every object
    if (alive(pc, pcIdx)) return true;
    pc = 0; widget = web = 0; widgetIdx = -1; shown = false;   // the world went, and the widget with it
    static uintptr_t cls = 0;
    if (!cls) cls = api->find_object("Class", "PlayerController", "/Script/Engine");
    int oP = cls ? off(cls, "Player") : -1;
    for (int i = 0, n = api->num_objects(); oP >= 0 && i < n; i++) {
        uintptr_t o = api->object(i);
        if (!o || !api->is_a(classOf(o), cls) || isCDO(o) || !get<uintptr_t>(o + oP)) continue;
        pcIdx = i; pc = o; return true;
    }
    return false;
}
inline void visible(uintptr_t w, int v) { unsigned char a[8] = {(unsigned char)v}; api->process_event(w, fn("SetVisibility", "Widget"), a); }   // 0 Visible, 1 Collapsed
inline void load(uintptr_t w) {
    unsigned char a[32] = {}; FStr s{url.c_str(), (int)url.size() + 1, (int)url.size() + 1};
    memcpy(a, &s, sizeof s); api->process_event(w, fn("LoadURL", "WebBrowser"), a);
}
inline uintptr_t widgetClass() {   // W_Leaderboard_C, loaded if the game has not shown it yet; game thread
    uintptr_t sys = cdo("KismetSystemLibrary", "/Script/Engine");
    uintptr_t fP = fn("MakeSoftObjectPath", "KismetSystemLibrary"), fR = fn("Conv_SoftObjPathToSoftObjRef", "KismetSystemLibrary"), fL = fn("LoadAsset_Blocking", "KismetSystemLibrary");
    if (!sys || !fP || !fR || !fL) return 0;
    static const wchar_t path[] = L"/Game/UI/Leaderboard/W_Leaderboard.W_Leaderboard_C";
    unsigned char a[0x80] = {}, b[0x80] = {}, c[0x80] = {}; FStr s{path, (int)wcslen(path) + 1, (int)wcslen(path) + 1};
    int in = off(fR, "SoftObjectPath"), rR = off(fR, "ReturnValue"), as = off(fL, "Asset"), rL = off(fL, "ReturnValue"), ps = off(fP, "PathString"), rP = off(fP, "ReturnValue");
    if (in < 0 || rR <= in || as < 0 || rL <= as || ps < 0 || rP < 0) return 0;
    memcpy(a + ps, &s, sizeof s); api->process_event(sys, fP, a);
    memcpy(b + in, a + rP, rR - in); api->process_event(sys, fR, b);
    memcpy(c + as, b + rR, rL - as); api->process_event(sys, fL, c);
    uintptr_t out = 0; memcpy(&out, c + rL, 8);
    return out;
}
inline bool make() {
    uintptr_t cls = widgetClass(), lib = cdo("WidgetBlueprintLibrary", "/Script/UMG"), fC = fn("Create", "WidgetBlueprintLibrary"), fA = fn("AddToViewport", "UserWidget");
    int oWeb = cls ? off(cls, "MotorTownWeb") : -1, oBtn = cls ? off(cls, "ReloadWebButton") : -1;
    if (!cls || !lib || !fC || !fA || oWeb < 0 || !fn("LoadURL", "WebBrowser") || !fn("SetVisibility", "Widget")) { MT_LOG("in-game panel: %s not found", cls ? "a UMG function" : "W_Leaderboard"); return false; }
    unsigned char p[64] = {};
    int oW = off(fC, "WorldContextObject"), oT = off(fC, "WidgetType"), oP = off(fC, "OwningPlayer"), oR = off(fC, "ReturnValue");
    if (oW < 0 || oT < 0 || oP < 0 || oR < 0) return false;
    memcpy(p + oW, &pc, 8); memcpy(p + oT, &cls, 8); memcpy(p + oP, &pc, 8);
    api->process_event(lib, fC, p);
    uintptr_t w = 0; memcpy(&w, p + oR, 8);
    uintptr_t b = w ? get<uintptr_t>(w + oWeb) : 0;
    if (!b) { MT_LOG("in-game panel: the widget was not made"); return false; }
    { unsigned char a[8] = {}; int z = 1000; memcpy(a, &z, 4); api->process_event(w, fA, a); }
    if (uintptr_t r = oBtn >= 0 ? get<uintptr_t>(w + oBtn) : 0) visible(r, 1);   // no "reload the leaderboard"
    static uintptr_t cW = 0; if (!cW) cW = api->find_object("Class", "Widget", "/Script/UMG");
    uintptr_t slot = cW ? get<uintptr_t>(b + off(cW, "Slot")) : 0, fAn = fn("SetAnchors", "CanvasPanelSlot"), fO = fn("SetOffsets", "CanvasPanelSlot");
    if (slot && fAn && fO) {   // a centred window, the same share of any screen
        double x = width / 200, y = height / 200, an[4] = {.5 - x, .5 - y, .5 + x, .5 + y};
        unsigned char a[64] = {}, m[32] = {}; memcpy(a, an, sizeof an);
        api->process_event(slot, fAn, a); api->process_event(slot, fO, m);
    }
    widget = w; web = b; widgetIdx = get<int32_t>(w + L().obj_index);
    load(web);
    MT_LOG("in-game panel: made");
    return true;
}
inline void input(bool ui) {
    uintptr_t lib = cdo("WidgetBlueprintLibrary", "/Script/UMG");
    if (!lib || !alive(pc, pcIdx)) return;
    bool cursor = ui || hadCursor;
    // open: UI only, so the game's keys do nothing while typing. Closed: back to the game, or to game and UI over a menu.
    uintptr_t f = fn(ui ? "SetInputMode_UIOnlyEx" : cursor ? "SetInputMode_GameAndUIEx" : "SetInputMode_GameOnly", "WidgetBlueprintLibrary");
    if (f) {
        unsigned char a[64] = {}; int o = off(f, "PlayerController"), w = off(f, "InWidgetToFocus"), fl = off(f, "bFlushInput");
        if (o >= 0) memcpy(a + o, &pc, 8);
        if (ui && w >= 0) memcpy(a + w, &web, 8);
        if (fl >= 0) a[fl] = 1;
        api->process_event(lib, f, a);
    }
    if (uintptr_t c = fn("SetShowMouseCursor", "PlayerController")) { unsigned char a[8] = {(unsigned char)cursor}; api->process_event(pc, c, a); }
}
inline void show(void*) {
    if (!alive(widget, widgetIdx) && !make()) { result = -1; return; }
    visible(widget, 0); input(true);
    shown = true; upAt = GetTickCount(); focusAt = upAt + 150; result = 1;
}
inline void hide(void*) {
    if (alive(widget, widgetIdx)) visible(widget, 1);
    input(false); shown = false; result = 1;
}
inline void keep(void*) {   // the leaderboard loads its own page once its browser is up, after ours: set it back
    if (!alive(widget, widgetIdx)) return;
    uintptr_t f = fn("GetUrl", "WebBrowser"); int r = f ? off(f, "ReturnValue") : -1;
    if (r < 0) return;
    unsigned char p[32] = {}; api->process_event(web, f, p);
    FStr g; memcpy(&g, p + r, sizeof g);
    if (g.d && g.n > 1 && !wcsstr(g.d, L"127.0.0.1")) load(web);
}
inline HWND window() {
    HWND h = GetForegroundWindow(); DWORD pid = 0;
    if (h) GetWindowThreadProcessId(h, &pid);
    return pid == GetCurrentProcessId() ? h : nullptr;
}
inline void clickAwake() {   // shown, the browser ignores mouse and keys until it is clicked: one click on the page's bare corner
    HWND h = window(); RECT r; POINT o{0, 0};
    if (!h || !GetClientRect(h, &r) || !ClientToScreen(h, &o)) return;
    SetCursorPos(o.x + (int)(r.right * (.5 - width / 200)) + 4, o.y + (int)(r.bottom * (.5 - height / 200)) + 4);
    INPUT in[2] = {}; in[0].type = in[1].type = INPUT_MOUSE;
    in[0].mi.dwFlags = MOUSEEVENTF_LEFTDOWN; in[1].mi.dwFlags = MOUSEEVENTF_LEFTUP;
    SendInput(2, in, sizeof(INPUT)); Sleep(30);
    SetCursorPos(o.x + r.right / 2, o.y + r.bottom / 2);
}
inline bool run(MtGameThreadFn f) {
    result = 0;
    if (!api->run_on_game_thread(f, nullptr)) return false;
    for (int i = 0; i < 100 && !result && !api->stopping(); i++) Sleep(30);
    if (!result) MT_LOG("in-game panel: the game did not answer in 3 s");
    return result == 1;
}
inline bool toggle(const std::wstring& page) {
    if (!api->game_thread_ready() || !findPC()) { MT_LOG("in-game panel: no player yet"); return false; }
    if (shown) return run(hide), true;
    CURSORINFO c{sizeof c}; hadCursor = GetCursorInfo(&c) && (c.flags & CURSOR_SHOWING);
    url = page;
    // looked up here first: each walks every object, tens of ms, which on the game thread would be a visible hitch
    for (auto f : {"MakeSoftObjectPath", "Conv_SoftObjPathToSoftObjRef", "LoadAsset_Blocking"}) fn(f, "KismetSystemLibrary");
    for (auto f : {"Create", "SetInputMode_UIOnlyEx", "SetInputMode_GameAndUIEx", "SetInputMode_GameOnly"}) fn(f, "WidgetBlueprintLibrary");
    for (auto f : {"SetAnchors", "SetOffsets"}) fn(f, "CanvasPanelSlot");
    for (auto f : {"LoadURL", "GetUrl"}) fn(f, "WebBrowser");
    fn("SetVisibility", "Widget"); fn("AddToViewport", "UserWidget"); fn("SetShowMouseCursor", "PlayerController");
    cdo("KismetSystemLibrary", "/Script/Engine"); cdo("WidgetBlueprintLibrary", "/Script/UMG");
    return run(show);
}
inline void tick() {
    static bool escDown, escClose;
    bool esc = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
    if (shown && !alive(pc, pcIdx)) shown = false;   // the world went with it open
    if (esc && !escDown && shown && window()) escClose = true;
    if (!esc && escClose) { escClose = false; if (shown) run(hide); }   // on the release, or the game opens its menu too
    escDown = esc;
    if (!shown) return;
    DWORD now = GetTickCount();
    if (focusAt && (int)(now - focusAt) >= 0) { focusAt = 0; clickAwake(); }
    if (now - upAt < 15000 && now - keptAt > 500) { keptAt = now; api->run_on_game_thread(keep, nullptr); }
}
}  // namespace gamebrowser
