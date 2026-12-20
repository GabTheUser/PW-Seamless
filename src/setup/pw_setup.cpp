// PW Seamless — installer, uninstaller and settings window (one exe; the mod's winmm.dll is embedded as a resource).
// Settings live in <game>\mgspw\pw_seamless\pw_seamless.ini; the mod re-reads that file while the game runs.
#define UNICODE
#define _UNICODE
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <tlhelp32.h>
#include <string>
#include <vector>
#include <algorithm>
#include <cstdio>

#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(linker, "\"/manifestdependency:type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

#define IDR_MODDLL 101
static const wchar_t* kGameExe = L"METAL GEAR SOLID PEACE WALKER.exe";
static const DWORD kKnownPeTimestamp = 0x6aa628a0;
static const wchar_t* kBackupName = L"winmm.dll.pwseamless-backup";
static const wchar_t* kSelfName = L"PW Seamless.exe";

// ---------------------------------------------------------------- language: ini Language=auto|ru|en; auto = Russian for ru/uk/be/kk Windows, English otherwise
static bool g_ru = true;
static const wchar_t* T(const wchar_t* ru, const wchar_t* en) { return g_ru ? ru : en; }
static void pickLanguage(int lang) {          // 0 = auto, 1 = ru, 2 = en
    if (lang) { g_ru = lang == 1; return; }
    LANGID l = PRIMARYLANGID(GetUserDefaultUILanguage());
    g_ru = l == 0x19 || l == 0x22 || l == 0x23 || l == 0x3f;  // ru, uk, be, kk
}
static const wchar_t* kLangCodes[3] = {L"auto", L"ru", L"en"};

// ---------------------------------------------------------------- settings
struct Settings {
    bool at = true, skipWalk = true, showMsg = true, hud = true, debug = false;
    int fade = 300, toggleKey = VK_F9, op = 80, ms = 50, ds = 80;
    int lang = 0;                              // 0 = auto, 1 = ru, 2 = en
};
static Settings g_set;
static void trace(const char* m) {                    // set PWSETUP_TRACE=<file> to follow start-up
    char f[MAX_PATH];
    if (!GetEnvironmentVariableA("PWSETUP_TRACE", f, MAX_PATH)) return;
    FILE* fp = nullptr; if (fopen_s(&fp, f, "a") == 0 && fp) { fprintf(fp, "%lu %s\n", GetTickCount(), m); fclose(fp); }
}
static int clampi(int v, int lo, int hi) { return std::min(hi, std::max(lo, v)); }
static void loadSettings(const std::wstring& ini, Settings& s) {
    const wchar_t* f = ini.c_str();
    auto I = [&](const wchar_t* k, int d) { return (int)GetPrivateProfileIntW(L"lab", k, d, f); };
    s.at = I(L"AutoTransition", 1) != 0;
    s.skipWalk = I(L"SkipWalkOut", 1) != 0;
    s.showMsg = I(L"ShowMessages", 1) != 0;
    s.hud = I(L"HudTweaks", 1) != 0;
    s.debug = I(L"WatchGlobals", 0) != 0 || I(L"StatusTrap", 0) != 0;
    s.fade = clampi(I(L"CrossfadeMs", 300), 0, 2000);
    s.toggleKey = clampi(I(L"ToggleKey", VK_F9), 1, 254);
    s.op = clampi(I(L"HitCircleOpacity", 80), 0, 100);
    s.ms = clampi(I(L"HitMarkerScale", 50), 20, 100);
    s.ds = clampi(I(L"DamageNumberScale", 80), 50, 100);
    wchar_t lv[16]; GetPrivateProfileStringW(L"lab", L"Language", L"auto", lv, 16, f);
    s.lang = 0;
    for (int i = 1; i < 3; ++i) if (_wcsicmp(lv, kLangCodes[i]) == 0) s.lang = i;
}
static void saveSettings(const std::wstring& ini, const Settings& s) {
    const wchar_t* f = ini.c_str();
    auto W = [&](const wchar_t* k, int v) { wchar_t b[16]; swprintf(b, 16, L"%d", v); WritePrivateProfileStringW(L"lab", k, b, f); };
    W(L"AutoTransition", s.at); W(L"SkipWalkOut", s.skipWalk); W(L"ShowMessages", s.showMsg); W(L"HudTweaks", s.hud);
    W(L"WatchGlobals", s.debug); W(L"StatusTrap", s.debug);
    W(L"CrossfadeMs", s.fade); W(L"ToggleKey", s.toggleKey);
    W(L"HitCircleOpacity", s.op); W(L"HitMarkerScale", s.ms); W(L"DamageNumberScale", s.ds);
    WritePrivateProfileStringW(L"lab", L"Language", kLangCodes[clampi(s.lang, 0, 2)], f);
}
struct Profile { const wchar_t *name, *nameEn, *note, *noteEn; bool at, hud; int op, ms, ds; };
static const Profile kProfiles[3] = {
    {L"Как в оригинале", L"Like the original",
     L"Мод ничего не меняет. Быстрые переходы можно включить в игре клавишей F9.",
     L"The mod changes nothing. Fast transitions can be turned on in the game with F9.", false, false, 100, 100, 100},
    {L"Рекомендуемый", L"Recommended",
     L"Быстрые переходы, маленькие заметные хит-маркеры, цифры урона чуть меньше.",
     L"Fast transitions, small but visible hit markers, slightly smaller damage numbers.", true, true, 80, 50, 80},
    {L"Минимум отвлечений", L"Fewer distractions",
     L"Быстрые переходы, хит-маркеры почти прозрачные, цифры урона заметно меньше.",
     L"Fast transitions, nearly transparent hit markers, much smaller damage numbers.", true, true, 15, 100, 70},
};
static const wchar_t* profName(int i) { return T(kProfiles[i].name, kProfiles[i].nameEn); }
static int matchProfile(const Settings& s) {
    for (int i = 0; i < 3; ++i) {
        const Profile& p = kProfiles[i];
        if (s.at != p.at || s.hud != p.hud) continue;
        if (p.hud && (s.op != p.op || s.ms != p.ms || s.ds != p.ds)) continue;
        return i;
    }
    return -1;
}

// ---------------------------------------------------------------- paths and state
static std::wstring g_root;          // ...\steamapps\common\MGS_PW
static std::wstring mgsDir() { return g_root + L"\\mgspw"; }
static std::wstring gameExe() { return mgsDir() + L"\\" + kGameExe; }
static std::wstring dllPath() { return mgsDir() + L"\\winmm.dll"; }
static std::wstring dataDir() { return mgsDir() + L"\\pw_seamless"; }
static std::wstring iniPath() { return dataDir() + L"\\pw_seamless.ini"; }
static bool fileExists(const std::wstring& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY); }
static bool dirExists(const std::wstring& p) { DWORD a = GetFileAttributesW(p.c_str()); return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY); }
static bool isGameRoot(const std::wstring& r) { return !r.empty() && fileExists(r + L"\\mgspw\\" + kGameExe); }

static std::vector<uint8_t> readFile(const std::wstring& p) {
    std::vector<uint8_t> v;
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return v;
    LARGE_INTEGER sz; GetFileSizeEx(h, &sz);
    if (sz.QuadPart > 0 && sz.QuadPart < 256 * 1024 * 1024) {
        v.resize((size_t)sz.QuadPart); DWORD rd = 0;
        if (!ReadFile(h, v.data(), (DWORD)v.size(), &rd, nullptr) || rd != v.size()) v.clear();
    }
    CloseHandle(h);
    return v;
}
static bool contains(const std::vector<uint8_t>& v, const char* s) {
    size_t n = strlen(s);
    return std::search(v.begin(), v.end(), s, s + n) != v.end();
}
// The DLL carries "PWSEAMLESS_VERSION=0.9.0"; test builds before that only had "lab-0.NN".
static std::wstring modVersionIn(const std::vector<uint8_t>& v) {
    const char* tag = "PWSEAMLESS_VERSION=";
    auto it = std::search(v.begin(), v.end(), tag, tag + strlen(tag));
    if (it != v.end()) it += strlen(tag);
    else {
        const char* key = "lab-0.";
        it = std::search(v.begin(), v.end(), key, key + 6);
        if (it == v.end()) return L"";
    }
    std::wstring r;
    for (auto p = it; p != v.end() && r.size() < 12 && (isalnum(*p) || *p == '-' || *p == '.'); ++p) r += (wchar_t)*p;
    return r;
}
static std::vector<uint8_t> embeddedDll() {
    std::vector<uint8_t> v;
    HRSRC r = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_MODDLL), RT_RCDATA);
    if (!r) return v;
    HGLOBAL g = LoadResource(nullptr, r);
    const uint8_t* p = (const uint8_t*)LockResource(g);
    DWORD n = SizeofResource(nullptr, r);
    if (p && n) v.assign(p, p + n);
    return v;
}
static DWORD peTimestamp(const std::wstring& exe) {
    HANDLE h = CreateFileW(exe.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    uint8_t buf[1024] = {}; DWORD rd = 0;
    ReadFile(h, buf, sizeof(buf), &rd, nullptr); CloseHandle(h);
    if (rd < 0x100 || buf[0] != 'M' || buf[1] != 'Z') return 0;
    DWORD off = *(DWORD*)(buf + 0x3c);
    if (off + 12 > rd || memcmp(buf + off, "PE\0\0", 4) != 0) return 0;
    return *(DWORD*)(buf + off + 8);
}
static bool gameRunning() {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (s == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{sizeof(pe)}; bool found = false;
    for (BOOL ok = Process32FirstW(s, &pe); ok; ok = Process32NextW(s, &pe))
        if (_wcsicmp(pe.szExeFile, kGameExe) == 0) { found = true; break; }
    CloseHandle(s);
    return found;
}

// Steam libraries: HKCU\Software\Valve\Steam SteamPath + steamapps\libraryfolders.vdf
static std::wstring findGame() {
    wchar_t self[MAX_PATH]; GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring d = self;
    for (int i = 0; i < 4; ++i) {                     // run from inside the game folder?
        size_t k = d.find_last_of(L"\\/"); if (k == std::wstring::npos) break;
        d = d.substr(0, k);
        if (isGameRoot(d)) return d;
    }
    std::vector<std::wstring> libs;
    wchar_t sp[MAX_PATH] = {}; DWORD cb = sizeof(sp);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, sp, &cb) == ERROR_SUCCESS) {
        std::wstring steam = sp; std::replace(steam.begin(), steam.end(), L'/', L'\\');
        libs.push_back(steam);
        std::vector<uint8_t> vdf = readFile(steam + L"\\steamapps\\libraryfolders.vdf");
        std::string t(vdf.begin(), vdf.end());
        size_t pos = 0;
        while ((pos = t.find("\"path\"", pos)) != std::string::npos) {
            size_t a = t.find('"', pos + 6); if (a == std::string::npos) break;
            size_t b = t.find('"', a + 1); if (b == std::string::npos) break;
            std::string raw = t.substr(a + 1, b - a - 1), un;
            for (size_t i = 0; i < raw.size(); ++i) { if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == '\\') ++i; un += raw[i]; }
            int n = MultiByteToWideChar(CP_UTF8, 0, un.c_str(), -1, nullptr, 0);
            std::wstring w(n ? n - 1 : 0, L'\0'); MultiByteToWideChar(CP_UTF8, 0, un.c_str(), -1, &w[0], n);
            libs.push_back(w);
            pos = b + 1;
        }
    }
    for (auto& l : libs) { std::wstring r = l + L"\\steamapps\\common\\MGS_PW"; if (isGameRoot(r)) return r; }
    return L"";
}

// ---------------------------------------------------------------- UI
enum {
    IDC_TAB = 1000, IDC_PATH, IDC_BROWSE, IDC_STATUS, IDC_INSTALL, IDC_UNINSTALL, IDC_SHORTCUT, IDC_PROF0, IDC_PROF1, IDC_PROF2, IDC_PROFNOW,
    IDC_AT, IDC_ATTEXT, IDC_SKIPWALK, IDC_FADELBL, IDC_FADE, IDC_FADEVAL, IDC_KEYLBL, IDC_KEY, IDC_SHOWMSG, IDC_ATNOTE,
    IDC_HUD, IDC_PREVIEW, IDC_OPLBL, IDC_OP, IDC_OPVAL, IDC_MSLBL, IDC_MS, IDC_MSVAL, IDC_DSLBL, IDC_DS, IDC_DSVAL,
    IDC_PRE0, IDC_PRE1, IDC_PRE2, IDC_HUDNOTE,
    IDC_DEBUG, IDC_DEBUGTEXT, IDC_KEYSTEXT, IDC_OPENLOGS, IDC_OPENINI, IDC_RESET, IDC_REMOVETEXT,
    IDC_FOOTER, IDC_CLOSE, IDC_SECTION, IDC_TITLE, IDC_SUBTITLE, IDC_LANG,
};
static const UINT WM_APP_RELANG = WM_APP + 1;   // rebuild the window in the new language (posted, not done inside the combo's own notification)
static HWND g_wnd, g_tab;
static HFONT g_font, g_fontBold, g_fontTitle, g_fontSmall;
static double g_dpi = 1.0;
static std::vector<HWND> g_page[4];
static bool g_loading = false;
static int g_startTab = 0;
static int S(int v) { return (int)(v * g_dpi + 0.5); }
static HWND ctl(int page, const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id, HFONT font = nullptr) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | style, S(x), S(y), S(w), S(h), g_wnd, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)(font ? font : g_font), TRUE);
    if (page >= 0) g_page[page].push_back(c); else ShowWindow(c, SW_SHOW);
    return c;
}
static HWND item(int id) { return GetDlgItem(g_wnd, id); }
static void setText(int id, const std::wstring& t) { SetWindowTextW(item(id), t.c_str()); }
static void footer(const std::wstring& t) { setText(IDC_FOOTER, t); }

static bool modInstalled() { return contains(readFile(dllPath()), "PW Seamless"); }
static bool canSaveLive() { return !g_root.empty() && dirExists(dataDir()); }

static const int kKeys[] = {VK_F2, VK_F3, VK_F4, VK_F9, VK_F10, VK_F11};
static std::wstring keyName(int vk) {
    if (vk >= VK_F1 && vk <= VK_F24) return L"F" + std::to_wstring(vk - VK_F1 + 1);
    wchar_t b[32] = L"?"; UINT sc = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
    if (sc) GetKeyNameTextW((LONG)(sc << 16), b, 32);
    return b;
}

// --- preview of a hit marker and a damage number: "in the game" vs "with the mod"
static COLORREF mix(COLORREF a, COLORREF b, double t) {
    return RGB((int)(GetRValue(a) * (1 - t) + GetRValue(b) * t), (int)(GetGValue(a) * (1 - t) + GetGValue(b) * t), (int)(GetBValue(a) * (1 - t) + GetBValue(b) * t));
}
static void drawMarker(HDC dc, int cx, int cy, int R, double alpha, COLORREF col, COLORREF bg, bool ring) {
    double d = std::max((double)S(5), R / 6.0);
    HGDIOBJ oldPen = SelectObject(dc, GetStockObject(NULL_PEN));
    HBRUSH br = CreateSolidBrush(mix(bg, col, alpha * 0.85));
    HGDIOBJ oldBr = SelectObject(dc, br);
    for (double y = -R; y <= R; y += d)
        for (double x = -R + ((int)((y + R) / d) % 2) * d / 2; x <= R; x += d) {
            if (x * x + y * y > (double)R * R) continue;
            int r = std::max(S(2), (int)(d * 0.36));
            Ellipse(dc, (int)(cx + x - r), (int)(cy + y - r), (int)(cx + x + r + 1), (int)(cy + y + r + 1));
        }
    SelectObject(dc, oldBr); DeleteObject(br);
    if (ring) {
        HPEN pen = CreatePen(PS_SOLID, std::max(1, R / 18), mix(bg, col, alpha));
        SelectObject(dc, pen); SelectObject(dc, GetStockObject(NULL_BRUSH));
        int rr = (int)(R * 1.35);
        Ellipse(dc, cx - rr, cy - rr, cx + rr, cy + rr);
        SelectObject(dc, oldPen); DeleteObject(pen);
    }
    SelectObject(dc, oldPen);
}
static void drawNumber(HDC dc, int x, int y, int h, const wchar_t* t) {
    HFONT f = CreateFontW(-h, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Consolas");
    HGDIOBJ of = SelectObject(dc, f);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, RGB(20, 20, 20)); TextOutW(dc, x + 2, y + 2, t, (int)wcslen(t));
    SetTextColor(dc, RGB(245, 245, 245)); TextOutW(dc, x, y, t, (int)wcslen(t));
    SelectObject(dc, of); DeleteObject(f);
}
static void drawPreview(HDC dc, RECT rc) {
    int W = rc.right - rc.left, H = rc.bottom - rc.top;
    HDC m = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, W, H);
    HGDIOBJ ob = SelectObject(m, bmp);
    const COLORREF bg = RGB(86, 92, 76);
    RECT all{0, 0, W, H};
    HBRUSH b = CreateSolidBrush(bg); FillRect(m, &all, b); DeleteObject(b);
    HPEN sep = CreatePen(PS_SOLID, 1, RGB(60, 64, 54)); HGDIOBJ op = SelectObject(m, sep);
    MoveToEx(m, W / 2, 0, nullptr); LineTo(m, W / 2, H); SelectObject(m, op); DeleteObject(sep);
    SetBkMode(m, TRANSPARENT);
    HGDIOBJ of = SelectObject(m, g_fontSmall);
    SetTextColor(m, RGB(225, 228, 215));
    std::wstring left = T(L"Как в игре", L"In the game");
    TextOutW(m, S(8), S(6), left.c_str(), (int)left.size());
    std::wstring right = g_set.hud ? T(L"С модом", L"With the mod") : T(L"С модом (изменение выключено)", L"With the mod (change turned off)");
    TextOutW(m, W / 2 + S(8), S(6), right.c_str(), (int)right.size());
    SelectObject(m, of);
    for (int half = 0; half < 2; ++half) {
        bool mod = half == 1 && g_set.hud;
        double alpha = mod ? g_set.op / 100.0 : 1.0, ms = mod ? g_set.ms / 100.0 : 1.0, ds = mod ? g_set.ds / 100.0 : 1.0;
        int ox = half * W / 2;
        int R = (int)(H * 0.30 * ms);
        int cy = H / 2 + S(10);
        drawMarker(m, ox + W / 8 + S(16), cy, R, alpha, RGB(230, 40, 40), bg, true);          // lethal: red
        drawMarker(m, ox + W * 3 / 8 - S(4), cy, (int)(R * 0.8), alpha, RGB(70, 140, 255), bg, false);   // non-lethal: blue
        int nh = (int)(H * 0.20 * ds);
        drawNumber(m, ox + W / 8 + S(16) + (int)(R * 0.6), cy - (int)(R * 1.1) - nh / 2, nh, L"624");
    }
    BitBlt(dc, rc.left, rc.top, W, H, m, 0, 0, SRCCOPY);
    SelectObject(m, ob); DeleteObject(bmp); DeleteDC(m);
}

static void updateStatus();
static void showPage(int p) {
    for (int i = 0; i < 4; ++i) for (HWND h : g_page[i]) ShowWindow(h, i == p ? SW_SHOW : SW_HIDE);
}
static void syncControls() {
    g_loading = true;
    Button_SetCheck(item(IDC_AT), g_set.at ? BST_CHECKED : BST_UNCHECKED);
    Button_SetCheck(item(IDC_SKIPWALK), g_set.skipWalk ? BST_CHECKED : BST_UNCHECKED);
    Button_SetCheck(item(IDC_SHOWMSG), g_set.showMsg ? BST_CHECKED : BST_UNCHECKED);
    Button_SetCheck(item(IDC_HUD), g_set.hud ? BST_CHECKED : BST_UNCHECKED);
    Button_SetCheck(item(IDC_DEBUG), g_set.debug ? BST_CHECKED : BST_UNCHECKED);
    SendMessageW(item(IDC_FADE), TBM_SETPOS, TRUE, std::min(1000, g_set.fade));
    SendMessageW(item(IDC_OP), TBM_SETPOS, TRUE, g_set.op);
    SendMessageW(item(IDC_MS), TBM_SETPOS, TRUE, g_set.ms);
    SendMessageW(item(IDC_DS), TBM_SETPOS, TRUE, g_set.ds);
    setText(IDC_FADEVAL, g_set.fade ? std::to_wstring(g_set.fade) + T(L" мс", L" ms") : T(L"резко", L"cut"));
    setText(IDC_OPVAL, std::to_wstring(g_set.op) + L" %");
    setText(IDC_MSVAL, std::to_wstring(g_set.ms) + L" %");
    setText(IDC_DSVAL, std::to_wstring(g_set.ds) + L" %");
    int sel = -1;
    for (int i = 0; i < (int)(sizeof(kKeys) / sizeof(kKeys[0])); ++i) if (kKeys[i] == g_set.toggleKey) sel = i;
    if (sel < 0) {   // a key set by hand in the ini: show it as an extra entry
        ComboBox_AddString(item(IDC_KEY), keyName(g_set.toggleKey).c_str());
        sel = ComboBox_GetCount(item(IDC_KEY)) - 1;
    }
    ComboBox_SetCurSel(item(IDC_KEY), sel);
    BOOL fadeOn = g_set.at, hudOn = g_set.hud;
    for (int id : {IDC_SKIPWALK, IDC_FADE, IDC_FADELBL, IDC_FADEVAL}) EnableWindow(item(id), fadeOn);
    for (int id : {IDC_OP, IDC_OPLBL, IDC_OPVAL, IDC_MS, IDC_MSLBL, IDC_MSVAL, IDC_DS, IDC_DSLBL, IDC_DSVAL}) EnableWindow(item(id), hudOn);
    int p = matchProfile(g_set);
    setText(IDC_PROFNOW, p >= 0 ? std::wstring(T(L"Сейчас выбрано: ", L"Selected: ")) + profName(p)
                                : T(L"Сейчас: свои настройки (вкладки «Переходы» и «Маркеры урона»)", L"Selected: custom settings (Transitions and Hit markers tabs)"));
    InvalidateRect(item(IDC_PREVIEW), nullptr, FALSE);
    g_loading = false;
}
static void changed(const wchar_t* applies) {
    if (g_loading) return;
    syncControls();
    if (canSaveLive()) {
        saveSettings(iniPath(), g_set);
        footer(std::wstring(T(L"Сохранено. ", L"Saved. ")) + (gameRunning() ? applies : T(L"Действует со следующего запуска игры.", L"Applies from the next game start.")));
    } else {
        footer(T(L"Мод ещё не установлен: настройки сохранятся при установке.", L"The mod is not installed yet: the settings will be saved when you install it."));
    }
}

static void updateStatus() {
    std::wstring s;
    bool running = !g_root.empty() && gameRunning();
    if (g_root.empty() || !isGameRoot(g_root)) {
        s = T(L"✖ Игра не найдена. Нажмите «Обзор…» и выберите папку MGS_PW (в ней лежит папка mgspw).",
              L"✖ Game not found. Press \"Browse…\" and choose the MGS_PW folder (the one that contains mgspw).");
        EnableWindow(item(IDC_INSTALL), FALSE); EnableWindow(item(IDC_UNINSTALL), FALSE);
        setText(IDC_STATUS, s);
        return;
    }
    DWORD ts = peTimestamp(gameExe());
    s += ts == kKnownPeTimestamp ? T(L"✔ Игра найдена, версия поддерживается.\n", L"✔ Game found, this version is supported.\n")
                                 : T(L"⚠ Другая версия игры: быстрые переходы выключатся сами, маркеры работают.\n",
                                     L"⚠ Different game version: fast transitions turn themselves off, hit markers work.\n");
    std::vector<uint8_t> cur = readFile(dllPath());
    bool ours = contains(cur, "PW Seamless");
    std::wstring have = ours ? modVersionIn(cur) : L"", ship = modVersionIn(embeddedDll());
    if (ours) s += T(L"✔ Мод установлен", L"✔ Mod installed") + (have.empty() ? L"" : L" (" + have + L")") +
                   (have != ship && !ship.empty() ? T(L", в программе новее: ", L", this program has a newer one: ") + ship + L"." : L".") + L"\n";
    else if (!cur.empty()) s += T(L"⚠ Есть чужой winmm.dll (другой мод?). При установке он сохранится в копию.\n",
                                  L"⚠ There is a winmm.dll from something else (another mod?). Installing keeps a backup of it.\n");
    else s += T(L"Мод не установлен.\n", L"The mod is not installed.\n");
    if (running) s += T(L"Игра запущена: настройки применяются сразу, установка — при закрытой игре.",
                        L"The game is running: settings apply right away; install or remove with the game closed.");
    setText(IDC_STATUS, s);
    setText(IDC_INSTALL, ours ? (have == ship ? std::wstring(T(L"Переустановить", L"Reinstall")) : T(L"Обновить до ", L"Update to ") + ship)
                              : T(L"Установить мод", L"Install the mod"));
    EnableWindow(item(IDC_INSTALL), !running);
    EnableWindow(item(IDC_UNINSTALL), ours && !running);
}

static bool relaunchElevated() {
    wchar_t self[MAX_PATH]; GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring args = L"\"" + g_root + L"\"" + L" --lang " + kLangCodes[clampi(g_set.lang, 0, 2)];
    SHELLEXECUTEINFOW ei{sizeof(ei)}; ei.lpVerb = L"runas"; ei.lpFile = self; ei.lpParameters = args.c_str(); ei.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&ei) != FALSE;
}
static bool writeAll(const std::wstring& p, const std::vector<uint8_t>& v, DWORD& err) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) { err = GetLastError(); return false; }
    DWORD wr = 0; BOOL ok = WriteFile(h, v.data(), (DWORD)v.size(), &wr, nullptr) && wr == v.size();
    err = ok ? 0 : GetLastError();
    CloseHandle(h);
    return ok;
}
static void makeShortcut(const std::wstring& target) {
    wchar_t desk[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, desk))) return;
    IShellLinkW* sl = nullptr;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_IShellLinkW, (void**)&sl))) return;
    sl->SetPath(target.c_str());
    sl->SetWorkingDirectory(dataDir().c_str());
    sl->SetDescription(T(L"Настройки мода PW Seamless для MGS Peace Walker", L"PW Seamless mod settings for MGS Peace Walker"));
    IPersistFile* pf = nullptr;
    if (SUCCEEDED(sl->QueryInterface(IID_IPersistFile, (void**)&pf))) {
        pf->Save((std::wstring(desk) + L"\\PW Seamless.lnk").c_str(), TRUE);
        pf->Release();
    }
    sl->Release();
}
static std::wstring desktopShortcut() {
    wchar_t desk[MAX_PATH];
    if (FAILED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, desk))) return L"";
    return std::wstring(desk) + L"\\PW Seamless.lnk";
}

static void doInstall() {
    if (gameRunning()) { MessageBoxW(g_wnd, T(L"Закройте игру и нажмите ещё раз.", L"Close the game and press again."), L"PW Seamless", MB_ICONINFORMATION); return; }
    std::vector<uint8_t> dll = embeddedDll();
    if (dll.empty()) { MessageBoxW(g_wnd, T(L"Внутри программы нет файла мода (повреждённая сборка).", L"The mod file is missing inside this program (broken build)."), L"PW Seamless", MB_ICONERROR); return; }
    std::vector<uint8_t> cur = readFile(dllPath());
    if (!cur.empty() && !contains(cur, "PW Seamless")) {
        int r = MessageBoxW(g_wnd, T(L"В папке игры уже есть файл winmm.dll, и он не от этого мода (возможно, другой мод).\n\n"
                                     L"Сохранить его копию (winmm.dll.pwseamless-backup) и заменить? При удалении PW Seamless он вернётся на место.",
                                     L"The game folder already has a winmm.dll that is not from this mod (maybe another mod).\n\n"
                                     L"Keep a backup of it (winmm.dll.pwseamless-backup) and replace it? Removing PW Seamless puts it back."),
                            L"PW Seamless", MB_YESNO | MB_ICONWARNING);
        if (r != IDYES) return;
        std::wstring bak = mgsDir() + L"\\" + kBackupName;
        if (!fileExists(bak) && !CopyFileW(dllPath().c_str(), bak.c_str(), TRUE)) {
            MessageBoxW(g_wnd, T(L"Не получилось сохранить копию чужого winmm.dll, установка отменена.", L"Could not back up the other winmm.dll; nothing was installed."), L"PW Seamless", MB_ICONERROR); return;
        }
    }
    std::wstring tmp = dllPath() + L".new";
    DWORD err = 0;
    if (!writeAll(tmp, dll, err)) {
        DeleteFileW(tmp.c_str());
        if (err == ERROR_ACCESS_DENIED &&
            MessageBoxW(g_wnd, T(L"Нет прав на запись в папку игры. Перезапустить программу с правами администратора?",
                                 L"No permission to write to the game folder. Restart this program as administrator?"), L"PW Seamless", MB_YESNO | MB_ICONWARNING) == IDYES &&
            relaunchElevated()) { DestroyWindow(g_wnd); return; }
        MessageBoxW(g_wnd, (T(L"Не получилось записать файл мода (код ", L"Could not write the mod file (code ") + std::to_wstring(err) + L").").c_str(), L"PW Seamless", MB_ICONERROR);
        return;
    }
    if (!MoveFileExW(tmp.c_str(), dllPath().c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        err = GetLastError(); DeleteFileW(tmp.c_str());
        MessageBoxW(g_wnd, (T(L"Не получилось заменить winmm.dll (код ", L"Could not replace winmm.dll (code ") + std::to_wstring(err) +
                            T(L"). Игра точно закрыта?", L"). Is the game closed?")).c_str(), L"PW Seamless", MB_ICONERROR);
        return;
    }
    if (readFile(dllPath()) != dll) { MessageBoxW(g_wnd, T(L"Файл мода записался с ошибкой. Попробуйте ещё раз.", L"The mod file was not written correctly. Please try again."), L"PW Seamless", MB_ICONERROR); return; }
    CreateDirectoryW(dataDir().c_str(), nullptr);
    saveSettings(iniPath(), g_set);
    // a copy of this program next to the settings, so it can be opened again later
    wchar_t self[MAX_PATH]; GetModuleFileNameW(nullptr, self, MAX_PATH);
    std::wstring copy = dataDir() + L"\\" + kSelfName;
    if (_wcsicmp(self, copy.c_str()) != 0) CopyFileW(self, copy.c_str(), FALSE);
    if (Button_GetCheck(item(IDC_SHORTCUT)) == BST_CHECKED) makeShortcut(copy);
    updateStatus();
    footer(T(L"Мод установлен. Запускайте игру как обычно, через Steam.", L"Mod installed. Start the game as usual, from Steam."));
    std::wstring done = g_ru ? L"Готово, мод установлен.\n\nЗапускайте игру как обычно, через Steam. В игре клавиша " + keyName(g_set.toggleKey) +
                                   L" включает и выключает быстрые переходы.\n\nЭту программу можно открыть снова: она скопирована в папку игры\n" + copy
                             : L"Done, the mod is installed.\n\nStart the game as usual, from Steam. In the game, " + keyName(g_set.toggleKey) +
                                   L" turns fast transitions on and off.\n\nYou can open this program again: it was copied to the game folder\n" + copy;
    MessageBoxW(g_wnd, done.c_str(), L"PW Seamless", MB_ICONINFORMATION);
}

static void recycle(const std::vector<std::wstring>& paths) {
    std::wstring list;
    for (auto& p : paths) if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) { list += p; list.push_back(L'\0'); }
    if (list.empty()) return;
    list.push_back(L'\0');
    SHFILEOPSTRUCTW op{}; op.hwnd = g_wnd; op.wFunc = FO_DELETE; op.pFrom = list.c_str();
    op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
    SHFileOperationW(&op);
}
static void doUninstall() {
    if (gameRunning()) { MessageBoxW(g_wnd, T(L"Закройте игру и нажмите ещё раз.", L"Close the game and press again."), L"PW Seamless", MB_ICONINFORMATION); return; }
    TASKDIALOGCONFIG tc{sizeof(tc)};
    tc.hwndParent = g_wnd; tc.pszWindowTitle = L"PW Seamless";
    tc.pszMainInstruction = T(L"Удалить мод?", L"Remove the mod?");
    tc.pszContent = T(L"Будет удалён файл mgspw\\winmm.dll, и игра станет обычной. Если при установке сохранялся чужой winmm.dll, он вернётся на место.",
                      L"The file mgspw\\winmm.dll is deleted and the game is back to normal. If another winmm.dll was backed up on install, it is put back.");
    tc.pszVerificationText = T(L"Также убрать в Корзину настройки, логи и снимки мода", L"Also move the mod's settings, logs and captures to the Recycle Bin");
    tc.dwCommonButtons = TDCBF_YES_BUTTON | TDCBF_NO_BUTTON; tc.nDefaultButton = IDNO;
    tc.pszMainIcon = TD_WARNING_ICON;
    int btn = 0; BOOL alsoData = FALSE;
    if (FAILED(TaskDialogIndirect(&tc, &btn, nullptr, &alsoData)) || btn != IDYES) return;
    if (contains(readFile(dllPath()), "PW Seamless") && !DeleteFileW(dllPath().c_str())) {
        DWORD err = GetLastError();
        if (err == ERROR_ACCESS_DENIED &&
            MessageBoxW(g_wnd, T(L"Нет прав на изменение папки игры. Перезапустить программу с правами администратора?",
                                 L"No permission to change the game folder. Restart this program as administrator?"), L"PW Seamless", MB_YESNO | MB_ICONWARNING) == IDYES &&
            relaunchElevated()) { DestroyWindow(g_wnd); return; }
        MessageBoxW(g_wnd, (T(L"Не получилось удалить winmm.dll (код ", L"Could not delete winmm.dll (code ") + std::to_wstring(err) + L").").c_str(), L"PW Seamless", MB_ICONERROR);
        return;
    }
    std::wstring bak = mgsDir() + L"\\" + kBackupName;
    if (fileExists(bak)) MoveFileW(bak.c_str(), dllPath().c_str());
    std::wstring lnk = desktopShortcut();
    if (!lnk.empty()) DeleteFileW(lnk.c_str());
    if (alsoData) {
        wchar_t self[MAX_PATH]; GetModuleFileNameW(nullptr, self, MAX_PATH);
        std::vector<std::wstring> v = {iniPath(), dataDir() + L"\\logs", dataDir() + L"\\capture"};
        std::wstring copy = dataDir() + L"\\" + kSelfName;
        if (_wcsicmp(self, copy.c_str()) != 0) v.push_back(copy);
        recycle(v);
        RemoveDirectoryW(dataDir().c_str());          // only if nothing else is left in it
    }
    updateStatus();
    footer(T(L"Мод удалён.", L"Mod removed."));
    MessageBoxW(g_wnd, T(L"Мод удалён. Игра работает как обычно.", L"The mod is removed. The game works as usual."), L"PW Seamless", MB_ICONINFORMATION);
}

static void browse() {
    BROWSEINFOW bi{}; bi.hwndOwner = g_wnd;
    bi.lpszTitle = T(L"Выберите папку игры MGS_PW (или папку mgspw внутри неё)", L"Choose the game folder MGS_PW (or the mgspw folder inside it)");
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;
    wchar_t p[MAX_PATH];
    if (SHGetPathFromIDListW(pidl, p)) {
        std::wstring r = p;
        if (!isGameRoot(r)) { size_t k = r.find_last_of(L'\\'); if (k != std::wstring::npos && isGameRoot(r.substr(0, k))) r = r.substr(0, k); }
        if (isGameRoot(r)) {
            g_root = r; setText(IDC_PATH, g_root);
            if (fileExists(iniPath())) loadSettings(iniPath(), g_set);
            syncControls();
        } else MessageBoxW(g_wnd, T(L"В этой папке нет игры (нужна папка, где лежит mgspw\\METAL GEAR SOLID PEACE WALKER.exe).",
                                    L"The game is not in this folder (choose the one that has mgspw\\METAL GEAR SOLID PEACE WALKER.exe)."), L"PW Seamless", MB_ICONWARNING);
    }
    CoTaskMemFree(pidl);
    updateStatus();
}

static void slider(int page, int y, const wchar_t* label, int idLbl, int id, int idVal, int lo, int hi, int tick) {
    ctl(page, L"STATIC", label, SS_LEFT, 36, y + 4, 170, 20, idLbl);
    HWND t = ctl(page, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP, 206, y, 330, 30, id);
    SendMessageW(t, TBM_SETRANGE, TRUE, MAKELPARAM(lo, hi));
    SendMessageW(t, TBM_SETTICFREQ, tick, 0);
    SendMessageW(t, TBM_SETPAGESIZE, 0, tick);
    ctl(page, L"STATIC", L"", SS_LEFT, 544, y + 4, 90, 20, idVal);
}

static void buildUi() {
    const DWORD txt = SS_LEFT, chk = BS_AUTOCHECKBOX | WS_TABSTOP, btn = BS_PUSHBUTTON | WS_TABSTOP;
    ctl(-1, L"STATIC", L"PW Seamless", txt, 20, 12, 400, 30, IDC_TITLE, g_fontTitle);
    ctl(-1, L"STATIC", T(L"Быстрые переходы и аккуратные хит-маркеры для METAL GEAR SOLID PEACE WALKER",
                         L"Fast zone transitions and neater hit markers for METAL GEAR SOLID PEACE WALKER"), txt, 22, 44, 640, 20, IDC_SUBTITLE);
    HWND lc = ctl(-1, WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 498, 14, 170, 200, IDC_LANG);
    ComboBox_AddString(lc, T(L"Язык: как в Windows", L"Language: as Windows"));
    ComboBox_AddString(lc, L"Русский");
    ComboBox_AddString(lc, L"English");
    ComboBox_SetCurSel(lc, clampi(g_set.lang, 0, 2));
    g_tab = ctl(-1, WC_TABCONTROLW, L"", WS_CLIPSIBLINGS | WS_TABSTOP, 12, 72, 656, 488, IDC_TAB);
    const wchar_t* tabs[4] = {T(L"Главная", L"Main"), T(L"Переходы", L"Transitions"), T(L"Маркеры урона", L"Hit markers"), T(L"Дополнительно", L"Advanced")};
    for (int i = 0; i < 4; ++i) { TCITEMW ti{TCIF_TEXT}; ti.pszText = (LPWSTR)tabs[i]; TabCtrl_InsertItem(g_tab, i, &ti); }

    // --- page 0: install
    ctl(0, L"STATIC", T(L"Папка игры:", L"Game folder:"), txt, 32, 110, 200, 20, 0);
    ctl(0, L"EDIT", L"", ES_AUTOHSCROLL | ES_READONLY | WS_BORDER, 32, 130, 508, 26, IDC_PATH);
    ctl(0, L"BUTTON", T(L"Обзор…", L"Browse…"), btn, 548, 129, 100, 28, IDC_BROWSE);
    ctl(0, L"STATIC", L"", txt, 32, 166, 616, 72, IDC_STATUS);
    ctl(0, L"BUTTON", T(L"Установить мод", L"Install the mod"), btn | BS_DEFPUSHBUTTON, 32, 244, 210, 34, IDC_INSTALL, g_fontBold);
    ctl(0, L"BUTTON", T(L"Удалить мод", L"Remove the mod"), btn, 252, 244, 150, 34, IDC_UNINSTALL);
    ctl(0, L"BUTTON", T(L"Ярлык на рабочем столе", L"Desktop shortcut"), chk, 418, 251, 236, 22, IDC_SHORTCUT);
    ctl(0, L"STATIC", T(L"Быстрый выбор (тонкая настройка — на других вкладках):", L"Quick choice (fine-tune on the other tabs):"), txt, 32, 294, 616, 20, IDC_SECTION, g_fontBold);
    for (int i = 0; i < 3; ++i) {
        HWND b = ctl(0, L"BUTTON", profName(i), BS_COMMANDLINK | WS_TABSTOP, 32, 318 + i * 62, 616, 60, IDC_PROF0 + i);
        SendMessageW(b, BCM_SETNOTE, 0, (LPARAM)T(kProfiles[i].note, kProfiles[i].noteEn));
    }
    ctl(0, L"STATIC", L"", txt, 36, 508, 612, 20, IDC_PROFNOW, g_fontBold);

    // --- page 1: transitions
    ctl(1, L"BUTTON", T(L"Включить быстрые переходы между зонами", L"Fast transitions between zones"), chk, 32, 108, 600, 24, IDC_AT, g_fontBold);
    ctl(1, L"STATIC",
        T(L"Что делает: когда Снейк уходит в соседнюю зону, мод проматывает уход, загрузку и вход в новую зону, "
          L"а на экране держит последний кадр. Переход — около 2 секунд вместо 9–10.\n\n"
          L"Не трогает: катсцены, сюжетные сцены, Game Over и Continue, меню, моменты с боссами. В онлайн-коопе "
          L"выключается сам, а если игра делает что-то незнакомое — сразу показывает обычную игру.\n\n"
          L"Когда выключить: если проходите игру впервые и хотите видеть каждую анимацию или заметили что-то странное. "
          L"Переключается прямо в игре, клавишей ниже.",
          L"What it does: when Snake leaves for the next zone, the mod fast-forwards the walk-out, the load and the walk-in "
          L"behind a still picture. A transition takes about 2 s instead of 9–10.\n\n"
          L"What it leaves alone: cutscenes, story scenes, Game Over, Continue, menus, bosses. It turns itself off in online "
          L"co-op, and shows the live game at once if the game does anything unfamiliar.\n\n"
          L"Turn it off on a first playthrough if you want to see every animation, or if something looks odd. "
          L"The key below switches it in the game."),
        txt, 36, 138, 608, 196, IDC_ATTEXT);
    ctl(1, L"BUTTON", T(L"Пропускать и то, как Снейк сам уходит из зоны", L"Also skip Snake walking out of the zone"), chk, 36, 340, 500, 22, IDC_SKIPWALK);
    slider(1, 370, T(L"Плавная смена кадра:", L"Crossfade:"), IDC_FADELBL, IDC_FADE, IDC_FADEVAL, 0, 1000, 100);
    ctl(1, L"STATIC", T(L"Клавиша в игре:", L"In-game key:"), txt, 36, 418, 170, 20, IDC_KEYLBL);
    HWND k = ctl(1, WC_COMBOBOXW, L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, 206, 414, 120, 200, IDC_KEY);
    for (int vk : kKeys) ComboBox_AddString(k, keyName(vk).c_str());
    ctl(1, L"BUTTON", T(L"Показывать подсказку на экране игры при переключении", L"Show a message in the game when switching"), chk, 36, 452, 560, 22, IDC_SHOWMSG);
    ctl(1, L"STATIC", T(L"Сохраняется сразу. Если игра запущена, она подхватит изменения примерно за секунду.",
                        L"Saved right away. A running game picks up the change within about a second."), txt, 36, 488, 608, 40, IDC_ATNOTE, g_fontSmall);

    // --- page 2: hit markers
    ctl(2, L"BUTTON", T(L"Изменять маркеры попаданий и цифры урона", L"Change hit markers and damage numbers"), chk, 32, 108, 600, 24, IDC_HUD, g_fontBold);
    ctl(2, L"STATIC", L"", SS_OWNERDRAW, 32, 138, 616, 150, IDC_PREVIEW);
    slider(2, 298, T(L"Видимость маркеров:", L"Marker opacity:"), IDC_OPLBL, IDC_OP, IDC_OPVAL, 0, 100, 10);
    slider(2, 332, T(L"Размер маркеров:", L"Marker size:"), IDC_MSLBL, IDC_MS, IDC_MSVAL, 20, 100, 10);
    slider(2, 366, T(L"Размер цифр урона:", L"Damage number size:"), IDC_DSLBL, IDC_DS, IDC_DSVAL, 50, 100, 10);
    ctl(2, L"BUTTON", T(L"Как в игре", L"As in the game"), btn, 36, 406, 150, 30, IDC_PRE0);
    ctl(2, L"BUTTON", T(L"Маленькие и заметные", L"Small but visible"), btn, 194, 406, 190, 30, IDC_PRE1);
    ctl(2, L"BUTTON", T(L"Почти убрать", L"Almost hidden"), btn, 392, 406, 150, 30, IDC_PRE2);
    ctl(2, L"STATIC",
        T(L"Маркер показывает, что вы попали. Цвет остаётся прежним: красный — обычный урон, синий — нелетальный (сон, оглушение). "
          L"Изменения появятся при следующей загрузке зоны или после перезапуска игры.",
          L"The marker shows that you hit someone. The colour stays: red is normal damage, blue is non-lethal (sleep, stun). "
          L"Changes appear at the next zone load or after restarting the game."),
        txt, 36, 446, 608, 60, IDC_HUDNOTE, g_fontSmall);

    // --- page 3: advanced
    ctl(3, L"BUTTON", T(L"Подробный лог для отладки", L"Detailed debug log"), chk, 32, 108, 600, 24, IDC_DEBUG, g_fontBold);
    ctl(3, L"STATIC", T(L"Пишет намного больше данных в папку pw_seamless\\logs и немного нагружает игру. Нужен, только если вы присылаете "
                        L"логи для разбора проблемы; без него мод работает так же.",
                        L"Writes much more data to pw_seamless\\logs and costs a little performance. Only needed when you send logs "
                        L"to report a problem; the mod works the same without it."), txt, 36, 136, 608, 40, IDC_DEBUGTEXT, g_fontSmall);
    ctl(3, L"STATIC",
        T(L"Клавиши в игре:\n"
          L"   F9 (меняется на вкладке «Переходы») — быстрые переходы вкл/выкл\n"
          L"   F6 — «я играю онлайн»: мод полностью выключается (если он сам не заметил кооп)\n"
          L"   F7 — онлайн-игра закончилась, мод снова работает",
          L"Keys in the game:\n"
          L"   F9 (change it on the Transitions tab) — fast transitions on/off\n"
          L"   F6 — \"I am playing online\": the mod turns fully off (if it did not notice co-op itself)\n"
          L"   F7 — online play is over, the mod works again"),
        txt, 32, 190, 616, 100, IDC_KEYSTEXT);
    ctl(3, L"BUTTON", T(L"Открыть папку логов", L"Open the logs folder"), btn, 32, 300, 190, 30, IDC_OPENLOGS);
    ctl(3, L"BUTTON", T(L"Открыть файл настроек", L"Open the settings file"), btn, 230, 300, 190, 30, IDC_OPENINI);
    ctl(3, L"BUTTON", T(L"Сбросить настройки", L"Reset settings"), btn, 428, 300, 190, 30, IDC_RESET);
    ctl(3, L"STATIC", T(L"Удалить мод можно кнопкой «Удалить мод» на вкладке «Главная» или вручную: удалите файл "
                        L"mgspw\\winmm.dll в папке игры.",
                        L"Remove the mod with \"Remove the mod\" on the Main tab, or by hand: delete mgspw\\winmm.dll "
                        L"in the game folder."), txt, 32, 350, 616, 40, IDC_REMOVETEXT, g_fontSmall);

    ctl(-1, L"STATIC", L"", txt | SS_ENDELLIPSIS, 16, 572, 520, 20, IDC_FOOTER);
    ctl(-1, L"BUTTON", T(L"Закрыть", L"Close"), btn, 568, 566, 100, 30, IDC_CLOSE);
    SetWindowPos(g_tab, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);   // page controls lie on top of the tab control
}

static std::wstring windowTitle() {
    std::wstring ver = modVersionIn(embeddedDll());
    return L"PW Seamless" + (ver.empty() ? L"" : L" " + ver) + T(L" — установка и настройки", L" — install and settings");
}
static void populate(int tab, bool shortcut) {   // create every control in the current language and fill in the values
    buildUi();
    TabCtrl_SetCurSel(g_tab, tab); showPage(tab);
    setText(IDC_PATH, g_root.empty() ? T(L"(не найдена)", L"(not found)") : g_root);
    Button_SetCheck(item(IDC_SHORTCUT), shortcut ? BST_CHECKED : BST_UNCHECKED);
    syncControls(); updateStatus();
    SetWindowTextW(g_wnd, windowTitle().c_str());
}

static void applyProfile(int i) {
    const Profile& p = kProfiles[i];
    g_set.at = p.at; g_set.hud = p.hud;
    if (p.hud) { g_set.op = p.op; g_set.ms = p.ms; g_set.ds = p.ds; }
    changed(T(L"Переходы — сразу, маркеры — при следующей загрузке зоны.", L"Transitions now, markers at the next zone load."));
}

static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: {
        g_wnd = h; trace("create");
        populate(g_startTab, true); trace("populated");
        footer(canSaveLive() ? T(L"Настройки сохраняются сразу при изменении.", L"Settings are saved as soon as you change them.")
                             : T(L"Выберите вариант и нажмите «Установить мод».", L"Pick a choice and press \"Install the mod\"."));
        SetTimer(h, 1, 2000, nullptr);
        return 0;
    }
    case WM_APP_RELANG: {
        int tab = TabCtrl_GetCurSel(g_tab);
        bool shortcut = Button_GetCheck(item(IDC_SHORTCUT)) == BST_CHECKED;
        SendMessageW(h, WM_SETREDRAW, FALSE, 0);
        HWND c;
        while ((c = GetWindow(h, GW_CHILD)) != nullptr) DestroyWindow(c);
        for (auto& pg : g_page) pg.clear();
        populate(tab, shortcut);
        SendMessageW(h, WM_SETREDRAW, TRUE, 0);
        RedrawWindow(h, nullptr, nullptr, RDW_ERASE | RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_FRAME);
        footer(canSaveLive() ? T(L"Язык сохранён. Надписи в игре сменятся примерно за секунду.", L"Language saved. In-game messages switch within about a second.")
                             : T(L"Язык сохранится при установке мода.", L"The language is saved when you install the mod."));
        return 0;
    }
    case WM_TIMER: updateStatus(); return 0;
    case WM_ACTIVATE:
        if (LOWORD(w) != WA_INACTIVE && !g_root.empty() && fileExists(iniPath()) && g_wnd) {   // the in-game key may have changed it
            Settings s = g_set; loadSettings(iniPath(), s);
            if (s.at != g_set.at) { g_set = s; syncControls(); }
        }
        return 0;
    case WM_NOTIFY:
        if (((NMHDR*)l)->idFrom == IDC_TAB && ((NMHDR*)l)->code == TCN_SELCHANGE) showPage(TabCtrl_GetCurSel(g_tab));
        return 0;
    case WM_CTLCOLORSTATIC: {
        HDC dc = (HDC)w; SetBkMode(dc, TRANSPARENT);
        int id = GetDlgCtrlID((HWND)l);
        if (id == IDC_STATUS || id == IDC_FOOTER || id == IDC_SUBTITLE) SetTextColor(dc, RGB(70, 70, 70));
        return (LRESULT)GetSysColorBrush(COLOR_WINDOW);
    }
    case WM_DRAWITEM: {
        DRAWITEMSTRUCT* d = (DRAWITEMSTRUCT*)l;
        if (d->CtlID == IDC_PREVIEW) { drawPreview(d->hDC, d->rcItem); return TRUE; }
        break;
    }
    case WM_HSCROLL: {
        int id = GetDlgCtrlID((HWND)l);
        int v = (int)SendMessageW((HWND)l, TBM_GETPOS, 0, 0);
        if (id == IDC_FADE) { g_set.fade = (v + 25) / 50 * 50; changed(T(L"Действует со следующего перехода.", L"Applies from the next transition.")); }
        if (id == IDC_OP) { g_set.op = v; changed(T(L"Маркеры изменятся при следующей загрузке зоны.", L"Markers change at the next zone load.")); }
        if (id == IDC_MS) { g_set.ms = v; changed(T(L"Маркеры изменятся при следующей загрузке зоны.", L"Markers change at the next zone load.")); }
        if (id == IDC_DS) { g_set.ds = v; changed(T(L"Цифры изменятся при следующей загрузке зоны.", L"Numbers change at the next zone load.")); }
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(w), code = HIWORD(w);
        switch (id) {
        case IDC_BROWSE: browse(); break;
        case IDC_INSTALL: doInstall(); break;
        case IDC_UNINSTALL: doUninstall(); break;
        case IDC_PROF0: case IDC_PROF1: case IDC_PROF2: applyProfile(id - IDC_PROF0); break;
        case IDC_AT: g_set.at = Button_GetCheck(item(id)) == BST_CHECKED; changed(T(L"Действует сразу.", L"Applies right away.")); break;
        case IDC_SKIPWALK: g_set.skipWalk = Button_GetCheck(item(id)) == BST_CHECKED; changed(T(L"Действует со следующего перехода.", L"Applies from the next transition.")); break;
        case IDC_SHOWMSG: g_set.showMsg = Button_GetCheck(item(id)) == BST_CHECKED; changed(T(L"Действует сразу.", L"Applies right away.")); break;
        case IDC_HUD: g_set.hud = Button_GetCheck(item(id)) == BST_CHECKED; changed(T(L"Маркеры изменятся при следующей загрузке зоны.", L"Markers change at the next zone load.")); break;
        case IDC_DEBUG: g_set.debug = Button_GetCheck(item(id)) == BST_CHECKED; changed(T(L"Действует со следующего запуска игры.", L"Applies from the next game start.")); break;
        case IDC_KEY:
            if (code == CBN_SELCHANGE) {
                int s = ComboBox_GetCurSel(item(IDC_KEY));
                if (s >= 0 && s < (int)(sizeof(kKeys) / sizeof(kKeys[0]))) { g_set.toggleKey = kKeys[s]; changed(T(L"Действует сразу.", L"Applies right away.")); }
            }
            break;
        case IDC_PRE0: g_set.hud = true; g_set.op = 100; g_set.ms = 100; g_set.ds = 100; changed(T(L"Маркеры изменятся при следующей загрузке зоны.", L"Markers change at the next zone load.")); break;
        case IDC_PRE1: g_set.hud = true; g_set.op = 80; g_set.ms = 50; g_set.ds = 80; changed(T(L"Маркеры изменятся при следующей загрузке зоны.", L"Markers change at the next zone load.")); break;
        case IDC_PRE2: g_set.hud = true; g_set.op = 15; g_set.ms = 100; g_set.ds = 70; changed(T(L"Маркеры изменятся при следующей загрузке зоны.", L"Markers change at the next zone load.")); break;
        case IDC_OPENLOGS: {
            std::wstring d = dataDir() + L"\\logs";
            if (dirExists(d)) ShellExecuteW(h, L"open", d.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            else footer(T(L"Логов пока нет: они появятся после запуска игры с модом.", L"No logs yet: they appear after the game runs with the mod."));
            break;
        }
        case IDC_OPENINI:
            if (fileExists(iniPath())) ShellExecuteW(h, L"open", L"notepad.exe", (L"\"" + iniPath() + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
            else footer(T(L"Файла настроек пока нет: он появится при установке.", L"No settings file yet: it is created on install."));
            break;
        case IDC_RESET:
            if (MessageBoxW(h, T(L"Вернуть все настройки к рекомендуемым?", L"Reset all settings to the recommended ones?"), L"PW Seamless", MB_YESNO | MB_ICONQUESTION) == IDYES) {
                { int lang = g_set.lang; g_set = Settings(); g_set.lang = lang; } changed(T(L"Переходы — сразу, маркеры — при следующей загрузке зоны.", L"Transitions now, markers at the next zone load."));
            }
            break;
        case IDC_LANG:
            if (code == CBN_SELCHANGE) {
                int sel = ComboBox_GetCurSel(item(IDC_LANG));
                if (sel >= 0 && sel <= 2 && sel != g_set.lang) {
                    g_set.lang = sel; pickLanguage(sel);
                    if (canSaveLive()) saveSettings(iniPath(), g_set);
                    PostMessageW(h, WM_APP_RELANG, 0, 0);
                }
            }
            break;
        case IDC_CLOSE: DestroyWindow(h); break;
        }
        return 0;
    }
    case WM_DESTROY: PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int show) {
    trace("main"); SetProcessDPIAware();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    INITCOMMONCONTROLSEX ic{sizeof(ic), ICC_TAB_CLASSES | ICC_BAR_CLASSES | ICC_STANDARD_CLASSES | ICC_LINK_CLASS};
    trace("com"); InitCommonControlsEx(&ic); trace("icc");
    HDC sdc = GetDC(nullptr); g_dpi = GetDeviceCaps(sdc, LOGPIXELSY) / 96.0; ReleaseDC(nullptr, sdc);
    auto mkFont = [](int pt, int weight) {
        return CreateFontW(-S(pt), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    };
    g_font = mkFont(15, FW_NORMAL); g_fontBold = mkFont(15, FW_SEMIBOLD); g_fontTitle = mkFont(26, FW_SEMIBOLD); g_fontSmall = mkFont(13, FW_NORMAL);

    int langArg = -1;                        // --lang auto|ru|en (used when restarting with admin rights) wins over the ini
    int argc = 0; LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i) {
        if (wcscmp(argv[i], L"--tab") == 0 && i + 1 < argc) g_startTab = clampi(_wtoi(argv[++i]), 0, 3);
        else if (wcscmp(argv[i], L"--lang") == 0 && i + 1 < argc) { ++i; langArg = 0; for (int k = 1; k < 3; ++k) if (_wcsicmp(argv[i], kLangCodes[k]) == 0) langArg = k; }
        else if (isGameRoot(argv[i])) g_root = argv[i];      // passed on when restarted with admin rights
    }
    if (argv) LocalFree(argv);
    trace("args"); if (g_root.empty()) g_root = findGame(); trace("found");
    if (!g_root.empty() && fileExists(iniPath())) loadSettings(iniPath(), g_set);
    if (langArg >= 0) g_set.lang = langArg;
    pickLanguage(g_set.lang);

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = wndProc; wc.hInstance = inst; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW); wc.lpszClassName = L"PWSeamlessSetup";
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    trace(RegisterClassExW(&wc) ? "class ok" : "class FAILED");
    RECT r{0, 0, S(680), S(608)};
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_CLIPCHILDREN;
    AdjustWindowRect(&r, style, FALSE);
    HWND h = CreateWindowExW(0, wc.lpszClassName, windowTitle().c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT,
                             r.right - r.left, r.bottom - r.top, nullptr, nullptr, inst, nullptr);
    trace(h ? "window ok" : "window FAILED"); ShowWindow(h, show); UpdateWindow(h); trace("shown");
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(h, &msg)) continue;
        TranslateMessage(&msg); DispatchMessageW(&msg);
    }
    CoUninitialize();
    return 0;
}
