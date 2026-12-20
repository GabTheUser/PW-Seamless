// PW Seamless — "lab" stage (0.5): scout v2 + manual fast-forward of game logic (F8 toggles it),
// frozen picture during fast-forward, observation of the stage-loader actor.
//
// A winmm.dll proxy that changes NOTHING in the game. It only measures:
//   * every file open / read / close done by the game exe (with timings, callers and frame numbers)
//   * frame presentation (Present) and frame stalls
//   * Sleep / Wait calls (to find artificial delays), aggregated per second
//   * LOAD clusters: periods of loader activity (= area transitions / mission loads)
//   * how the game hands jobs to its loader threads (SetEvent / ReleaseSemaphore / waits) during loads
//   * one-time memory snapshot of the decrypted game code (for offline analysis, stays on this PC)
// Log:  <game>\mgspw\pw_seamless\logs\scout_YYYYMMDD_HHMMSS.log
// Dump: <game>\mgspw\pw_seamless\dump\pw_image_<pe timestamp>.bin
// Hotkeys (game window focused): F9 = transition started, F10 = walking animation started, F11 = control returned.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <intrin.h>

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <algorithm>

#include "winmm_forwards.h"
#pragma comment(lib, "gdi32.lib")

#pragma intrinsic(_ReturnAddress)

#define SCOUT_VERSION "0.9.1"
// Found by the settings program to show which version is installed.
extern "C" __declspec(dllexport) const char g_pwSeamlessVersion[] = "PWSEAMLESS_VERSION=" SCOUT_VERSION;

// ---------------------------------------------------------------------------
// Time
// ---------------------------------------------------------------------------
static LARGE_INTEGER g_qpf, g_qpc0;
static inline int64_t nowUs() {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (int64_t)((t.QuadPart - g_qpc0.QuadPart) * 1000000.0 / (double)g_qpf.QuadPart);
}

// ---------------------------------------------------------------------------
// Exe module range / caller formatting
// ---------------------------------------------------------------------------
static uintptr_t g_exeBase = 0, g_exeEnd = 0;
static std::wstring g_exeDir, g_exePath;

static void fmtAddr(char* out, size_t n, const void* p) {
    uintptr_t a = (uintptr_t)p;
    if (a >= g_exeBase && a < g_exeEnd) snprintf(out, n, "+%llx", (unsigned long long)(a - g_exeBase));
    else snprintf(out, n, "?%llx", (unsigned long long)a);
}

// Up to maxShown callers inside the exe (frames outside the exe are skipped).
static void fmtStack(char* out, size_t n, int maxShown = 3) {
    void* fr[24];
    USHORT c = RtlCaptureStackBackTrace(2, 24, fr, nullptr);
    size_t used = 0; int shown = 0;
    out[0] = 0;
    for (USHORT i = 0; i < c && shown < maxShown; ++i) {
        uintptr_t a = (uintptr_t)fr[i];
        if (a < g_exeBase || a >= g_exeEnd) continue;
        int w = snprintf(out + used, n - used, "%s+%llx", shown ? "<" : "", (unsigned long long)(a - g_exeBase));
        if (w < 0 || (size_t)w >= n - used) break;
        used += w; ++shown;
    }
    if (!shown) snprintf(out, n, "-");
}

// ---------------------------------------------------------------------------
// Logger (buffered; flushed by the monitor thread). Every line: [ms] f<frame> T<thread>
// ---------------------------------------------------------------------------
static std::atomic<uint64_t> g_frames{0};
static SRWLOCK g_logLock = SRWLOCK_INIT;
static std::string g_logBuf;
static HANDLE g_logFile = INVALID_HANDLE_VALUE;
static std::atomic<uint64_t> g_logBytes{0};
static std::atomic<bool> g_verboseReads{true};
static const uint64_t kVerboseCap = 300ull * 1024 * 1024;   // stop per-read lines after 300 MB of log

static void logf(const char* fmt, ...) {
    char line[2048];
    int64_t t = nowUs();
    int p = snprintf(line, sizeof(line), "[%9lld.%03lld] f%-7llu T%-5lu ", (long long)(t / 1000), (long long)(t % 1000),
                     (unsigned long long)g_frames.load(), GetCurrentThreadId());
    va_list ap; va_start(ap, fmt);
    int q = vsnprintf(line + p, sizeof(line) - p - 2, fmt, ap);
    va_end(ap);
    if (q < 0) q = 0;
    size_t len = std::min<size_t>(p + q, sizeof(line) - 2);
    line[len++] = '\r'; line[len++] = '\n';
    AcquireSRWLockExclusive(&g_logLock);
    g_logBuf.append(line, len);
    ReleaseSRWLockExclusive(&g_logLock);
}

static void flushLog() {
    std::string out;
    AcquireSRWLockExclusive(&g_logLock);
    out.swap(g_logBuf);
    ReleaseSRWLockExclusive(&g_logLock);
    if (out.empty() || g_logFile == INVALID_HANDLE_VALUE) return;
    DWORD w = 0;
    WriteFile(g_logFile, out.data(), (DWORD)out.size(), &w, nullptr);
    uint64_t total = g_logBytes += out.size();
    if (total > kVerboseCap && g_verboseReads.exchange(false))
        logf("NOTE log is over 300 MB: per-read lines disabled, summaries continue");
}

static std::string narrow(const wchar_t* w) {
    if (!w) return "(null)";
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, &s[0], n, nullptr, nullptr);
    return s;
}

// ---------------------------------------------------------------------------
// Global counters
// ---------------------------------------------------------------------------
static std::atomic<uint64_t> g_totReads{0}, g_totBytes{0}, g_totIoUs{0}, g_totOpens{0};
static std::atomic<uint64_t> g_totSleepUs{0}, g_totWaitUs{0};
static std::atomic<int64_t>  g_lastPresentUs{0};
static std::atomic<int64_t>  g_maxGapUs{0};       // reset at load begin

// ---------------------------------------------------------------------------
// LOAD clusters: from the first file operation after >= 1.5 s of silence
// until 1.5 s of silence again.
// ---------------------------------------------------------------------------
static const int64_t kLoadIdleUs = 1500000;
static std::atomic<bool> g_loadActive{false};
static std::atomic<int64_t> g_lastIoUs{-100000000};
static std::atomic<uint64_t> g_lastIoFrame{0};
static std::atomic<uint64_t> g_ioFrames{0};      // number of distinct frames that had file operations
static std::atomic<int> g_loadNo{0};
struct LoadStart { int64_t t; uint64_t frames, reads, bytes, ioUs, opens, ioFrames, sleepUs, waitUs; };
static SRWLOCK g_loadLock = SRWLOCK_INIT;
static LoadStart g_ls{};

static void noteIo() {
    int64_t t = nowUs();
    uint64_t f = g_frames.load();
    if (g_lastIoFrame.exchange(f) != f) ++g_ioFrames;
    if (!g_loadActive.exchange(true)) {
        AcquireSRWLockExclusive(&g_loadLock);
        g_ls = {t, f, g_totReads.load(), g_totBytes.load(), g_totIoUs.load(), g_totOpens.load(), g_ioFrames.load(),
                g_totSleepUs.load(), g_totWaitUs.load()};
        ReleaseSRWLockExclusive(&g_loadLock);
        g_maxGapUs = 0;
        logf("==== LOAD #%d BEGIN ====", ++g_loadNo);
    }
    g_lastIoUs = t;
}

// Transition markers (hotkeys)
static std::atomic<int64_t> g_lastF9Us{-100000000};
static std::atomic<bool> g_transitionOpen{false};

// Detailed sync logging only around loads / marked transitions (and only if enabled in the ini).
static bool g_logSync = false;
static bool syncLogActive() {
    if (!g_logSync) return false;
    int64_t t = nowUs();
    if (g_loadActive || t - g_lastIoUs.load() < kLoadIdleUs) return true;
    return g_transitionOpen && t - g_lastF9Us.load() < 30000000;
}

// ---------------------------------------------------------------------------
// Loader threads and the handles they wait on / signal
// ---------------------------------------------------------------------------
static thread_local bool t_isIo = false;                 // loader thread: woke up on a handle, then read game data
static thread_local HANDLE t_lastWaitH = nullptr;        // last handle this thread was woken by
static SRWLOCK g_hLock = SRWLOCK_INIT;
static std::unordered_set<HANDLE> g_ioWaitHandles;      // handles loader threads wait on (= job queue)
static std::unordered_set<HANDLE> g_ioSignalHandles;    // handles loader threads signal (= job done)

static bool inSet(std::unordered_set<HANDLE>& s, HANDLE h) {
    AcquireSRWLockShared(&g_hLock);
    bool r = s.count(h) != 0;
    ReleaseSRWLockShared(&g_hLock);
    return r;
}
static bool addSet(std::unordered_set<HANDLE>& s, HANDLE h) {
    if (inSet(s, h)) return false;
    AcquireSRWLockExclusive(&g_hLock);
    bool r = s.insert(h).second;
    ReleaseSRWLockExclusive(&g_hLock);
    return r;
}
static void delHandle(HANDLE h) {
    AcquireSRWLockExclusive(&g_hLock);
    g_ioWaitHandles.erase(h); g_ioSignalHandles.erase(h);
    ReleaseSRWLockExclusive(&g_hLock);
}

// Called on every game-data read/open. A thread that was woken by a handle and then reads data is a loader,
// and that handle is its job queue.
static void classifyIoThread() {
    HANDLE h = t_lastWaitH;
    if (!h) return;
    bool newThread = !t_isIo;
    t_isIo = true;
    if (addSet(g_ioWaitHandles, h) || newThread) {
        void* fr[24]; char stk[160]; size_t used = 0; int shown = 0; stk[0] = 0;
        USHORT c = RtlCaptureStackBackTrace(1, 24, fr, nullptr);
        for (USHORT i = 0; i < c && shown < 6; ++i) {
            uintptr_t a = (uintptr_t)fr[i];
            if (a < g_exeBase || a >= g_exeEnd) continue;
            int w = snprintf(stk + used, sizeof(stk) - used, "%s+%llx", shown ? "<" : "", (unsigned long long)(a - g_exeBase));
            if (w < 0 || (size_t)w >= sizeof(stk) - used) break;
            used += w; ++shown;
        }
        logf("SYNC loader thread identified: woken by h=%p (job queue), then reads data at %s", h, shown ? stk : "-");
    }
}

// ---------------------------------------------------------------------------
// File tracking
// ---------------------------------------------------------------------------
struct FileInfo {
    int id;
    std::string name;
    uint64_t size;
    uint64_t reads = 0, bytes = 0, ioUs = 0;
};
static SRWLOCK g_fileLock = SRWLOCK_INIT;
static std::unordered_map<HANDLE, FileInfo> g_files;
static std::atomic<int> g_nextFileId{1};
// Bytes read per file name during the current LOAD (survives CloseHandle), for LOAD summaries.
static std::unordered_map<std::string, uint64_t> g_loadFiles;   // guarded by g_fileLock

static std::string shortPath(std::string s) {
    std::string dir = narrow(g_exeDir.c_str());
    if (s.size() > dir.size() && _strnicmp(s.c_str(), dir.c_str(), dir.size()) == 0) s = s.substr(dir.size() + 1);
    return s;
}

// ---------------------------------------------------------------------------
// Sleep / wait aggregation (per caller, dumped once per second)
// ---------------------------------------------------------------------------
struct BlockStat { uintptr_t caller; char type; uint32_t count; uint64_t us; };
static SRWLOCK g_blockLock = SRWLOCK_INIT;
static BlockStat g_block[64];
static int g_blockN = 0;
static uint32_t g_blockDropped = 0;

static void addBlock(char type, void* caller, uint64_t us) {
    AcquireSRWLockExclusive(&g_blockLock);
    int i = 0;
    for (; i < g_blockN; ++i)
        if (g_block[i].caller == (uintptr_t)caller && g_block[i].type == type) break;
    if (i == g_blockN) {
        if (g_blockN < 64) g_block[g_blockN++] = {(uintptr_t)caller, type, 0, 0};
        else { ++g_blockDropped; i = -1; }
    }
    if (i >= 0) { g_block[i].count++; g_block[i].us += us; }
    ReleaseSRWLockExclusive(&g_blockLock);
}

static void dumpBlocks() {
    BlockStat copy[64]; int n; uint32_t dropped;
    AcquireSRWLockExclusive(&g_blockLock);
    n = g_blockN; memcpy(copy, g_block, sizeof(BlockStat) * n); dropped = g_blockDropped;
    g_blockN = 0; g_blockDropped = 0;
    ReleaseSRWLockExclusive(&g_blockLock);
    if (!n) return;
    std::sort(copy, copy + n, [](const BlockStat& a, const BlockStat& b) { return a.us > b.us; });
    std::string s = "BLOCK/1s";
    char tmp[128], addr[32];
    for (int i = 0; i < n && i < 10; ++i) {
        if (copy[i].us < 500 && i > 0) break;
        fmtAddr(addr, sizeof(addr), (void*)copy[i].caller);
        snprintf(tmp, sizeof(tmp), " | %c %s x%u %.1fms", copy[i].type, addr, copy[i].count, copy[i].us / 1000.0);
        s += tmp;
    }
    if (dropped) { snprintf(tmp, sizeof(tmp), " | dropped=%u", dropped); s += tmp; }
    logf("%s", s.c_str());
}

// ---------------------------------------------------------------------------
// Real function pointers
// ---------------------------------------------------------------------------
static decltype(&CreateFileW)           o_CreateFileW;
static decltype(&CreateFileA)           o_CreateFileA;
static decltype(&ReadFile)              o_ReadFile;
static decltype(&WriteFile)             o_WriteFile;
static decltype(&CloseHandle)           o_CloseHandle;
static decltype(&Sleep)                 o_Sleep;
static decltype(&WaitForSingleObject)   o_WaitForSingleObject;
static decltype(&WaitForSingleObjectEx) o_WaitForSingleObjectEx;
static decltype(&SetEvent)              o_SetEvent;
static decltype(&ResetEvent)            o_ResetEvent;
static decltype(&ReleaseSemaphore)      o_ReleaseSemaphore;
static decltype(&CreateEventA)          o_CreateEventA;
static decltype(&CreateEventW)          o_CreateEventW;
static decltype(&CreateSemaphoreA)      o_CreateSemaphoreA;
static decltype(&CreateThread)          o_CreateThread;
static decltype(&LoadLibraryExA)        o_LoadLibraryExA;
static decltype(&LoadLibraryExW)        o_LoadLibraryExW;
static decltype(&GetProcAddress)        o_GetProcAddress;
typedef HRESULT(WINAPI* PFN_CreateDXGIFactory1)(REFIID, void**);
static PFN_CreateDXGIFactory1           o_CreateDXGIFactory1;
static PFN_D3D11_CREATE_DEVICE          o_D3D11CreateDevice;
static decltype(&QueryPerformanceCounter) o_QueryPerformanceCounter;

// ---------------------------------------------------------------------------
// LAB: fast-forward ("turbo") of the game's logic clock.
// The game logic is woken 60 times a second by a timer thread that measures time with QueryPerformanceCounter.
// For calls coming from that thread only, virtual time runs N times faster (and its Sleep is N times shorter),
// so the game runs N logic frames per real frame. Rendering, audio and other threads keep real time.
// ---------------------------------------------------------------------------
static const DWORD kKnownPeTimestamp = 0x6aa628a0;       // the only game build these addresses are valid for
static bool g_knownVersion = false;
static uintptr_t g_timerFnBegin = 0x76150, g_timerFnEnd = 0x76259;   // frame timer thread function (RVA)
static uintptr_t g_mainThreadStart = 0x764b0;                        // game main thread entry (RVA)
static uintptr_t g_frameWaitRet = 0x14ae7;                           // return address of the per-frame wait (RVA)
static uintptr_t g_flagStageReady = 0x10a6ccc;                       // stage actor waits for this in state 2
static uintptr_t g_flagSubJobs = 0x1507f98;                          // pending stage-loader sub-jobs

static int g_turboFactor = 8;
static bool g_freezeInTurbo = true;
static volatile int g_fadeMs = 300;                // crossfade from the frozen picture into the new zone (0 = off)
static int g_settleMaxMs = 600;           // keep the frozen picture until the new zone renders smoothly (max)       // don't show the game's frames while fast-forwarding (keep the last one)
static bool g_stageHookOn = true;         // observe the stage-loader actor (+cc0f0) through an inline hook
static bool g_stageTrapOn = false;        // hardware write breakpoint on the actor's state (done its job in 0.5)
static bool g_watchOn = false;            // log changes of game globals once per logic frame (looking for "control back")
static uintptr_t g_watchBegin = 0x10a4000, g_watchEnd = 0x10a8000;   // game globals: status word +10a6c50, manager actor +10a6cf0
static bool g_broadOn = false;            // whole-.data recording (lab-0.7; costs FPS)
static std::atomic<bool> g_autoTransition{true};   // fast-forward transitions automatically (ini AutoTransition, toggled in game)
static volatile int g_toggleKey = VK_F9;          // in-game on/off key for fast transitions (ini ToggleKey)
static volatile bool g_showMsg = true;            // on-screen message when it is toggled (ini ShowMessages)
static std::wstring g_iniPath;                     // mgspw\pw_seamless\pw_seamless.ini
static void readLiveSettings(bool first);
static bool g_statusTrapOn = false;       // write trap on the status word: which code locks player control
static uintptr_t g_statusRva = 0x10a6c50;
static uintptr_t g_moveTargetRva = 0x117f1b0;   // 4 dwords at +0,+8,+10,+18: where a scripted walk takes Snake
static volatile bool g_skipWalkOut = true;      // also fast-forward Snake walking out of the zone
static const uint32_t ST_LOCK = 0x08000000, ST_REQ = 0x1000, ST_FADE = 0x8000, ST_SMALL = 0x100000;
static std::atomic<bool> g_autoActive{false}, g_manualOn{false}, g_autoCancel{false};
static std::atomic<uint64_t> g_autoNo{0};
static uintptr_t g_broadBegin = 0xe9c000, g_broadEnd = 0x1889568 & ~(uintptr_t)3;   // whole .data -> binary file
static std::wstring g_logBase;            // log path without ".log"
static uintptr_t g_stageRva = 0xcc0f0;    // stage-loader actor update function (RVA)
static int g_turboKey = 0;                 // manual fast-forward key; 0 = off (developer feature, 119 = F8)
static bool g_turboHold = false;          // false: key toggles turbo; true: turbo while the key is held
static int g_turboMaxSec = 20;            // toggle mode: turbo switches itself off after this many seconds
static bool g_autoTurboOnLoad = false;

// Short audible feedback without blocking the caller.
static DWORD WINAPI beepThread(LPVOID p) { DWORD v = (DWORD)(uintptr_t)p; Beep(v & 0xffff, v >> 16); return 0; }
static void beep(DWORD freq, DWORD ms) {
    HANDLE h = CreateThread(nullptr, 0, beepThread, (LPVOID)(uintptr_t)(freq | (ms << 16)), 0, nullptr);
    if (h) CloseHandle(h);
}

static std::atomic<int> g_speed{1};
static std::atomic<uint64_t> g_logicTicks{0};
static std::atomic<DWORD> g_mainTid{0};

static inline bool fromTimerThread(void* ra) {
    uintptr_t a = (uintptr_t)ra;
    return g_knownVersion && a >= g_exeBase + g_timerFnBegin && a < g_exeBase + g_timerFnEnd;
}

static BOOL WINAPI hk_QueryPerformanceCounter(LARGE_INTEGER* p) {
    BOOL r = o_QueryPerformanceCounter(p);
    if (r && p && fromTimerThread(_ReturnAddress())) {
        // Only the frame timer thread calls from there, so these statics are single-threaded.
        static bool init = false;
        static int64_t aReal = 0, aVirt = 0;
        static int cur = 1;
        int64_t real = p->QuadPart;
        int sp = g_speed.load();
        if (!init) { init = true; aReal = aVirt = real; }
        if (sp != cur) { aVirt += (real - aReal) * cur; aReal = real; cur = sp; }   // keep virtual time continuous
        p->QuadPart = aVirt + (real - aReal) * cur;
    }
    return r;
}

// ---------------------------------------------------------------------------
// File hooks
// ---------------------------------------------------------------------------
static bool isDataPath(const std::string& p) {
    // game data; ignore saves and our own files
    return p.find("savedata") == std::string::npos && p.find("pw_seamless") == std::string::npos;
}

static void onOpen(const std::string& path, HANDLE h, DWORD access, DWORD disp, DWORD flags, int64_t dtUs) {
    char stk[96]; fmtStack(stk, sizeof(stk));
    if (h == INVALID_HANDLE_VALUE) {
        DWORD e = GetLastError();
        logf("OPEN-FAIL err=%lu \"%s\" acc=%lx disp=%lu at %s", e, shortPath(path).c_str(), access, disp, stk);
        return;
    }
    LARGE_INTEGER sz{};
    BY_HANDLE_FILE_INFORMATION bi{};
    bool isDir = GetFileInformationByHandle(h, &bi) && (bi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
    if (!isDir) GetFileSizeEx(h, &sz);
    FileInfo fi;
    fi.id = g_nextFileId++;
    fi.name = shortPath(path);
    fi.size = (uint64_t)sz.QuadPart;
    bool readOnly = (access & (GENERIC_WRITE | FILE_WRITE_DATA | FILE_APPEND_DATA)) == 0;
    bool data = !isDir && readOnly && isDataPath(fi.name);
    if (data) { classifyIoThread(); noteIo(); ++g_totOpens; }
    logf("OPEN #%d \"%s\" size=%llu acc=%lx disp=%lu flags=%lx took=%.3fms at %s", fi.id, fi.name.c_str(),
         (unsigned long long)fi.size, access, disp, flags, dtUs / 1000.0, stk);
    AcquireSRWLockExclusive(&g_fileLock);
    g_files[h] = std::move(fi);
    ReleaseSRWLockExclusive(&g_fileLock);
}

static HANDLE WINAPI hk_CreateFileW(LPCWSTR p, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD fl, HANDLE tmpl) {
    int64_t t0 = nowUs();
    HANDLE h = o_CreateFileW(p, acc, share, sa, disp, fl, tmpl);
    DWORD err = GetLastError();
    onOpen(narrow(p), h, acc, disp, fl, nowUs() - t0);
    SetLastError(err);
    return h;
}

static HANDLE WINAPI hk_CreateFileA(LPCSTR p, DWORD acc, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD disp, DWORD fl, HANDLE tmpl) {
    int64_t t0 = nowUs();
    HANDLE h = o_CreateFileA(p, acc, share, sa, disp, fl, tmpl);
    DWORD err = GetLastError();
    onOpen(p ? p : "(null)", h, acc, disp, fl, nowUs() - t0);
    SetLastError(err);
    return h;
}

static BOOL WINAPI hk_ReadFile(HANDLE h, LPVOID buf, DWORD n, LPDWORD pRead, LPOVERLAPPED ov) {
    bool tracked;
    AcquireSRWLockShared(&g_fileLock);
    tracked = g_files.find(h) != g_files.end();
    ReleaseSRWLockShared(&g_fileLock);
    if (!tracked) return o_ReadFile(h, buf, n, pRead, ov);

    uint64_t off = 0;
    if (ov) off = ov->Offset | ((uint64_t)ov->OffsetHigh << 32);
    else { LARGE_INTEGER z{}, cur{}; if (SetFilePointerEx(h, z, &cur, FILE_CURRENT)) off = (uint64_t)cur.QuadPart; }

    DWORD localRead = 0;
    int64_t t0 = nowUs();
    BOOL r = o_ReadFile(h, buf, n, pRead ? pRead : (ov ? nullptr : &localRead), ov);
    DWORD err = GetLastError();
    int64_t t1 = nowUs();
    DWORD got = pRead ? *pRead : localRead;
    uint64_t dt = (uint64_t)(t1 - t0);

    int id = 0; bool data = false;
    AcquireSRWLockExclusive(&g_fileLock);
    auto it = g_files.find(h);
    if (it != g_files.end()) {
        id = it->second.id; it->second.reads++; it->second.bytes += got; it->second.ioUs += dt;
        data = isDataPath(it->second.name);
        if (data) g_loadFiles["#" + std::to_string(id) + " " + it->second.name] += got;
    }
    ReleaseSRWLockExclusive(&g_fileLock);
    if (data) {
        classifyIoThread();
        noteIo();
        g_totReads++; g_totBytes += got; g_totIoUs += dt;
    }

    if (g_verboseReads) {
        char stk[96]; fmtStack(stk, sizeof(stk));
        logf("READ #%d off=0x%llx len=%lu got=%lu %.3fms%s at %s", id, (unsigned long long)off, n, got, dt / 1000.0,
             r ? "" : " FAILED", stk);
    }
    SetLastError(err);
    return r;
}

static BOOL WINAPI hk_WriteFile(HANDLE h, LPCVOID buf, DWORD n, LPDWORD pW, LPOVERLAPPED ov) {
    int id = 0;
    AcquireSRWLockShared(&g_fileLock);
    auto it = g_files.find(h);
    if (it != g_files.end()) id = it->second.id;
    ReleaseSRWLockShared(&g_fileLock);
    BOOL r = o_WriteFile(h, buf, n, pW, ov);
    if (id) { DWORD err = GetLastError(); logf("WRITE #%d len=%lu", id, n); SetLastError(err); }
    return r;
}

static BOOL WINAPI hk_CloseHandle(HANDLE h) {
    FileInfo fi; bool had = false;
    AcquireSRWLockExclusive(&g_fileLock);
    auto it = g_files.find(h);
    if (it != g_files.end()) { fi = std::move(it->second); g_files.erase(it); had = true; }
    ReleaseSRWLockExclusive(&g_fileLock);
    if (!had) delHandle(h);
    BOOL r = o_CloseHandle(h);
    if (had) {
        DWORD err = GetLastError();
        logf("CLOSE #%d reads=%llu bytes=%llu io=%.1fms", fi.id, (unsigned long long)fi.reads,
             (unsigned long long)fi.bytes, fi.ioUs / 1000.0);
        if (fi.reads && isDataPath(fi.name)) noteIo();
        SetLastError(err);
    }
    return r;
}

// ---------------------------------------------------------------------------
// Timing / synchronisation hooks
// ---------------------------------------------------------------------------
static void WINAPI hk_Sleep(DWORD ms) {
    void* ra = _ReturnAddress();
    int64_t t0 = nowUs();
    int sp = g_speed.load();
    if (sp > 1 && ms > 0 && ms != INFINITE && fromTimerThread(ra)) ms /= sp;   // even tick spacing during turbo
    o_Sleep(ms);
    uint64_t dt = (uint64_t)(nowUs() - t0);
    g_totSleepUs += dt;
    addBlock('S', ra, dt);
}

static const char* waitResName(DWORD r) {
    switch (r) { case WAIT_OBJECT_0: return "ready"; case WAIT_TIMEOUT: return "timeout"; case WAIT_ABANDONED: return "abandoned";
                 case WAIT_IO_COMPLETION: return "apc"; default: return "failed"; }
}

static void perLogicFrame();
static void onWait(HANDLE h, DWORD ms, DWORD r, uint64_t dt, void* ra) {
    if (r == WAIT_OBJECT_0) {
        t_lastWaitH = h;
        // one logic frame of the game = main thread woken at its per-frame wait
        if (g_knownVersion && (uintptr_t)ra == g_exeBase + g_frameWaitRet) {
            DWORD m = g_mainTid.load();
            if (!m || m == GetCurrentThreadId()) { ++g_logicTicks; if (m) perLogicFrame(); }
        }
    }
    if (t_isIo) {
        if (r == WAIT_OBJECT_0 && dt >= 500 && syncLogActive()) {
            char stk[96]; fmtStack(stk, sizeof(stk), 3);
            logf("WAKE loader got job h=%p after %.2fms at %s", h, dt / 1000.0, stk);
        }
    } else if (syncLogActive() && inSet(g_ioSignalHandles, h)) {
        char stk[160]; fmtStack(stk, sizeof(stk), 6);
        logf("%s game thread %s h=%p timeout=%lu waited=%.2fms -> %s at %s", ms == 0 ? "POLL" : "WAIT-DONE",
             ms == 0 ? "checks" : "waits for", h, ms, dt / 1000.0, waitResName(r), stk);
    }
}

static DWORD WINAPI hk_WaitForSingleObject(HANDLE h, DWORD ms) {
    void* ra = _ReturnAddress();
    int64_t t0 = nowUs();
    DWORD r = o_WaitForSingleObject(h, ms);
    DWORD err = GetLastError();
    uint64_t dt = (uint64_t)(nowUs() - t0);
    if (dt >= 1000) { g_totWaitUs += dt; addBlock('W', ra, dt); }
    onWait(h, ms, r, dt, ra);
    SetLastError(err);
    return r;
}

static DWORD WINAPI hk_WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL alert) {
    void* ra = _ReturnAddress();
    int64_t t0 = nowUs();
    DWORD r = o_WaitForSingleObjectEx(h, ms, alert);
    DWORD err = GetLastError();
    uint64_t dt = (uint64_t)(nowUs() - t0);
    if (dt >= 1000) { g_totWaitUs += dt; addBlock('W', ra, dt); }
    onWait(h, ms, r, dt, ra);
    SetLastError(err);
    return r;
}

static void onSignal(const char* api, HANDLE h, long count) {
    bool active = syncLogActive();
    if (t_isIo && !inSet(g_ioWaitHandles, h)) {
        bool first = addSet(g_ioSignalHandles, h);
        if (first || active) {
            char stk[160]; fmtStack(stk, sizeof(stk), first ? 6 : 3);
            logf("DONE loader signals %s h=%p%s at %s", api, h, first ? " (first time)" : "", stk);
        }
    } else if (active && inSet(g_ioWaitHandles, h)) {
        char stk[200]; fmtStack(stk, sizeof(stk), 8);
        logf("SUBMIT %s thread wakes loader: %s h=%p count=%ld at %s", t_isIo ? "loader" : "game", api, h, count, stk);
    } else if (active) {
        char stk[160]; fmtStack(stk, sizeof(stk), 5);
        logf("SIG %s h=%p count=%ld at %s", api, h, count, stk);
    }
}

static BOOL WINAPI hk_SetEvent(HANDLE h) {
    BOOL r = o_SetEvent(h);
    DWORD err = GetLastError();
    onSignal("SetEvent", h, 1);
    SetLastError(err);
    return r;
}

static BOOL WINAPI hk_ResetEvent(HANDLE h) {
    BOOL r = o_ResetEvent(h);
    DWORD err = GetLastError();
    if (syncLogActive() && (inSet(g_ioSignalHandles, h) || inSet(g_ioWaitHandles, h))) {
        char stk[96]; fmtStack(stk, sizeof(stk), 3);
        logf("RESET %s thread resets h=%p at %s", t_isIo ? "loader" : "game", h, stk);
    }
    SetLastError(err);
    return r;
}

static BOOL WINAPI hk_ReleaseSemaphore(HANDLE h, LONG n, LPLONG prev) {
    BOOL r = o_ReleaseSemaphore(h, n, prev);
    DWORD err = GetLastError();
    onSignal("ReleaseSemaphore", h, n);
    SetLastError(err);
    return r;
}

static void onCreateSync(const char* kind, HANDLE h, const char* extra) {
    char stk[96]; fmtStack(stk, sizeof(stk), 3);
    logf("SYNC create %s h=%p %s at %s", kind, h, extra, stk);
}
static HANDLE WINAPI hk_CreateEventA(LPSECURITY_ATTRIBUTES sa, BOOL manual, BOOL init, LPCSTR name) {
    HANDLE h = o_CreateEventA(sa, manual, init, name);
    DWORD err = GetLastError();
    onCreateSync("event", h, manual ? "manual-reset" : "auto-reset");
    SetLastError(err);
    return h;
}
static HANDLE WINAPI hk_CreateEventW(LPSECURITY_ATTRIBUTES sa, BOOL manual, BOOL init, LPCWSTR name) {
    HANDLE h = o_CreateEventW(sa, manual, init, name);
    DWORD err = GetLastError();
    onCreateSync("event", h, manual ? "manual-reset" : "auto-reset");
    SetLastError(err);
    return h;
}
static HANDLE WINAPI hk_CreateSemaphoreA(LPSECURITY_ATTRIBUTES sa, LONG init, LONG maxc, LPCSTR name) {
    HANDLE h = o_CreateSemaphoreA(sa, init, maxc, name);
    DWORD err = GetLastError();
    char ex[48]; snprintf(ex, sizeof(ex), "init=%ld max=%ld", init, maxc);
    onCreateSync("semaphore", h, ex);
    SetLastError(err);
    return h;
}

static HANDLE WINAPI hk_CreateThread(LPSECURITY_ATTRIBUTES sa, SIZE_T st, LPTHREAD_START_ROUTINE fn, LPVOID arg, DWORD fl, LPDWORD pTid) {
    DWORD tid = 0;
    HANDLE h = o_CreateThread(sa, st, fn, arg, fl, &tid);
    DWORD err = GetLastError();
    if (pTid) *pTid = tid;
    char a[32], stk[96]; fmtAddr(a, sizeof(a), (void*)fn); fmtStack(stk, sizeof(stk));
    logf("THREAD new T%lu start=%s arg=%p at %s", tid, a, arg, stk);
    if (g_knownVersion && (uintptr_t)fn == g_exeBase + g_mainThreadStart) {
        g_mainTid = tid;
        logf("LAB game main thread is T%lu", tid);
    }
    SetLastError(err);
    return h;
}

static HMODULE WINAPI hk_LoadLibraryExA(LPCSTR n, HANDLE f, DWORD fl) {
    HMODULE m = o_LoadLibraryExA(n, f, fl);
    DWORD err = GetLastError();
    logf("LOADLIB \"%s\" -> %p", n ? n : "(null)", m);
    SetLastError(err);
    return m;
}

static HMODULE WINAPI hk_LoadLibraryExW(LPCWSTR n, HANDLE f, DWORD fl) {
    HMODULE m = o_LoadLibraryExW(n, f, fl);
    DWORD err = GetLastError();
    logf("LOADLIB \"%s\" -> %p", narrow(n).c_str(), m);
    SetLastError(err);
    return m;
}

static SRWLOCK g_gpaLock = SRWLOCK_INIT;
static std::unordered_set<std::string>* g_gpaSeen;
static FARPROC WINAPI hk_GetProcAddress(HMODULE m, LPCSTR name) {
    FARPROC p = o_GetProcAddress(m, name);
    DWORD err = GetLastError();
    char key[300];
    if ((uintptr_t)name <= 0xffff) snprintf(key, sizeof(key), "%p!#%u", m, (unsigned)(uintptr_t)name);
    else snprintf(key, sizeof(key), "%p!%.250s", m, name);
    bool first;
    AcquireSRWLockExclusive(&g_gpaLock);
    first = g_gpaSeen->insert(key).second;
    ReleaseSRWLockExclusive(&g_gpaLock);
    if (first) {
        wchar_t mod[MAX_PATH] = L"?";
        GetModuleFileNameW(m, mod, MAX_PATH);
        const wchar_t* base = wcsrchr(mod, L'\\');
        logf("GETPROC %s!%s -> %p", narrow(base ? base + 1 : mod).c_str(), strchr(key, '!') + 1, p);
    }
    SetLastError(err);
    return p;
}

// ---------------------------------------------------------------------------
// Frame hooks (DXGI vtables)
// ---------------------------------------------------------------------------
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_Present1)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateSwapChain)(IDXGIFactory*, IUnknown*, DXGI_SWAP_CHAIN_DESC*, IDXGISwapChain**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateSwapChainForHwnd)(IDXGIFactory2*, IUnknown*, HWND, const DXGI_SWAP_CHAIN_DESC1*,
                                                               const DXGI_SWAP_CHAIN_FULLSCREEN_DESC*, IDXGIOutput*, IDXGISwapChain1**);
static PFN_Present o_Present;
static PFN_Present1 o_Present1;
static PFN_CreateSwapChain o_CreateSwapChain;
static PFN_CreateSwapChainForHwnd o_CreateSwapChainForHwnd;

static bool patchPtr(void** slot, void* hook, void** orig) {
    if (*slot == hook) return false;
    DWORD old;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old)) return false;
    if (orig && !*orig) *orig = *slot;
    *slot = hook;
    VirtualProtect(slot, sizeof(void*), old, &old);
    return true;
}

static void onFrame() {
    int64_t t = nowUs();
    int64_t last = g_lastPresentUs.exchange(t);
    uint64_t f = ++g_frames;
    if (last > 0) {
        int64_t gap = t - last;
        int64_t m = g_maxGapUs.load();
        while (gap > m && !g_maxGapUs.compare_exchange_weak(m, gap)) {}
        if (gap > 50000) logf("STALL frame=%llu gap=%.1fms", (unsigned long long)f, gap / 1000.0);
    }
}

static std::atomic<bool> g_waitableSwapchain{false};
static std::atomic<uint64_t> g_shown{0}, g_skipped{0};
static std::atomic<int> g_lastSync{-1};

// ---------------------------------------------------------------------------
// LAB: crossfade. Every shown frame is copied to g_last (one GPU copy). While fast-forwarding nothing is
// presented, so the screen keeps that picture. Afterwards the picture is held until the new zone renders
// smoothly ("settle"), then g_last is drawn over the game's frames with a fading weight.
// All drawing happens in the Present hook on the game's render thread, inside our own device context state
// (SwapDeviceContextState), so the game's pipeline state is untouched. No reference to the back buffer is
// kept between frames, so ResizeBuffers keeps working.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// LAB: HUD capture (CaptureKey, default F5). Records every draw call of one frame: shaders, input layout,
// textures, render target, viewport, blend state and the vertices of small draws, then saves the finished
// frame and every texture/render target used in it as PNG (pw_seamless\capture\cap_*). Used to find how
// the hit circles and damage numbers are drawn. Pure observation: nothing the game draws is changed.
// Files stay on this PC.
// ---------------------------------------------------------------------------
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexed)(ID3D11DeviceContext*, UINT, UINT, INT);
typedef void(STDMETHODCALLTYPE* PFN_Draw)(ID3D11DeviceContext*, UINT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawIndexedInstanced)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
typedef void(STDMETHODCALLTYPE* PFN_DrawInstanced)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateInputLayout)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT, const void*, SIZE_T, ID3D11InputLayout**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateVS)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11VertexShader**);
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreatePS)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, ID3D11PixelShader**);
static PFN_CreateInputLayout o_CreateInputLayout; static PFN_CreateVS o_CreateVS; static PFN_CreatePS o_CreatePS;
static thread_local bool t_ownDraw = false;        // our own crossfade draws are not recorded
static SRWLOCK g_capLock = SRWLOCK_INIT;
static std::unordered_map<void*, std::string> g_layouts;              // input layout -> its elements
static std::unordered_map<void*, std::vector<uint8_t>> g_shaderCode;  // shader -> bytecode
static std::atomic<int> g_capState{0};             // 0 idle, 1 armed (starts at the next Present), 2 recording
static bool g_dumpImage = false;            // DumpGameImage=1: copy of the game's code for research
static int g_captureKey = 0;               // HUD capture key; 0 = off (developer feature, 116 = F5)
struct CapState {
    std::wstring dir; FILE* f = nullptr; int draws = 0, vertDumps = 0;
    std::vector<ID3D11Texture2D*> tex;  std::vector<bool> texIsRt;    // AddRef'd, unique
    std::vector<void*> shaders;                                       // unique, ids V#/P#
};
static CapState g_cap;

static int capTexId(ID3D11Resource* r, bool rt) {
    if (!r) return -1;
    ID3D11Texture2D* t = nullptr;
    if (FAILED(r->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&t)) || !t) return -2;
    for (size_t i = 0; i < g_cap.tex.size(); ++i)
        if (g_cap.tex[i] == t) { t->Release(); if (rt) g_cap.texIsRt[i] = true; return (int)i; }
    g_cap.tex.push_back(t); g_cap.texIsRt.push_back(rt);                // keeps the reference
    return (int)g_cap.tex.size() - 1;
}
static int capShaderId(void* s) {
    if (!s) return -1;
    for (size_t i = 0; i < g_cap.shaders.size(); ++i) if (g_cap.shaders[i] == s) return (int)i;
    g_cap.shaders.push_back(s);
    return (int)g_cap.shaders.size() - 1;
}
static bool capReadBuf(ID3D11DeviceContext* c, ID3D11Buffer* b, UINT offset, UINT size, std::vector<uint8_t>& out) {
    D3D11_BUFFER_DESC d; b->GetDesc(&d);
    if (offset >= d.ByteWidth || !size) return false;
    size = std::min(size, d.ByteWidth - offset);
    ID3D11Device* dev = nullptr; b->GetDevice(&dev);
    D3D11_BUFFER_DESC sd{}; sd.ByteWidth = (size + 15) & ~15u; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Buffer* st = nullptr;
    bool ok = false;
    if (dev && SUCCEEDED(dev->CreateBuffer(&sd, nullptr, &st)) && st) {
        D3D11_BOX box{offset, 0, 0, offset + size, 1, 1};
        c->CopySubresourceRegion(st, 0, 0, 0, 0, b, 0, &box);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(c->Map(st, 0, D3D11_MAP_READ, 0, &m))) { out.assign((uint8_t*)m.pData, (uint8_t*)m.pData + size); c->Unmap(st, 0); ok = true; }
        st->Release();
    }
    if (dev) dev->Release();
    return ok;
}
static const char* blendName(D3D11_BLEND b) {
    static const char* n[] = {"?", "0", "1", "SC", "1-SC", "SA", "1-SA", "DA", "1-DA", "DC", "1-DC", "SAsat", "?", "?", "BF", "1-BF", "S1C", "1-S1C", "S1A", "1-S1A"};
    return (b >= 0 && b < 20) ? n[b] : "?";
}

static void capDraw(ID3D11DeviceContext* c, const char* kind, UINT count, UINT start, INT base, UINT inst) {
    CapState& k = g_cap;
    if (!k.f) return;
    int n = k.draws++;
    ID3D11ShaderResourceView* srv[8] = {}; c->PSGetShaderResources(0, 8, srv);
    ID3D11RenderTargetView* rtv[2] = {}; ID3D11DepthStencilView* dsv = nullptr; c->OMGetRenderTargets(2, rtv, &dsv);
    ID3D11BlendState* bs = nullptr; float bf[4] = {}; UINT sm = 0; c->OMGetBlendState(&bs, bf, &sm);
    ID3D11PixelShader* ps = nullptr; c->PSGetShader(&ps, nullptr, nullptr);
    ID3D11VertexShader* vs = nullptr; c->VSGetShader(&vs, nullptr, nullptr);
    ID3D11InputLayout* il = nullptr; c->IAGetInputLayout(&il);
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED; c->IAGetPrimitiveTopology(&topo);
    UINT nvp = 1; D3D11_VIEWPORT vp{}; c->RSGetViewports(&nvp, &vp);
    ID3D11Buffer* vb = nullptr; UINT stride = 0, voff = 0; c->IAGetVertexBuffers(0, 1, &vb, &stride, &voff);
    ID3D11Buffer* ib = nullptr; DXGI_FORMAT ifmt = DXGI_FORMAT_UNKNOWN; UINT ioff = 0; c->IAGetIndexBuffer(&ib, &ifmt, &ioff);

    char line[1024]; int p = 0;
    p += snprintf(line + p, sizeof(line) - p, "D%04d %s n=%u start=%u base=%d inst=%u topo=%d | V%d P%d L%p stride=%u",
                  n, kind, count, start, base, inst, (int)topo, capShaderId(vs), capShaderId(ps), (void*)il, stride);
    ID3D11Resource* r = nullptr;
    if (rtv[0]) { rtv[0]->GetResource(&r); p += snprintf(line + p, sizeof(line) - p, " | RT=T%d", capTexId(r, true)); if (r) r->Release(); }
    else p += snprintf(line + p, sizeof(line) - p, " | RT=none");
    p += snprintf(line + p, sizeof(line) - p, " depth=%d vp=%.0f,%.0f %.0fx%.0f", dsv ? 1 : 0, vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height);
    if (bs) {
        D3D11_BLEND_DESC d; bs->GetDesc(&d); auto& t = d.RenderTarget[0];
        if (t.BlendEnable) p += snprintf(line + p, sizeof(line) - p, " blend=%s*%s%s%s", blendName(t.SrcBlend), blendName(t.DestBlend),
                                         t.BlendOp == D3D11_BLEND_OP_ADD ? "+" : "op", "");
        else p += snprintf(line + p, sizeof(line) - p, " blend=off");
    } else p += snprintf(line + p, sizeof(line) - p, " blend=default");
    p += snprintf(line + p, sizeof(line) - p, " | tex");
    for (int i = 0; i < 8; ++i)
        if (srv[i]) { srv[i]->GetResource(&r); p += snprintf(line + p, sizeof(line) - p, " t%d=T%d", i, capTexId(r, false)); if (r) r->Release(); }
    fprintf(k.f, "%s\n", line);

    // vertices of small draws (HUD quads): enough to see where on screen a draw lands
    if (vb && stride && stride <= 256 && count <= 384 && inst <= 1 && k.vertDumps < 4000) {
        UINT lo = start, hi = start + count - 1;
        bool ok = true;
        if (!strncmp(kind, "DrawIndexed", 11)) {
            std::vector<uint8_t> idx;
            UINT isz = ifmt == DXGI_FORMAT_R32_UINT ? 4 : 2;
            ok = ib && capReadBuf(c, ib, ioff + start * isz, count * isz, idx);
            if (ok) {
                lo = 0xffffffff; hi = 0;
                for (size_t i = 0; i + isz <= idx.size(); i += isz) {
                    UINT v = isz == 4 ? *(uint32_t*)&idx[i] : *(uint16_t*)&idx[i];
                    lo = std::min(lo, v); hi = std::max(hi, v);
                }
                lo += base; hi += base;
            }
        }
        std::vector<uint8_t> vtx;
        UINT nv = ok && hi >= lo ? std::min<UINT>(hi - lo + 1, 64) : 0;
        if (nv && capReadBuf(c, vb, voff + lo * stride, nv * stride, vtx)) {
            ++k.vertDumps;
            for (UINT v = 0; v < nv && (v + 1) * stride <= vtx.size(); ++v) {
                char vl[512]; int q = snprintf(vl, sizeof(vl), "      v%u:", lo + v);
                for (UINT w = 0; w < std::min<UINT>(stride / 4, 12); ++w) {
                    float fv; memcpy(&fv, &vtx[v * stride + w * 4], 4);
                    uint32_t u; memcpy(&u, &vtx[v * stride + w * 4], 4);
                    if (fv == fv && fabsf(fv) < 1e7f && (fabsf(fv) > 1e-6f || u == 0)) q += snprintf(vl + q, sizeof(vl) - q, " %.3f", fv);
                    else q += snprintf(vl + q, sizeof(vl) - q, " #%08x", u);
                }
                fprintf(k.f, "%s\n", vl);
            }
        }
    }
    for (auto s : srv) if (s) s->Release();
    for (auto t : rtv) if (t) t->Release();
    if (dsv) dsv->Release(); if (bs) bs->Release(); if (ps) ps->Release(); if (vs) vs->Release(); if (il) il->Release();
    if (vb) vb->Release(); if (ib) ib->Release();
}
// The immediate context's draw methods are short thunks inside d3d11.dll: they load the real function from the
// context object ([ctx+off]), move ctx by a fixed amount and jump there. The runtime keeps rewriting the context's
// function table, so a table hook does not stay; instead the thunk itself gets a jump to our hook, which does the
// same thing the thunk did. The thunk bytes are checked first; if they look different the capture stays off.
struct DrawThunk { int slot; uint8_t* code; uint32_t implOff, ctxAdd; };
static DrawThunk g_thunks[4];
static ID3D11DeviceContext* g_immCtx = nullptr;
static inline bool capOn(ID3D11DeviceContext* c) {
    return g_capState.load(std::memory_order_relaxed) == 2 && !t_ownDraw && c == g_immCtx;
}
template <typename F> static inline F thunkImpl(ID3D11DeviceContext* c, int i) { return *(F*)((uint8_t*)c + g_thunks[i].implOff); }
static inline void* thunkThis(ID3D11DeviceContext* c, int i) { return (uint8_t*)c + g_thunks[i].ctxAdd; }
static void STDMETHODCALLTYPE hk_DrawIndexed(ID3D11DeviceContext* c, UINT n, UINT s, INT b) {
    if (capOn(c)) capDraw(c, "DrawIndexed", n, s, b, 1);
    thunkImpl<void(*)(void*, UINT, UINT, INT)>(c, 0)(thunkThis(c, 0), n, s, b);
}
static void STDMETHODCALLTYPE hk_Draw(ID3D11DeviceContext* c, UINT n, UINT s) {
    if (capOn(c)) capDraw(c, "Draw", n, s, 0, 1);
    thunkImpl<void(*)(void*, UINT, UINT)>(c, 1)(thunkThis(c, 1), n, s);
}
static void STDMETHODCALLTYPE hk_DrawIndexedInstanced(ID3D11DeviceContext* c, UINT n, UINT i, UINT s, INT b, UINT si) {
    if (capOn(c)) capDraw(c, "DrawIndexedInst", n, s, b, i);
    thunkImpl<void(*)(void*, UINT, UINT, UINT, INT, UINT)>(c, 2)(thunkThis(c, 2), n, i, s, b, si);
}
static void STDMETHODCALLTYPE hk_DrawInstanced(ID3D11DeviceContext* c, UINT n, UINT i, UINT s, UINT si) {
    if (capOn(c)) capDraw(c, "DrawInst", n, s, 0, i);
    thunkImpl<void(*)(void*, UINT, UINT, UINT, UINT)>(c, 3)(thunkThis(c, 3), n, i, s, si);
}
// Parse one thunk: [48 83 EC xx] [44 8B 54 24 xx] 48 8B 81 <off32> 48 81 C1 <add32> ...
static bool parseThunk(const uint8_t* p, uint32_t& off, uint32_t& add) {
    size_t k = 0;
    if (p[k] == 0x48 && p[k + 1] == 0x83 && p[k + 2] == 0xEC) k += 4;
    if (p[k] == 0x44 && p[k + 1] == 0x8B && p[k + 2] == 0x54 && p[k + 3] == 0x24) k += 5;
    if (!(p[k] == 0x48 && p[k + 1] == 0x8B && p[k + 2] == 0x81)) return false;
    memcpy(&off, p + k + 3, 4); k += 7;
    if (!(p[k] == 0x48 && p[k + 1] == 0x81 && p[k + 2] == 0xC1)) return false;
    memcpy(&add, p + k + 3, 4); k += 7;
    for (size_t i = 0; i < 14; ++i) if (p[i] == 0xCC) return false;    // room for our 14-byte jump
    return off > 0 && off < 0x10000 && add < 0x100000;
}
static void hudHookContext(ID3D11DeviceContext* ctx) {
    static bool done = false;
    if (done) return;
    done = true;
    g_immCtx = ctx;
    void** vt = *(void***)ctx;
    static const int slots[4] = {12, 13, 20, 21};
    void* hooks[4] = {(void*)hk_DrawIndexed, (void*)hk_Draw, (void*)hk_DrawIndexedInstanced, (void*)hk_DrawInstanced};
    HMODULE d3d = GetModuleHandleW(L"d3d11.dll");
    for (int i = 0; i < 4; ++i) {
        uint8_t* code = (uint8_t*)vt[slots[i]];
        HMODULE m = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCWSTR)code, &m);
        uint32_t off = 0, add = 0;
        if (m != d3d || !parseThunk(code, off, add)) {
            logf("HUDCAP off: draw function %d does not look like the known d3d11 thunk (%02x %02x %02x %02x ...)", slots[i], code[0], code[1], code[2], code[3]);
            return;
        }
        g_thunks[i] = {slots[i], code, off, add};
    }
    for (int i = 0; i < 4; ++i) {
        uint8_t j[14] = {0xFF, 0x25, 0, 0, 0, 0};
        memcpy(j + 6, &hooks[i], 8);
        DWORD old;
        if (!VirtualProtect(g_thunks[i].code, 14, PAGE_EXECUTE_READWRITE, &old)) { logf("HUDCAP off: cannot patch d3d11"); return; }
        memcpy(g_thunks[i].code, j, 14);
        VirtualProtect(g_thunks[i].code, 14, old, &old);
        FlushInstructionCache(GetCurrentProcess(), g_thunks[i].code, 14);
    }
    logf("HUDCAP draw hooks installed (d3d11 thunks +%llx, impl offsets %x %x %x %x); press F5 (CaptureKey) in game to save one frame",
         (unsigned long long)(g_thunks[0].code - (uint8_t*)d3d), g_thunks[0].implOff, g_thunks[1].implOff, g_thunks[2].implOff, g_thunks[3].implOff);
}
static const char* kSemFmt(DXGI_FORMAT f) {
    switch (f) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return "f4"; case DXGI_FORMAT_R32G32B32_FLOAT: return "f3";
    case DXGI_FORMAT_R32G32_FLOAT: return "f2"; case DXGI_FORMAT_R32_FLOAT: return "f1";
    case DXGI_FORMAT_R8G8B8A8_UNORM: return "rgba8"; case DXGI_FORMAT_B8G8R8A8_UNORM: return "bgra8";
    case DXGI_FORMAT_R16G16_FLOAT: return "h2"; case DXGI_FORMAT_R16G16B16A16_FLOAT: return "h4";
    case DXGI_FORMAT_R16G16_SNORM: return "s16x2"; case DXGI_FORMAT_R16G16B16A16_SNORM: return "s16x4";
    default: return nullptr;
    }
}
static HRESULT STDMETHODCALLTYPE hk_CreateInputLayout(ID3D11Device* d, const D3D11_INPUT_ELEMENT_DESC* e, UINT n, const void* bc, SIZE_T bl, ID3D11InputLayout** out) {
    HRESULT hr = o_CreateInputLayout(d, e, n, bc, bl, out);
    if (SUCCEEDED(hr) && out && *out) {
        std::string s;
        for (UINT i = 0; i < n; ++i) {
            char b[96]; const char* f = kSemFmt(e[i].Format);
            if (f) snprintf(b, sizeof(b), "%s%u:%s@%u ", e[i].SemanticName, e[i].SemanticIndex, f, e[i].AlignedByteOffset);
            else snprintf(b, sizeof(b), "%s%u:fmt%d@%u ", e[i].SemanticName, e[i].SemanticIndex, (int)e[i].Format, e[i].AlignedByteOffset);
            s += b;
        }
        AcquireSRWLockExclusive(&g_capLock); g_layouts[*out] = s; ReleaseSRWLockExclusive(&g_capLock);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE hk_CreateVS(ID3D11Device* d, const void* bc, SIZE_T bl, ID3D11ClassLinkage* l, ID3D11VertexShader** out) {
    HRESULT hr = o_CreateVS(d, bc, bl, l, out);
    if (SUCCEEDED(hr) && out && *out && bc && bl < (1u << 20)) {
        AcquireSRWLockExclusive(&g_capLock); g_shaderCode[*out].assign((const uint8_t*)bc, (const uint8_t*)bc + bl); ReleaseSRWLockExclusive(&g_capLock);
    }
    return hr;
}
static HRESULT STDMETHODCALLTYPE hk_CreatePS(ID3D11Device* d, const void* bc, SIZE_T bl, ID3D11ClassLinkage* l, ID3D11PixelShader** out) {
    HRESULT hr = o_CreatePS(d, bc, bl, l, out);
    if (SUCCEEDED(hr) && out && *out && bc && bl < (1u << 20)) {
        AcquireSRWLockExclusive(&g_capLock); g_shaderCode[*out].assign((const uint8_t*)bc, (const uint8_t*)bc + bl); ReleaseSRWLockExclusive(&g_capLock);
    }
    return hr;
}

// ---------------------------------------------------------------------------
// HUD tweaks: hit circles (red/blue, the colour comes from the vertices) and damage numbers.
// The game's HUD textures are recognised by a hash of their pixels (same hash as in the F5 capture) at the
// moment the game hands them to Direct3D (CreateTexture2D with data, or UpdateSubresource). Their pixels are
// changed once in a copy before Direct3D gets them: nothing is done per frame.
//   circles: alpha * HitCircleOpacity%     damage digits: each glyph shrunk to DamageNumberScale% in its own cell
// ---------------------------------------------------------------------------
static uint64_t fnv64(const uint8_t* d, size_t n);
static volatile int g_circleOpacity = 80, g_digitScale = 80, g_markerScale = 50;
static volatile bool g_hudOn = true;              // ini HudTweaks: master switch for hit markers and damage numbers
static uint64_t g_testCircleHash = 0, g_testDigitHash = 0;   // test harness only (env PW_LAB_TEST_CIRCLE_HASH / _DIGIT_HASH)
static const uint64_t kCircleTex[] = {
    0x7ff9cb6511e60a3cull,   // 256x256 ring
    0xe68bb7a24c2ca40full,   // 128x128 halftone circles
    0xcd4307bb9af9d868ull,   // 64x128 halftone disk + ring
    0x115fe319ba4df3f2ull, 0x4853d2406ca032aeull, 0x5cc42f6a5c210df0ull,   // 128x96 halftone circle sheets
};
// Hit-marker sprites inside those textures (x0, y0, x1, y1 in texels, as the game's UVs address them). Only these
// cells are shrunk toward their centre; small icons in the same textures (chevrons, little circles, text) are left alone.
struct Cell { uint16_t x0, y0, x1, y1; };
struct MarkerCells { uint64_t hash; Cell cells[6]; int n; };
static const MarkerCells kMarkerCells[] = {
    {0x7ff9cb6511e60a3cull, {{0, 0, 256, 256}}, 1},                                   // ring (drawn as 4 quarters)
    {0xe68bb7a24c2ca40full, {{0, 0, 64, 64}, {64, 0, 128, 64}}, 2},                   // two halftone disks (top half)
    {0xcd4307bb9af9d868ull, {{0, 0, 64, 64}, {0, 64, 64, 128}}, 2},                   // halftone disk, ring
    {0x115fe319ba4df3f2ull, {{64, 32, 96, 64}, {96, 32, 128, 64}, {0, 64, 32, 96}, {32, 64, 64, 96}, {64, 64, 96, 96}}, 5},
    {0x4853d2406ca032aeull, {{64, 32, 96, 64}, {96, 32, 128, 64}, {0, 64, 32, 96}, {32, 64, 64, 96}, {64, 64, 96, 96}}, 5},
    {0x5cc42f6a5c210df0ull, {{64, 32, 96, 64}, {96, 32, 128, 64}, {0, 64, 32, 96}, {32, 64, 64, 96}, {64, 64, 96, 96}}, 5},
};
static const uint64_t kDigitTex = 0x1930eb1ef776bf6full;   // 512x64 "0123456789.-%"
static std::atomic<int> g_tweakSeen{0};
static bool tweakCandidate(const D3D11_TEXTURE2D_DESC& d) {
    if (d.Format != DXGI_FORMAT_R8G8B8A8_UNORM || d.MipLevels != 1 || d.ArraySize != 1 || d.SampleDesc.Count != 1) return false;
    UINT w = d.Width, h = d.Height;
    return (w == 256 && h == 256) || (w == 128 && h == 128) || (w == 64 && h == 128) || (w == 128 && h == 96) || (w == 512 && h == 64);
}
static uint64_t hashRows(const uint8_t* src, UINT pitch, UINT w, UINT h) {
    uint64_t hash = 1469598103934665603ull;
    for (UINT y = 0; y < h; ++y) { hash ^= fnv64(src + (size_t)y * pitch, w * 4); hash *= 1099511628211ull; }
    return hash;
}
static void shrinkGlyphs(std::vector<uint8_t>& img, UINT w, UINT h, float sc) {
    std::vector<uint8_t> src = img;
    auto A = [&](int x, int y) -> int { return (x < 0 || y < 0 || x >= (int)w || y >= (int)h) ? 0 : src[((size_t)y * w + x) * 4 + 3]; };
    int y0 = -1, y1 = -1;
    for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) if (A(x, y) > 8) { if (y0 < 0) y0 = y; y1 = y; }
    if (y0 < 0) return;
    float cy = (y0 + y1) / 2.0f;
    std::fill(img.begin(), img.end(), 0);
    int start = -1, glyphs = 0;
    for (int x = 0; x <= (int)w; ++x) {
        bool occ = false;
        if (x < (int)w) for (int y = y0; y <= y1 && !occ; ++y) occ = A(x, y) > 8;
        if (occ && start < 0) start = x;
        if (!occ && start >= 0) {
            int x0 = start, x1 = x - 1; start = -1; ++glyphs;
            float cx = (x0 + x1) / 2.0f;
            for (int y = y0; y <= y1; ++y) for (int xx = x0; xx <= x1; ++xx) {
                float sx = cx + (xx - cx) / sc, sy = cy + (y - cy) / sc;     // bilinear sample of the original glyph
                int ix = (int)floorf(sx), iy = (int)floorf(sy); float fx = sx - ix, fy = sy - iy;
                float acc[4] = {0, 0, 0, 0};
                for (int k = 0; k < 4; ++k) {
                    int px = ix + (k & 1), py = iy + (k >> 1);
                    if (px < x0 || px > x1 || py < y0 || py > y1) continue;
                    float wgt = ((k & 1) ? fx : 1 - fx) * ((k >> 1) ? fy : 1 - fy);
                    const uint8_t* p = &src[((size_t)py * w + px) * 4];
                    float a = p[3] * wgt;
                    acc[0] += p[0] * a; acc[1] += p[1] * a; acc[2] += p[2] * a; acc[3] += a;
                }
                uint8_t* o = &img[((size_t)y * w + xx) * 4];
                if (acc[3] > 0.5f) { for (int c = 0; c < 3; ++c) o[c] = (uint8_t)std::min(255.0f, acc[c] / acc[3] + 0.5f); o[3] = (uint8_t)std::min(255.0f, acc[3] + 0.5f); }
            }
        }
    }
    logf("HUD damage digits: %d glyphs shrunk to %d%% (rows %d-%d)", glyphs, (int)(sc * 100 + 0.5f), y0, y1);
}

// Shrinks the picture inside one cell toward the cell centre (bilinear, alpha-weighted); the rest of the cell becomes empty.
static void shrinkCell(std::vector<uint8_t>& img, UINT w, UINT h, const Cell& c, float sc) {
    int x0 = c.x0, y0 = c.y0, x1 = std::min<int>(c.x1, w) - 1, y1 = std::min<int>(c.y1, h) - 1;
    if (x1 <= x0 || y1 <= y0) return;
    std::vector<uint8_t> src((size_t)(x1 - x0 + 1) * (y1 - y0 + 1) * 4);
    int cw = x1 - x0 + 1;
    for (int y = y0; y <= y1; ++y) memcpy(&src[(size_t)(y - y0) * cw * 4], &img[((size_t)y * w + x0) * 4], cw * 4);
    float cx = (x0 + x1) / 2.0f, cy = (y0 + y1) / 2.0f;
    for (int y = y0; y <= y1; ++y) for (int x = x0; x <= x1; ++x) {
        float sx = cx + (x - cx) / sc, sy = cy + (y - cy) / sc;
        int ix = (int)floorf(sx), iy = (int)floorf(sy); float fx = sx - ix, fy = sy - iy;
        float acc[4] = {0, 0, 0, 0};
        for (int k = 0; k < 4; ++k) {
            int px = ix + (k & 1), py = iy + (k >> 1);
            if (px < x0 || px > x1 || py < y0 || py > y1) continue;
            float wgt = ((k & 1) ? fx : 1 - fx) * ((k >> 1) ? fy : 1 - fy);
            const uint8_t* p = &src[((size_t)(py - y0) * cw + (px - x0)) * 4];
            float a = p[3] * wgt;
            acc[0] += p[0] * a; acc[1] += p[1] * a; acc[2] += p[2] * a; acc[3] += a;
        }
        uint8_t* o = &img[((size_t)y * w + x) * 4];
        if (acc[3] > 0.5f) { for (int q = 0; q < 3; ++q) o[q] = (uint8_t)std::min(255.0f, acc[q] / acc[3] + 0.5f); o[3] = (uint8_t)std::min(255.0f, acc[3] + 0.5f); }
        else memset(o, 0, 4);
    }
}
// Returns true and fills out (tightly packed RGBA) if this texture is one we change.
static bool hudTweak(UINT w, UINT h, const uint8_t* src, UINT pitch, std::vector<uint8_t>& out, const char* how) {
    uint64_t hs = hashRows(src, pitch, w, h);
    bool circle = false;
    for (uint64_t c : kCircleTex) if (c == hs) circle = true;
    if (g_testCircleHash && hs == g_testCircleHash) circle = true;
    bool digits = hs == kDigitTex || (g_testDigitHash && hs == g_testDigitHash);
    const int op = g_hudOn ? g_circleOpacity : 100, ms = g_hudOn ? g_markerScale : 100, ds = g_hudOn ? g_digitScale : 100;
    if (g_tweakSeen.fetch_add(1) < 40) logf("HUD candidate texture %ux%u hash=%016llx via %s%s", w, h, (unsigned long long)hs, how,
                                             circle ? " = HIT CIRCLE" : digits ? " = DAMAGE DIGITS" : "");
    if (!(circle && (op < 100 || ms < 100)) && !(digits && ds < 100)) return false;
    out.resize((size_t)w * h * 4);
    for (UINT y = 0; y < h; ++y) memcpy(&out[(size_t)y * w * 4], src + (size_t)y * pitch, w * 4);
    if (circle) {
        int shrunk = 0;
        if (ms < 100) {
            Cell whole = {0, 0, (uint16_t)w, (uint16_t)h};
            if (g_testCircleHash && hs == g_testCircleHash) { shrinkCell(out, w, h, whole, ms / 100.0f); shrunk = 1; }
            for (const MarkerCells& m : kMarkerCells)
                if (m.hash == hs) for (int i = 0; i < m.n; ++i) { shrinkCell(out, w, h, m.cells[i], ms / 100.0f); ++shrunk; }
        }
        if (op < 100)
            for (size_t i = 3; i < out.size(); i += 4) out[i] = (uint8_t)(out[i] * op / 100);
        logf("HUD hit circle texture %016llx: opacity %d%%, %d marker(s) shrunk to %d%% (%s)", (unsigned long long)hs, op, shrunk, ms, how);
    } else shrinkGlyphs(out, w, h, ds / 100.0f);
    return true;
}
typedef HRESULT(STDMETHODCALLTYPE* PFN_CreateTex2D)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*, const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
static PFN_CreateTex2D o_CreateTex2D;
static std::atomic<int> g_emptyCandidates{0};
static HRESULT STDMETHODCALLTYPE hk_CreateTexture2D(ID3D11Device* d, const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out) {
    if (desc && tweakCandidate(*desc)) {
        if (init && init->pSysMem) {
            std::vector<uint8_t> mod;
            if (hudTweak(desc->Width, desc->Height, (const uint8_t*)init->pSysMem, init->SysMemPitch, mod, "CreateTexture2D")) {
                D3D11_SUBRESOURCE_DATA sd = *init; sd.pSysMem = mod.data(); sd.SysMemPitch = desc->Width * 4;
                return o_CreateTex2D(d, desc, &sd, out);
            }
        } else if (g_emptyCandidates.fetch_add(1) < 5) logf("HUD note: a %ux%u RGBA texture was created without data (filled later)", desc->Width, desc->Height);
    }
    return o_CreateTex2D(d, desc, init, out);
}
// UpdateSubresource is a full function in d3d11.dll (not a thunk): its first 17 bytes are moved to a trampoline.
typedef void(STDMETHODCALLTYPE* PFN_UpdateSub)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*, const void*, UINT, UINT);
static PFN_UpdateSub o_UpdateSub;
static void STDMETHODCALLTYPE hk_UpdateSubresource(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* data, UINT pitch, UINT dpitch) {
    if (r && data && sub == 0) {
        D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
        if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) {
            D3D11_TEXTURE2D_DESC d; static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
            bool full = !box || (box->left == 0 && box->top == 0 && box->right == d.Width && box->bottom == d.Height);
            std::vector<uint8_t> mod;
            if (full && tweakCandidate(d) && hudTweak(d.Width, d.Height, (const uint8_t*)data, pitch, mod, "UpdateSubresource")) {
                o_UpdateSub(c, r, sub, box, mod.data(), d.Width * 4, dpitch);
                return;
            }
        }
    }
    o_UpdateSub(c, r, sub, box, data, pitch, dpitch);
}

// Dynamic textures: the game creates the HUD textures empty and fills them with Map(WRITE_DISCARD) ... Unmap.
// While such a texture is mapped, the game is handed a buffer in normal memory instead of the driver's one; at Unmap
// that buffer is checked (and changed if it is a known HUD texture) and copied into the driver's memory.
typedef HRESULT(STDMETHODCALLTYPE* PFN_Map)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT, D3D11_MAPPED_SUBRESOURCE*);
typedef void(STDMETHODCALLTYPE* PFN_Unmap)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
static PFN_Map o_Map;
static PFN_Unmap o_Unmap;
struct Shadow { ID3D11DeviceContext* ctx; ID3D11Resource* res; uint8_t* real; UINT pitch, w, h; std::vector<uint8_t> buf; };
static SRWLOCK g_shadowLock = SRWLOCK_INIT;
static std::vector<Shadow*> g_shadows;
static std::atomic<int> g_shadowCount{0}, g_shadowMaps{0};
static HRESULT STDMETHODCALLTYPE hk_Map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags, D3D11_MAPPED_SUBRESOURCE* out) {
    HRESULT hr = o_Map(c, r, sub, type, flags, out);
    if (FAILED(hr) || type != D3D11_MAP_WRITE_DISCARD || sub != 0 || !r || !out || !out->pData) return hr;
    if (!g_hudOn || (g_circleOpacity >= 100 && g_markerScale >= 100 && g_digitScale >= 100)) return hr;
    D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim);
    if (dim != D3D11_RESOURCE_DIMENSION_TEXTURE2D) return hr;
    D3D11_TEXTURE2D_DESC d; static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
    if (!tweakCandidate(d) || out->RowPitch < d.Width * 4) return hr;
    Shadow* sh = new Shadow{c, r, (uint8_t*)out->pData, out->RowPitch, d.Width, d.Height, {}};
    sh->buf.resize((size_t)out->RowPitch * d.Height);
    AcquireSRWLockExclusive(&g_shadowLock);
    bool room = g_shadows.size() < 64;
    if (room) g_shadows.push_back(sh);
    ReleaseSRWLockExclusive(&g_shadowLock);
    if (!room) { delete sh; return hr; }
    out->pData = sh->buf.data();
    if (g_shadowMaps.fetch_add(1) == 0) logf("HUD first HUD-sized dynamic texture mapped (%ux%u): its upload is checked at Unmap", d.Width, d.Height);
    return hr;
}
static void STDMETHODCALLTYPE hk_Unmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
    Shadow* sh = nullptr;
    if (sub == 0 && r) {
        AcquireSRWLockExclusive(&g_shadowLock);
        for (size_t i = 0; i < g_shadows.size(); ++i)
            if (g_shadows[i]->ctx == c && g_shadows[i]->res == r) { sh = g_shadows[i]; g_shadows.erase(g_shadows.begin() + i); break; }
        ReleaseSRWLockExclusive(&g_shadowLock);
    }
    if (sh) {
        std::vector<uint8_t> mod;
        if (hudTweak(sh->w, sh->h, sh->buf.data(), sh->pitch, mod, "Map/Unmap")) {
            for (UINT y = 0; y < sh->h; ++y) memcpy(sh->real + (size_t)y * sh->pitch, &mod[(size_t)y * sh->w * 4], sh->w * 4);
        } else {
            memcpy(sh->real, sh->buf.data(), sh->buf.size());
        }
        delete sh;
    }
    o_Unmap(c, r, sub);
}
// Map/Unmap in d3d11.dll start with a few instructions and a RIP-relative LEA; those are moved to a trampoline
// (the LEA becomes MOV reg, imm64) and the start is replaced by a jump to the hook. Bytes are checked first.
static void* hookThunkWithLea(uint8_t* code, const uint8_t* head, size_t headLen, uint8_t leaRex, uint8_t leaModrm,
                              uint8_t movRex, uint8_t movOp, void* hook, void** orig, const char* name) {
    if (memcmp(code, head, headLen) != 0 || code[headLen] != leaRex || code[headLen + 1] != 0x8D || code[headLen + 2] != leaModrm) {
        logf("HUD note: %s has an unknown start (%02x %02x %02x %02x), not hooked", name, code[0], code[1], code[2], code[3]);
        return nullptr;
    }
    size_t moved = headLen + 7;                       // head + lea reg,[rip+rel32]
    if (moved < 14) return nullptr;
    int32_t rel; memcpy(&rel, code + headLen + 3, 4);
    uint64_t target = (uint64_t)(code + moved) + (int64_t)rel;
    uint8_t* tr = (uint8_t*)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tr) return nullptr;
    size_t n = 0;
    memcpy(tr, code, headLen); n = headLen;
    tr[n++] = movRex; tr[n++] = movOp; memcpy(tr + n, &target, 8); n += 8;          // mov reg, imm64
    uint8_t back[14] = {0xFF, 0x25, 0, 0, 0, 0}; uint8_t* ret = code + moved; memcpy(back + 6, &ret, 8);
    memcpy(tr + n, back, 14); n += 14;
    FlushInstructionCache(GetCurrentProcess(), tr, 64);
    *orig = tr;                                       // set before the jump goes in: the hook may run at once
    uint8_t j[16]; memset(j, 0x90, sizeof(j));
    j[0] = 0xFF; j[1] = 0x25; memset(j + 2, 0, 4); memcpy(j + 6, &hook, 8);
    DWORD old;
    if (!VirtualProtect(code, moved, PAGE_EXECUTE_READWRITE, &old)) return nullptr;
    memcpy(code, j, moved);
    VirtualProtect(code, moved, old, &old);
    FlushInstructionCache(GetCurrentProcess(), code, moved);
    logf("HUD %s hooked (d3d11+%llx)", name, (unsigned long long)(code - (uint8_t*)GetModuleHandleW(L"d3d11.dll")));
    return tr;
}
static void hookMapUnmap(ID3D11DeviceContext* ctx) {
    void** vt = *(void***)ctx;
    static const uint8_t kMapHead[] = {0x48, 0x83, 0xEC, 0x48, 0x4C, 0x8B, 0x54, 0x24, 0x78};      // sub rsp,48h; mov r10,[rsp+78h]
    static const uint8_t kUnmapHead[] = {0x48, 0x0F, 0xBE, 0x82, 0xB1, 0x00, 0x00, 0x00};         // movsx rax,byte ptr [rdx+0B1h]
    // Map: lea r11,[rip+x] (4C 8D 1D) -> mov r11,imm64 (49 BB).  Unmap: lea r9,[rip+x] (4C 8D 0D) -> mov r9,imm64 (49 B9)
    uint8_t* mc = (uint8_t*)vt[14]; uint8_t* uc = (uint8_t*)vt[15];
    bool mapOk = !memcmp(mc, kMapHead, 9) && mc[9] == 0x4C && mc[10] == 0x8D && mc[11] == 0x1D;
    bool unmapOk = !memcmp(uc, kUnmapHead, 8) && uc[8] == 0x4C && uc[9] == 0x8D && uc[10] == 0x0D;
    if (!mapOk || !unmapOk) {   // both or neither: a Map without Unmap would never copy the game's pixels
        logf("HUD note: Map/Unmap have an unknown start (%02x %02x %02x %02x / %02x %02x %02x %02x), not hooked",
             mc[0], mc[1], mc[2], mc[3], uc[0], uc[1], uc[2], uc[3]);
        return;
    }
    // Unmap first, so that every buffer handed out by the Map hook is copied back.
    if (!hookThunkWithLea(uc, kUnmapHead, sizeof(kUnmapHead), 0x4C, 0x0D, 0x49, 0xB9, (void*)hk_Unmap, (void**)&o_Unmap, "Unmap")) return;
    hookThunkWithLea(mc, kMapHead, sizeof(kMapHead), 0x4C, 0x1D, 0x49, 0xBB, (void*)hk_Map, (void**)&o_Map, "Map");
}
static void hookUpdateSubresource(ID3D11DeviceContext* ctx) {
    static const uint8_t kPro[17] = {0x40, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57, 0x48, 0x8d, 0x6c, 0x24, 0xf1};
    uint8_t* code = (uint8_t*)(*(void***)ctx)[48];
    if (memcmp(code, kPro, sizeof(kPro)) != 0) {
        logf("HUD note: UpdateSubresource has an unknown start (%02x %02x %02x %02x), not hooked; CreateTexture2D still is", code[0], code[1], code[2], code[3]);
        return;
    }
    uint8_t* tr = (uint8_t*)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tr) return;
    memcpy(tr, code, 17);                                  // push rbp/rsi/rdi/r12-r15; lea rbp,[rsp-0Fh]: position independent
    uint8_t back[14] = {0xFF, 0x25, 0, 0, 0, 0}; uint8_t* ret = code + 17; memcpy(back + 6, &ret, 8);
    memcpy(tr + 17, back, 14);
    FlushInstructionCache(GetCurrentProcess(), tr, 64);
    o_UpdateSub = (PFN_UpdateSub)(void*)tr;
    uint8_t j[14] = {0xFF, 0x25, 0, 0, 0, 0}; void* hk = (void*)hk_UpdateSubresource; memcpy(j + 6, &hk, 8);
    DWORD old;
    if (!VirtualProtect(code, 14, PAGE_EXECUTE_READWRITE, &old)) return;
    memcpy(code, j, 14);
    VirtualProtect(code, 14, old, &old);
    FlushInstructionCache(GetCurrentProcess(), code, 14);
    logf("HUD UpdateSubresource hooked (d3d11+%llx)", (unsigned long long)(code - (uint8_t*)GetModuleHandleW(L"d3d11.dll")));
}

static void hudHookDevice(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    if (dev) {
        void** vt = *(void***)dev;
        patchPtr(&vt[11], (void*)hk_CreateInputLayout, (void**)&o_CreateInputLayout);
        patchPtr(&vt[12], (void*)hk_CreateVS, (void**)&o_CreateVS);
        patchPtr(&vt[15], (void*)hk_CreatePS, (void**)&o_CreatePS);
        if (const char* e = getenv("PW_LAB_TEST_CIRCLE_HASH")) g_testCircleHash = _strtoui64(e, nullptr, 16);
        if (const char* e = getenv("PW_LAB_TEST_DIGIT_HASH")) g_testDigitHash = _strtoui64(e, nullptr, 16);
        patchPtr(&vt[5], (void*)hk_CreateTexture2D, (void**)&o_CreateTex2D);
        logf("HUD tweaks %s: hit markers %d%% visible and %d%% size, damage numbers %d%% size (applied when the game loads these textures)",
             g_hudOn ? "on" : "off", g_circleOpacity, g_markerScale, g_digitScale);
    }
    if (ctx) { hookUpdateSubresource(ctx); hookMapUnmap(ctx); }
    if (ctx) hudHookContext(ctx);
}

// --- PNG (stored deflate, no compression library needed)
static uint32_t crc32b(const uint8_t* d, size_t n, uint32_t c = 0) {
    static uint32_t t[256]; static bool init = false;
    if (!init) { for (uint32_t i = 0; i < 256; ++i) { uint32_t x = i; for (int k = 0; k < 8; ++k) x = x & 1 ? 0xEDB88320u ^ (x >> 1) : x >> 1; t[i] = x; } init = true; }
    c = ~c; for (size_t i = 0; i < n; ++i) c = t[(c ^ d[i]) & 0xff] ^ (c >> 8); return ~c;
}
static bool writePngRgb(const std::wstring& path, const std::vector<uint8_t>& rgb, UINT w, UINT h) {
    std::vector<uint8_t> raw; raw.reserve((size_t)(w * 3 + 1) * h);
    for (UINT y = 0; y < h; ++y) { raw.push_back(0); raw.insert(raw.end(), rgb.begin() + (size_t)y * w * 3, rgb.begin() + (size_t)(y + 1) * w * 3); }
    std::vector<uint8_t> z = {0x78, 0x01};
    uint32_t a = 1, b = 0;
    for (uint8_t v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
    for (size_t pos = 0; pos < raw.size() || pos == 0;) {
        size_t len = std::min<size_t>(65535, raw.size() - pos);
        bool last = pos + len >= raw.size();
        z.push_back(last ? 1 : 0); z.push_back(len & 0xff); z.push_back(len >> 8); z.push_back(~len & 0xff); z.push_back((~len >> 8) & 0xff);
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + len);
        pos += len; if (last) break;
    }
    uint32_t ad = (b << 16) | a; for (int s = 24; s >= 0; s -= 8) z.push_back((ad >> s) & 0xff);
    FILE* f = _wfopen(path.c_str(), L"wb"); if (!f) return false;
    auto chunk = [&](const char* type, const std::vector<uint8_t>& d) {
        uint8_t hdr[8] = {uint8_t(d.size() >> 24), uint8_t(d.size() >> 16), uint8_t(d.size() >> 8), uint8_t(d.size()),
                          (uint8_t)type[0], (uint8_t)type[1], (uint8_t)type[2], (uint8_t)type[3]};
        fwrite(hdr, 1, 8, f); if (!d.empty()) fwrite(d.data(), 1, d.size(), f);
        uint32_t c = crc32b(hdr + 4, 4); c = crc32b(d.data(), d.size(), c);
        uint8_t cb[4] = {uint8_t(c >> 24), uint8_t(c >> 16), uint8_t(c >> 8), uint8_t(c)}; fwrite(cb, 1, 4, f);
    };
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10}; fwrite(sig, 1, 8, f);
    std::vector<uint8_t> ih = {uint8_t(w >> 24), uint8_t(w >> 16), uint8_t(w >> 8), uint8_t(w), uint8_t(h >> 24), uint8_t(h >> 16), uint8_t(h >> 8), uint8_t(h), 8, 2, 0, 0, 0};
    chunk("IHDR", ih); chunk("IDAT", z); chunk("IEND", {});
    fclose(f);
    return true;
}
// --- texel decoding to RGBA8
static float halfToF(uint16_t h) {
    uint32_t s = (h >> 15) & 1, e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? m / 1024.0f / 16384.0f : e == 31 ? 65504.0f : (1 + m / 1024.0f) * powf(2.0f, (float)e - 15);
    return s ? -v : v;
}
static void bcColor(const uint8_t* b, uint8_t out[16][4], bool bc1) {
    uint16_t c0 = b[0] | b[1] << 8, c1 = b[2] | b[3] << 8;
    uint8_t p[4][4];
    auto unp = [](uint16_t c, uint8_t* o) { o[0] = ((c >> 11) & 31) * 255 / 31; o[1] = ((c >> 5) & 63) * 255 / 63; o[2] = (c & 31) * 255 / 31; o[3] = 255; };
    unp(c0, p[0]); unp(c1, p[1]);
    if (!bc1 || c0 > c1) { for (int i = 0; i < 3; ++i) { p[2][i] = (2 * p[0][i] + p[1][i]) / 3; p[3][i] = (p[0][i] + 2 * p[1][i]) / 3; } p[2][3] = p[3][3] = 255; }
    else { for (int i = 0; i < 3; ++i) { p[2][i] = (p[0][i] + p[1][i]) / 2; p[3][i] = 0; } p[2][3] = 255; p[3][3] = 0; }
    uint32_t bits = b[4] | b[5] << 8 | b[6] << 16 | (uint32_t)b[7] << 24;
    for (int i = 0; i < 16; ++i) memcpy(out[i], p[(bits >> (2 * i)) & 3], 4);
}
static bool decodeTexels(DXGI_FORMAT f, const uint8_t* src, UINT pitch, UINT w, UINT h, std::vector<uint8_t>& rgba) {
    rgba.assign((size_t)w * h * 4, 0);
    auto put = [&](UINT x, UINT y, uint8_t r, uint8_t g, uint8_t b, uint8_t a) { if (x < w && y < h) { uint8_t* o = &rgba[((size_t)y * w + x) * 4]; o[0] = r; o[1] = g; o[2] = b; o[3] = a; } };
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        for (UINT y = 0; y < h; ++y) memcpy(&rgba[(size_t)y * w * 4], src + (size_t)y * pitch, w * 4); return true;
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS:
    case DXGI_FORMAT_B8G8R8X8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) { const uint8_t* s = src + (size_t)y * pitch + x * 4;
            put(x, y, s[2], s[1], s[0], (f == DXGI_FORMAT_B8G8R8X8_UNORM || f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8X8_TYPELESS) ? 255 : s[3]); }
        return true;
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UINT:
        for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) { uint8_t v = src[(size_t)y * pitch + x]; put(x, y, v, v, v, 255); } return true;
    case DXGI_FORMAT_A8_UNORM:
        for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) put(x, y, 255, 255, 255, src[(size_t)y * pitch + x]); return true;
    case DXGI_FORMAT_R8G8_UNORM:
        for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) { const uint8_t* s = src + (size_t)y * pitch + x * 2; put(x, y, s[0], s[1], 0, 255); } return true;
    case DXGI_FORMAT_B5G6R5_UNORM:
        for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) { uint16_t v = *(const uint16_t*)(src + (size_t)y * pitch + x * 2);
            put(x, y, ((v >> 11) & 31) * 255 / 31, ((v >> 5) & 63) * 255 / 63, (v & 31) * 255 / 31, 255); } return true;
    case DXGI_FORMAT_B5G5R5A1_UNORM:
        for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) { uint16_t v = *(const uint16_t*)(src + (size_t)y * pitch + x * 2);
            put(x, y, ((v >> 10) & 31) * 255 / 31, ((v >> 5) & 31) * 255 / 31, (v & 31) * 255 / 31, (v >> 15) ? 255 : 0); } return true;
    case DXGI_FORMAT_B4G4R4A4_UNORM:
        for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) { uint16_t v = *(const uint16_t*)(src + (size_t)y * pitch + x * 2);
            put(x, y, ((v >> 8) & 15) * 17, ((v >> 4) & 15) * 17, (v & 15) * 17, (v >> 12) * 17); } return true;
    case DXGI_FORMAT_R10G10B10A2_UNORM: case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) { uint32_t v = *(const uint32_t*)(src + (size_t)y * pitch + x * 4);
            put(x, y, (v & 1023) >> 2, ((v >> 10) & 1023) >> 2, ((v >> 20) & 1023) >> 2, (v >> 30) * 85); } return true;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) { const uint16_t* s = (const uint16_t*)(src + (size_t)y * pitch + x * 8);
            auto c = [&](int i) { float v = halfToF(s[i]); return (uint8_t)(std::min(1.0f, std::max(0.0f, v)) * 255 + 0.5f); };
            put(x, y, c(0), c(1), c(2), c(3)); } return true;
    case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC1_UNORM_SRGB: case DXGI_FORMAT_BC1_TYPELESS:
    case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC2_UNORM_SRGB: case DXGI_FORMAT_BC2_TYPELESS:
    case DXGI_FORMAT_BC3_UNORM: case DXGI_FORMAT_BC3_UNORM_SRGB: case DXGI_FORMAT_BC3_TYPELESS: {
        bool bc1 = f == DXGI_FORMAT_BC1_UNORM || f == DXGI_FORMAT_BC1_UNORM_SRGB || f == DXGI_FORMAT_BC1_TYPELESS;
        bool bc2 = f == DXGI_FORMAT_BC2_UNORM || f == DXGI_FORMAT_BC2_UNORM_SRGB || f == DXGI_FORMAT_BC2_TYPELESS;
        UINT bs = bc1 ? 8 : 16;
        for (UINT by = 0; by < (h + 3) / 4; ++by) for (UINT bx = 0; bx < (w + 3) / 4; ++bx) {
            const uint8_t* b = src + (size_t)by * pitch + bx * bs;
            uint8_t px[16][4]; bcColor(bc1 ? b : b + 8, px, bc1);
            if (bc2) for (int i = 0; i < 16; ++i) px[i][3] = ((b[i / 2] >> (4 * (i & 1))) & 15) * 17;
            else if (!bc1) {
                uint8_t a[8]; a[0] = b[0]; a[1] = b[1];
                if (a[0] > a[1]) for (int i = 1; i < 7; ++i) a[i + 1] = ((7 - i) * a[0] + i * a[1]) / 7;
                else { for (int i = 1; i < 5; ++i) a[i + 1] = ((5 - i) * a[0] + i * a[1]) / 5; a[6] = 0; a[7] = 255; }
                uint64_t bits = 0; for (int i = 0; i < 6; ++i) bits |= (uint64_t)b[2 + i] << (8 * i);
                for (int i = 0; i < 16; ++i) px[i][3] = a[(bits >> (3 * i)) & 7];
            }
            for (int i = 0; i < 16; ++i) put(bx * 4 + i % 4, by * 4 + i / 4, px[i][0], px[i][1], px[i][2], px[i][3]);
        }
        return true;
    }
    default: return false;
    }
}
static UINT fmtBytes(DXGI_FORMAT f) {        // bytes per texel (non-block formats)
    switch (f) {
    case DXGI_FORMAT_R8_UNORM: case DXGI_FORMAT_R8_TYPELESS: case DXGI_FORMAT_R8_UINT: case DXGI_FORMAT_A8_UNORM: return 1;
    case DXGI_FORMAT_R8G8_UNORM: case DXGI_FORMAT_B5G6R5_UNORM: case DXGI_FORMAT_B5G5R5A1_UNORM: case DXGI_FORMAT_B4G4R4A4_UNORM: return 2;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: case DXGI_FORMAT_R16G16B16A16_TYPELESS: return 8;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 16;
    default: return 4;
    }
}
static uint64_t fnv64(const uint8_t* d, size_t n) { uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < n; ++i) { h ^= d[i]; h *= 1099511628211ull; } return h; }

// Copy mip 0 of a texture to the CPU. Returns false if it cannot be read (multisampled, depth...).
static bool capReadTexture(ID3D11DeviceContext* c, ID3D11Texture2D* t, D3D11_TEXTURE2D_DESC& d, std::vector<uint8_t>& rgba, uint64_t& hash, std::string& note) {
    t->GetDesc(&d);
    if (d.SampleDesc.Count > 1) { note = "multisampled"; return false; }
    if (d.Width > 8192 || d.Height > 8192) { note = "too big"; return false; }
    D3D11_TEXTURE2D_DESC sd = d;
    sd.MipLevels = 1; sd.ArraySize = 1; sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; sd.MiscFlags = 0;
    ID3D11Device* dev = nullptr; t->GetDevice(&dev);
    ID3D11Texture2D* st = nullptr;
    HRESULT hr = dev ? dev->CreateTexture2D(&sd, nullptr, &st) : E_FAIL;
    if (dev) dev->Release();
    if (FAILED(hr) || !st) { char b[64]; snprintf(b, sizeof(b), "staging failed %08lx", hr); note = b; return false; }
    c->CopySubresourceRegion(st, 0, 0, 0, 0, t, 0, nullptr);
    D3D11_MAPPED_SUBRESOURCE m;
    bool ok = false;
    if (SUCCEEDED(c->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        bool bc = (d.Format >= DXGI_FORMAT_BC1_TYPELESS && d.Format <= DXGI_FORMAT_BC5_SNORM);
        UINT rows = bc ? (d.Height + 3) / 4 : d.Height;
        bool bc8 = d.Format >= DXGI_FORMAT_BC1_TYPELESS && d.Format <= DXGI_FORMAT_BC1_UNORM_SRGB;
        UINT rowBytes = bc ? ((d.Width + 3) / 4) * (bc8 ? 8 : 16) : d.Width * fmtBytes(d.Format);
        rowBytes = std::min<UINT>(rowBytes, m.RowPitch);
        hash = 1469598103934665603ull;
        for (UINT y = 0; y < rows; ++y) { hash ^= fnv64((uint8_t*)m.pData + (size_t)y * m.RowPitch, rowBytes); hash *= 1099511628211ull; }
        ok = decodeTexels(d.Format, (uint8_t*)m.pData, m.RowPitch, d.Width, d.Height, rgba);
        if (!ok) { char b[64]; snprintf(b, sizeof(b), "format %d not decoded", (int)d.Format); note = b; }
        c->Unmap(st, 0);
    }
    st->Release();
    return ok;
}
// RGBA -> RGB over a grey checkerboard (so transparent parts stay visible)
static std::vector<uint8_t> overChecker(const std::vector<uint8_t>& rgba, UINT w, UINT h, bool opaque) {
    std::vector<uint8_t> rgb((size_t)w * h * 3);
    for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) {
        const uint8_t* s = &rgba[((size_t)y * w + x) * 4]; uint8_t* o = &rgb[((size_t)y * w + x) * 3];
        int bg = (((x >> 3) ^ (y >> 3)) & 1) ? 150 : 90; int a = opaque ? 255 : s[3];
        for (int i = 0; i < 3; ++i) o[i] = (uint8_t)((s[i] * a + bg * (255 - a)) / 255);
    }
    return rgb;
}

static void capBegin() {
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t name[64];
    swprintf(name, 64, L"cap_%04u%02u%02u_%02u%02u%02u_%03u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    std::wstring dir = g_exeDir + L"\\pw_seamless\\capture";
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += L"\\"; dir += name;
    CreateDirectoryW(dir.c_str(), nullptr);
    g_cap = CapState{};
    g_cap.dir = dir;
    g_cap.f = _wfopen((dir + L"\\draws.txt").c_str(), L"w");
    if (!g_cap.f) { logf("HUDCAP cannot write %ls", dir.c_str()); g_capState = 0; return; }
    fprintf(g_cap.f, "PW Seamless HUD capture, %s. One frame: every draw call in order.\n"
                     "D#### kind n start base inst topo | V#=vertex shader P#=pixel shader L=input layout | RT=T# render target, viewport, blend | t0..=T# textures\n"
                     "      v#: first floats of each vertex (small draws only)\n\n", SCOUT_VERSION);
    g_capState = 2;
    logf("HUDCAP recording one frame to %ls", dir.c_str());
}
static void capEnd(IDXGISwapChain* sc) {
    CapState& k = g_cap;
    g_capState = 0;
    if (!k.f) return;
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* c = nullptr;
    if (FAILED(sc->GetDevice(__uuidof(ID3D11Device), (void**)&dev)) || !dev) { fclose(k.f); k.f = nullptr; return; }
    dev->GetImmediateContext(&c);
    struct Img { std::wstring path; std::vector<uint8_t> rgb; UINT w, h; };
    std::vector<Img> imgs;
    // the finished frame
    ID3D11Texture2D* bb = nullptr;
    if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) && bb) {
        D3D11_TEXTURE2D_DESC d; std::vector<uint8_t> rgba; uint64_t h = 0; std::string note;
        if (capReadTexture(c, bb, d, rgba, h, note)) imgs.push_back({k.dir + L"\\frame.png", overChecker(rgba, d.Width, d.Height, true), d.Width, d.Height});
        bb->Release();
    }
    fprintf(k.f, "\n==== %d draws. Textures and render targets used:\n", k.draws);
    for (size_t i = 0; i < k.tex.size(); ++i) {
        D3D11_TEXTURE2D_DESC d; std::vector<uint8_t> rgba; uint64_t h = 0; std::string note;
        bool ok = capReadTexture(c, k.tex[i], d, rgba, h, note);
        fprintf(k.f, "T%d %ux%u fmt=%d mips=%u array=%u bind=%x %s hash=%016llx %s\n", (int)i, d.Width, d.Height, (int)d.Format, d.MipLevels,
                d.ArraySize, d.BindFlags, k.texIsRt[i] ? "RENDER-TARGET" : "texture", (unsigned long long)h, ok ? "" : note.c_str());
        if (ok) {
            wchar_t fn[96]; swprintf(fn, 96, L"\\T%03d_%ux%u_%s_%016llx.png", (int)i, d.Width, d.Height, k.texIsRt[i] ? L"rt" : L"tex", (unsigned long long)h);
            imgs.push_back({k.dir + fn, overChecker(rgba, d.Width, d.Height, false), d.Width, d.Height});
        }
        k.tex[i]->Release();
    }
    fprintf(k.f, "\n==== Shaders (bytecode saved as V#/P#.cso; disassemble with fxc /dumpbin):\n");
    AcquireSRWLockShared(&g_capLock);
    for (size_t i = 0; i < k.shaders.size(); ++i) {
        auto it = g_shaderCode.find(k.shaders[i]);
        if (it == g_shaderCode.end()) { fprintf(k.f, "S%d %p: bytecode unknown (created before the hook)\n", (int)i, k.shaders[i]); continue; }
        wchar_t fn[64]; swprintf(fn, 64, L"\\S%03d.cso", (int)i);
        FILE* sf = _wfopen((k.dir + fn).c_str(), L"wb");
        if (sf) { fwrite(it->second.data(), 1, it->second.size(), sf); fclose(sf); }
        fprintf(k.f, "S%d %p: %zu bytes hash=%016llx (V#/P# in the draw list use the same number)\n", (int)i, k.shaders[i], it->second.size(),
                (unsigned long long)fnv64(it->second.data(), it->second.size()));
    }
    fprintf(k.f, "\n==== Input layouts:\n");
    for (auto& l : g_layouts) fprintf(k.f, "L%p %s\n", l.first, l.second.c_str());
    ReleaseSRWLockShared(&g_capLock);
    fclose(k.f); k.f = nullptr;
    int nTex = (int)k.tex.size(), nDraws = k.draws;
    k.tex.clear(); k.texIsRt.clear(); k.shaders.clear();
    c->Release(); dev->Release();
    logf("HUDCAP frame captured: %d draws, %d textures; writing %zu PNG files in the background", nDraws, nTex, imgs.size());
    std::wstring dir = k.dir;
    HANDLE th = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
        auto v = (std::vector<Img>*)p;
        for (auto& i : *v) writePngRgb(i.path, i.rgb, i.w, i.h);
        logf("HUDCAP PNG files written (%zu)", v->size());
        delete v; return 0;
    }, new std::vector<Img>(std::move(imgs)), 0, nullptr);
    if (th) CloseHandle(th);
}

struct Fade {
    bool failed = false, ready = false;
    ID3D11Device* dev = nullptr; ID3D11DeviceContext1* ctx = nullptr;
    ID3DDeviceContextState* state = nullptr;
    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr;
    ID3D11BlendState* blend = nullptr; ID3D11RasterizerState* rast = nullptr;
    ID3D11Texture2D* last = nullptr; ID3D11ShaderResourceView* lastSrv = nullptr;
    UINT w = 0, h = 0; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    bool haveLast = false;
    int mode = 0;                       // 0 normal, 1 frozen (fast-forward), 2 settling, 3 fading
    int64_t modeSinceUs = 0, lastPresentUs = 0, fadeStartUs = 0;
    int smooth = 0, fadeFrames = 0;
};
static Fade g_fade;
static bool coopActive();                  // online co-op in progress: the mod stays completely passive
// Same rule as for the fast-forward: if anything unfamiliar happens, show the live game at once.
// g_fadeAbort is set by the game thread (fast-forward ended for a reason other than "control is back",
// or unfamiliar status bits appeared while the picture is held/fading); the render thread obeys it.
static std::atomic<bool> g_fadeBusy{false}, g_fadeAbort{false};
static std::atomic<const char*> g_fadeAbortWhy{""};
static void fadeAbort(const char* why) { g_fadeAbortWhy = why; g_fadeAbort = true; }

static const char* kFadeHlsl =
    "Texture2D t : register(t0);\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 p = float2((id << 1) & 2, id & 2);\n"
    "  return float4(p * float2(2, -2) + float2(-1, 1), 0, 1);\n"
    "}\n"
    "float4 ps(float4 pos : SV_Position) : SV_Target { return float4(t.Load(int3(pos.xy, 0)).rgb, 1); }\n";

static void fadeRelease(bool all) {
    Fade& f = g_fade;
    if (f.lastSrv) { f.lastSrv->Release(); f.lastSrv = nullptr; }
    if (f.last) { f.last->Release(); f.last = nullptr; }
    f.haveLast = false; f.w = f.h = 0;
    if (!all) return;
    if (f.vs) f.vs->Release(); if (f.ps) f.ps->Release(); if (f.blend) f.blend->Release(); if (f.rast) f.rast->Release();
    if (f.state) f.state->Release(); if (f.ctx) f.ctx->Release(); if (f.dev) f.dev->Release();
    f.vs = nullptr; f.ps = nullptr; f.blend = nullptr; f.rast = nullptr; f.state = nullptr; f.ctx = nullptr; f.dev = nullptr;
    f.ready = false;
}
static void fadeFail(const char* why, HRESULT hr) {
    logf("FADE disabled: %s (hr=%08lx) - the frozen picture still works, just without the crossfade", why, hr);
    fadeRelease(true);
    g_fade.failed = true;
}

static bool fadeInit(IDXGISwapChain* sc) {
    Fade& f = g_fade;
    if (f.ready) return true;
    if (f.failed) return false;
    HRESULT hr = sc->GetDevice(__uuidof(ID3D11Device), (void**)&f.dev);
    if (FAILED(hr) || !f.dev) { fadeFail("swap chain has no D3D11 device", hr); return false; }
    ID3D11Device1* dev1 = nullptr;
    hr = f.dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&dev1);
    if (FAILED(hr) || !dev1) { fadeFail("no D3D11.1 device", hr); return false; }
    ID3D11DeviceContext* ic = nullptr; f.dev->GetImmediateContext(&ic);
    hr = ic ? ic->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&f.ctx) : E_FAIL;
    if (ic) ic->Release();
    D3D_FEATURE_LEVEL lv = f.dev->GetFeatureLevel(), got;
    if (SUCCEEDED(hr)) hr = dev1->CreateDeviceContextState(0, &lv, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), &got, &f.state);
    dev1->Release();
    if (FAILED(hr)) { fadeFail("cannot create a private context state", hr); return false; }

    typedef HRESULT(WINAPI * PFN_Compile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    HMODULE dc = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    PFN_Compile compile = dc ? (PFN_Compile)GetProcAddress(dc, "D3DCompile") : nullptr;
    if (!compile) { fadeFail("d3dcompiler_47.dll not available", 0); return false; }
    ID3DBlob *bvs = nullptr, *bps = nullptr, *err = nullptr;
    hr = compile(kFadeHlsl, strlen(kFadeHlsl), "fade", nullptr, nullptr, "vs", "vs_4_0", 0, 0, &bvs, &err);
    if (err) { err->Release(); err = nullptr; }
    if (SUCCEEDED(hr)) hr = compile(kFadeHlsl, strlen(kFadeHlsl), "fade", nullptr, nullptr, "ps", "ps_4_0", 0, 0, &bps, &err);
    if (err) err->Release();
    if (SUCCEEDED(hr)) hr = f.dev->CreateVertexShader(bvs->GetBufferPointer(), bvs->GetBufferSize(), nullptr, &f.vs);
    if (SUCCEEDED(hr)) hr = f.dev->CreatePixelShader(bps->GetBufferPointer(), bps->GetBufferSize(), nullptr, &f.ps);
    if (bvs) bvs->Release(); if (bps) bps->Release();
    if (FAILED(hr)) { fadeFail("shader setup failed", hr); return false; }
    D3D11_BLEND_DESC bd{};
    bd.RenderTarget[0].BlendEnable = TRUE;
    bd.RenderTarget[0].SrcBlend = D3D11_BLEND_BLEND_FACTOR; bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_BLEND_FACTOR;
    bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO; bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = f.dev->CreateBlendState(&bd, &f.blend);
    D3D11_RASTERIZER_DESC rd{}; rd.FillMode = D3D11_FILL_SOLID; rd.CullMode = D3D11_CULL_NONE; rd.DepthClipEnable = TRUE;
    if (SUCCEEDED(hr)) hr = f.dev->CreateRasterizerState(&rd, &f.rast);
    if (FAILED(hr)) { fadeFail("state objects failed", hr); return false; }
    f.ready = true;
    logf("FADE ready: crossfade %d ms, waits up to %d ms for the new zone to render smoothly", g_fadeMs, g_settleMaxMs);
    return true;
}

// Copy the frame that is about to be shown into g_last.
static void fadeCapture(IDXGISwapChain* sc) {
    Fade& f = g_fade;
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) || !bb) return;
    D3D11_TEXTURE2D_DESC d; bb->GetDesc(&d);
    if (!f.last || d.Width != f.w || d.Height != f.h || d.Format != f.fmt) {
        fadeRelease(false);
        D3D11_TEXTURE2D_DESC td = d;
        td.MipLevels = 1; td.ArraySize = 1; td.SampleDesc.Count = 1; td.SampleDesc.Quality = 0;
        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE; td.CPUAccessFlags = 0; td.MiscFlags = 0;
        HRESULT hr = (d.SampleDesc.Count == 1) ? f.dev->CreateTexture2D(&td, nullptr, &f.last) : E_NOTIMPL;
        if (SUCCEEDED(hr)) hr = f.dev->CreateShaderResourceView(f.last, nullptr, &f.lastSrv);
        if (FAILED(hr)) { bb->Release(); fadeFail("cannot copy the back buffer", hr); return; }
        f.w = d.Width; f.h = d.Height; f.fmt = d.Format;
        logf("FADE picture buffer %ux%u fmt=%d", d.Width, d.Height, d.Format);
    }
    f.ctx->CopyResource(f.last, bb);
    f.haveLast = true;
    bb->Release();
}

// Draw g_last over the back buffer with weight a (1 = only the old picture).
static void fadeDraw(IDXGISwapChain* sc, float a) {
    Fade& f = g_fade;
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) || !bb) return;
    ID3D11RenderTargetView* rtv = nullptr;
    HRESULT hr = f.dev->CreateRenderTargetView(bb, nullptr, &rtv);
    if (SUCCEEDED(hr)) {
        ID3DDeviceContextState* prev = nullptr;
        f.ctx->SwapDeviceContextState(f.state, &prev);
        D3D11_VIEWPORT vp{0, 0, (float)f.w, (float)f.h, 0, 1};
        float bf[4] = {a, a, a, a};
        f.ctx->OMSetRenderTargets(1, &rtv, nullptr);
        f.ctx->OMSetBlendState(f.blend, bf, 0xffffffff);
        f.ctx->RSSetState(f.rast);
        f.ctx->RSSetViewports(1, &vp);
        f.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        f.ctx->IASetInputLayout(nullptr);
        f.ctx->VSSetShader(f.vs, nullptr, 0);
        f.ctx->PSSetShader(f.ps, nullptr, 0);
        f.ctx->PSSetShaderResources(0, 1, &f.lastSrv);
        t_ownDraw = true;
        f.ctx->Draw(3, 0);
        t_ownDraw = false;
        ID3D11ShaderResourceView* nullSrv = nullptr; ID3D11RenderTargetView* nullRtv = nullptr;
        f.ctx->PSSetShaderResources(0, 1, &nullSrv);
        f.ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
        f.ctx->SwapDeviceContextState(prev, nullptr);
        if (prev) prev->Release();
        rtv->Release();
    }
    bb->Release();
}


// ---------------------------------------------------------------------------
// On-screen message ("toast") in the top-left corner, e.g. when fast transitions are turned on/off in the game.
// The text is drawn once with GDI into a small texture, then drawn over the game's frame (own context state).
// ---------------------------------------------------------------------------
static SRWLOCK g_toastLock = SRWLOCK_INIT;
static std::wstring g_toastText;
static uint32_t g_toastColor = 0;                  // accent strip colour (0xRRGGBB)
static std::atomic<int> g_toastGen{0};
static std::atomic<int64_t> g_toastUntilUs{0};
static std::atomic<int> g_uiLang{0};             // ini Language: 0 = auto (Windows language), 1 = ru, 2 = en
static int parseLanguage(const wchar_t* v) {
    if (_wcsicmp(v, L"ru") == 0) return 1;
    if (_wcsicmp(v, L"en") == 0) return 2;
    return 0;
}
static bool uiRussian() {
    int lang = g_uiLang.load();
    if (lang) return lang == 1;
    LANGID l = PRIMARYLANGID(GetUserDefaultUILanguage());
    return l == 0x19 || l == 0x22 || l == 0x23 || l == 0x3f;  // ru, uk, be, kk
}
static void toastShow(const std::wstring& text, uint32_t accent, int ms) {
    if (!g_showMsg) return;
    AcquireSRWLockExclusive(&g_toastLock);
    g_toastText = text; g_toastColor = accent;
    ReleaseSRWLockExclusive(&g_toastLock);
    g_toastUntilUs = nowUs() + (int64_t)ms * 1000;
    ++g_toastGen;
}
struct Toast {
    bool failed = false, ready = false;
    ID3D11VertexShader* vs = nullptr; ID3D11PixelShader* ps = nullptr;
    ID3D11BlendState* blend = nullptr; ID3D11Buffer* cb = nullptr;
    ID3D11Texture2D* tex = nullptr; ID3D11ShaderResourceView* srv = nullptr;
    int gen = -1, texW = 0, texH = 0; UINT forH = 0, forW = 0;
};
static Toast g_toast;
static const char* kToastHlsl =
    "cbuffer c : register(b0) { float4 rect; float4 scr; };\n"      // rect: x,y,w,h in pixels; scr: width,height,alpha
    "Texture2D t : register(t0);\n"
    "float4 vs(uint id : SV_VertexID) : SV_Position {\n"
    "  float2 p = rect.xy + float2(id & 1, id >> 1) * rect.zw;\n"
    "  return float4(p.x / scr.x * 2 - 1, 1 - p.y / scr.y * 2, 0, 1);\n"
    "}\n"
    "float4 ps(float4 pos : SV_Position) : SV_Target { float4 c = t.Load(int3(pos.xy - rect.xy, 0)); return float4(c.rgb, c.a * scr.z); }\n";
static bool toastInit() {
    Toast& t = g_toast; Fade& f = g_fade;
    if (t.ready) return true;
    if (t.failed || !f.ready) return false;
    typedef HRESULT(WINAPI * PFN_Compile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*, ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**, ID3DBlob**);
    HMODULE dc = LoadLibraryExW(L"d3dcompiler_47.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    PFN_Compile compile = dc ? (PFN_Compile)GetProcAddress(dc, "D3DCompile") : nullptr;
    ID3DBlob *bvs = nullptr, *bps = nullptr, *err = nullptr;
    HRESULT hr = compile ? compile(kToastHlsl, strlen(kToastHlsl), "toast", nullptr, nullptr, "vs", "vs_4_0", 0, 0, &bvs, &err) : E_FAIL;
    if (err) { err->Release(); err = nullptr; }
    if (SUCCEEDED(hr)) hr = compile(kToastHlsl, strlen(kToastHlsl), "toast", nullptr, nullptr, "ps", "ps_4_0", 0, 0, &bps, &err);
    if (err) err->Release();
    if (SUCCEEDED(hr)) hr = f.dev->CreateVertexShader(bvs->GetBufferPointer(), bvs->GetBufferSize(), nullptr, &t.vs);
    if (SUCCEEDED(hr)) hr = f.dev->CreatePixelShader(bps->GetBufferPointer(), bps->GetBufferSize(), nullptr, &t.ps);
    if (bvs) bvs->Release(); if (bps) bps->Release();
    D3D11_BLEND_DESC bd{};
    auto& r = bd.RenderTarget[0];
    r.BlendEnable = TRUE; r.SrcBlend = D3D11_BLEND_SRC_ALPHA; r.DestBlend = D3D11_BLEND_INV_SRC_ALPHA; r.BlendOp = D3D11_BLEND_OP_ADD;
    r.SrcBlendAlpha = D3D11_BLEND_ZERO; r.DestBlendAlpha = D3D11_BLEND_ONE; r.BlendOpAlpha = D3D11_BLEND_OP_ADD;
    r.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    if (SUCCEEDED(hr)) hr = f.dev->CreateBlendState(&bd, &t.blend);
    D3D11_BUFFER_DESC cbd{32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    if (SUCCEEDED(hr)) hr = f.dev->CreateBuffer(&cbd, nullptr, &t.cb);
    if (FAILED(hr)) { logf("TOAST disabled: setup failed (hr=%08lx); the key still works, with beeps", hr); t.failed = true; return false; }
    t.ready = true;
    return true;
}
// Render the current text into a texture sized for a back buffer of height bbH.
static bool toastBuild(UINT bbW, UINT bbH) {
    Toast& t = g_toast;
    AcquireSRWLockShared(&g_toastLock);
    std::wstring text = g_toastText; uint32_t accent = g_toastColor;
    ReleaseSRWLockShared(&g_toastLock);
    if (t.srv) { t.srv->Release(); t.srv = nullptr; }
    if (t.tex) { t.tex->Release(); t.tex = nullptr; }
    int fontH = std::max(12, (int)bbH / 38), pad = 0, strip = 0, w = 0, h = 0;
    int avail = (int)bbW - 2 * std::max(12, (int)bbH / 36);
    HDC dc = CreateCompatibleDC(nullptr);
    HFONT font = nullptr; HGDIOBJ oldFont = nullptr;
    for (int attempt = 0; attempt < 3; ++attempt) {           // shrink the font until the message fits the picture
        if (font) { SelectObject(dc, oldFont); DeleteObject(font); }
        pad = fontH / 2; strip = std::max(3, fontH / 5);
        font = CreateFontW(-fontH, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
        oldFont = SelectObject(dc, font);
        RECT m{0, 0, 8000, 1000};
        DrawTextW(dc, text.c_str(), -1, &m, DT_CALCRECT | DT_NOPREFIX);
        w = m.right + 2 * pad + strip; h = m.bottom + pad;
        if (w <= avail || fontH <= 9) break;
        fontH = std::max(9, fontH * avail / w);
    }
    BITMAPINFO bi{}; bi.bmiHeader.biSize = sizeof(bi.bmiHeader); bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    bool ok = false;
    if (bmp && bits) {
        HGDIOBJ oldBmp = SelectObject(dc, bmp);
        memset(bits, 0, (size_t)w * h * 4);
        SetBkMode(dc, TRANSPARENT); SetTextColor(dc, RGB(255, 255, 255));
        RECT tr{strip + pad, pad / 2, w, h};
        DrawTextW(dc, text.c_str(), -1, &tr, DT_NOPREFIX);
        GdiFlush();
        std::vector<uint8_t> rgba((size_t)w * h * 4);
        const uint8_t* src = (const uint8_t*)bits;
        uint8_t ar = (accent >> 16) & 255, ag = (accent >> 8) & 255, ab = accent & 255;
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) {
            const uint8_t* p = src + ((size_t)y * w + x) * 4;
            uint8_t* o = &rgba[((size_t)y * w + x) * 4];
            if (x < strip) { o[0] = ar; o[1] = ag; o[2] = ab; o[3] = 230; continue; }
            float c = std::max(p[0], std::max(p[1], p[2])) / 255.0f;        // text coverage
            float a = c + 0.62f * (1 - c);                                   // over a dark panel
            uint8_t v = (uint8_t)(255 * c / a + 0.5f);
            o[0] = o[1] = o[2] = v; o[3] = (uint8_t)(a * 255 + 0.5f);
        }
        D3D11_TEXTURE2D_DESC td{(UINT)w, (UINT)h, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE, D3D11_BIND_SHADER_RESOURCE, 0, 0};
        D3D11_SUBRESOURCE_DATA sd{rgba.data(), (UINT)w * 4, 0};
        if (SUCCEEDED(g_fade.dev->CreateTexture2D(&td, &sd, &t.tex)) && SUCCEEDED(g_fade.dev->CreateShaderResourceView(t.tex, nullptr, &t.srv))) {
            t.texW = w; t.texH = h; ok = true;
        }
        SelectObject(dc, oldBmp);
    }
    if (bmp) DeleteObject(bmp);
    SelectObject(dc, oldFont); DeleteObject(font); DeleteDC(dc);
    return ok;
}
static void toastDraw(IDXGISwapChain* sc) {
    int64_t until = g_toastUntilUs.load(), now = nowUs();
    if (until <= now || g_fade.failed) return;
    if (!fadeInit(sc) || !toastInit()) return;
    Toast& t = g_toast; Fade& f = g_fade;
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) || !bb) return;
    D3D11_TEXTURE2D_DESC d; bb->GetDesc(&d);
    int gen = g_toastGen.load();
    if (gen != t.gen || d.Height != t.forH || d.Width != t.forW) {
        t.gen = gen; t.forH = d.Height; t.forW = d.Width;
        if (!toastBuild(d.Width, d.Height)) { bb->Release(); logf("TOAST could not be built"); return; }
        std::wstring txt;
        AcquireSRWLockShared(&g_toastLock); txt = g_toastText; ReleaseSRWLockShared(&g_toastLock);
        logf("TOAST shown (%dx%d on a %ux%u picture): %s", t.texW, t.texH, d.Width, d.Height, narrow(txt.c_str()).c_str());
    }
    ID3D11RenderTargetView* rtv = nullptr;
    if (t.srv && d.SampleDesc.Count == 1 && SUCCEEDED(f.dev->CreateRenderTargetView(bb, nullptr, &rtv))) {
        float left = (until - now) / 1000.0f;
        float alpha = std::min(1.0f, left / 400.0f);                       // fade out during the last 0.4 s
        float margin = (float)std::max(12u, d.Height / 36);
        float cbv[8] = {margin, margin, (float)t.texW, (float)t.texH, (float)d.Width, (float)d.Height, alpha, 0};
        ID3DDeviceContextState* prev = nullptr;
        f.ctx->SwapDeviceContextState(f.state, &prev);
        f.ctx->UpdateSubresource(t.cb, 0, nullptr, cbv, 0, 0);
        D3D11_VIEWPORT vp{0, 0, (float)d.Width, (float)d.Height, 0, 1};
        float bf[4] = {0, 0, 0, 0};
        f.ctx->OMSetRenderTargets(1, &rtv, nullptr);
        f.ctx->OMSetBlendState(t.blend, bf, 0xffffffff);
        f.ctx->RSSetState(f.rast);
        f.ctx->RSSetViewports(1, &vp);
        f.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        f.ctx->IASetInputLayout(nullptr);
        f.ctx->VSSetShader(t.vs, nullptr, 0);
        f.ctx->VSSetConstantBuffers(0, 1, &t.cb);
        f.ctx->PSSetShader(t.ps, nullptr, 0);
        f.ctx->PSSetConstantBuffers(0, 1, &t.cb);
        f.ctx->PSSetShaderResources(0, 1, &t.srv);
        t_ownDraw = true;
        f.ctx->Draw(4, 0);
        t_ownDraw = false;
        ID3D11ShaderResourceView* nullSrv = nullptr; ID3D11RenderTargetView* nullRtv = nullptr;
        f.ctx->PSSetShaderResources(0, 1, &nullSrv);
        f.ctx->OMSetRenderTargets(1, &nullRtv, nullptr);
        f.ctx->SwapDeviceContextState(prev, nullptr);
        if (prev) prev->Release();
        rtv->Release();
    }
    bb->Release();
}

// Test hook (PW_LAB_TEST_FADE_PROBE): read back pixel (8,8) of the back buffer and of the frozen picture.
static bool g_fadeProbe = false;
static uint32_t fadeProbePixel(ID3D11Texture2D* src) {
    Fade& f = g_fade;
    D3D11_TEXTURE2D_DESC d; src->GetDesc(&d);
    d.Width = 1; d.Height = 1; d.MipLevels = 1; d.ArraySize = 1; d.SampleDesc.Count = 1; d.SampleDesc.Quality = 0;
    d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    ID3D11Texture2D* st = nullptr; uint32_t px = 0xdeadbeef;
    if (FAILED(f.dev->CreateTexture2D(&d, nullptr, &st))) return px;
    D3D11_BOX box{8, 8, 0, 9, 9, 1};
    f.ctx->CopySubresourceRegion(st, 0, 0, 0, 0, src, 0, &box);
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(f.ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) { px = *(uint32_t*)m.pData; f.ctx->Unmap(st, 0); }
    st->Release();
    return px;
}
static void fadeProbe(IDXGISwapChain* sc, float a, const char* when) {
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) || !bb) return;
    logf("FADE-PROBE %s a=%.2f backbuffer=%08x frozen=%08x", when, a, fadeProbePixel(bb), g_fade.last ? fadeProbePixel(g_fade.last) : 0);
    bb->Release();
}

// Called for every real Present. Returns true = do not show this frame.
static std::string g_settleGaps;            // present-to-present gaps while holding the picture (for tuning SettleMaxMs)
static bool presentHook(IDXGISwapChain* sc, UINT sync, UINT fl) {
    if (fl & DXGI_PRESENT_TEST) return false;
    {   // HUD capture: the frame recorded since the last Present is complete now
        int cs = g_capState.load();
        if (cs == 2) capEnd(sc);
        else if (cs == 1) capBegin();
    }
    if (g_lastSync.exchange((int)sync) != (int)sync) logf("PRESENT sync_interval=%u flags=%x", sync, fl);
    onFrame();
    int64_t now = nowUs();
    int64_t gap = g_fade.lastPresentUs ? now - g_fade.lastPresentUs : 0;
    g_fade.lastPresentUs = now;
    bool freeze = g_freezeInTurbo && !g_waitableSwapchain;
    bool turbo = g_speed.load() > 1;
    bool useFade = freeze && g_fadeMs > 0 && fadeInit(sc);
    Fade& f = g_fade;

    if (turbo && freeze && !coopActive()) {
        if (f.mode != 1) { f.mode = 1; f.modeSinceUs = now; g_fadeAbort = false; }
        g_fadeBusy = false;
        ++g_skipped;
        return true;
    }
    if (f.mode == 1) {                                     // fast-forward just ended
        f.mode = 2; f.modeSinceUs = now; f.smooth = 0; g_settleGaps.clear();
    }
    if ((f.mode == 2 || f.mode == 3) && coopActive()) fadeAbort("online co-op");
    if ((f.mode == 2 || f.mode == 3) && g_fadeAbort.exchange(false)) {
        logf("FADE %s: %s - showing the live game now", f.mode == 2 ? "hold skipped" : "crossfade cut short", g_fadeAbortWhy.load());
        f.mode = 0;
    }
    g_fadeBusy = (f.mode == 2 || f.mode == 3);
    if (f.mode == 2) {                                     // hold the picture until frames come at a steady pace
        f.smooth = (gap > 0 && gap < 70000) ? f.smooth + 1 : 0;      // 20 fps or better counts as running
        if (g_settleGaps.size() < 400) { char b[16]; snprintf(b, sizeof(b), "%d ", (int)(gap / 1000)); g_settleGaps += b; }
        int64_t held = now - f.modeSinceUs;
        if (f.smooth < 3 && held < (int64_t)g_settleMaxMs * 1000) { ++g_skipped; return true; }
        logf("FADE new zone steady after %.0f ms (%s); frame gaps ms: %s", held / 1000.0, f.smooth >= 3 ? "smooth" : "time limit", g_settleGaps.c_str());
        if (useFade && f.haveLast) { f.mode = 3; f.fadeStartUs = now; f.fadeFrames = 0; }
        else { f.mode = 0; g_fadeBusy = false; }
    }
    if (f.mode == 3) {
        // Progress counts shown frames, not the clock: right after a load the game draws at ~20 fps with hitches
        // of up to ~170 ms, and a clock-based blend then jumped in 2-3 big steps (looked like a cut).
        // Even steps per frame, as many as 30 fps would give in CrossfadeMs; at higher fps the clock is the limit.
        int steps = std::max(6, (g_fadeMs + 16) / 33);
        double tFrames = (f.fadeFrames + 1) / (double)(steps + 1);
        double tClock = (now - f.fadeStartUs) / 1000.0 / g_fadeMs;
        double t = std::max(std::min(tFrames, tClock), tClock / 3.0);   // never faster than CrossfadeMs, at most 3x longer
        if (t >= 1.0 || !useFade) {
            logf("FADE done: %d frames in %.0f ms", f.fadeFrames, (now - f.fadeStartUs) / 1000.0);
            f.mode = 0; g_fadeBusy = false;
        } else {
            float a = (float)(1.0 - t); a = a * a * (3 - 2 * a);   // smoothstep
            if (g_fadeProbe) fadeProbe(sc, a, "before");
            fadeDraw(sc, a);
            if (g_fadeProbe) fadeProbe(sc, a, "after ");
            ++f.fadeFrames;
            toastDraw(sc);
            ++g_shown;
            return false;                                  // shown; g_last keeps the old picture during the fade
        }
    }
    if (useFade) fadeCapture(sc);
    toastDraw(sc);                                         // after the copy: the message never ends up in a frozen picture
    ++g_shown;
    return false;
}

static HRESULT STDMETHODCALLTYPE hk_Present(IDXGISwapChain* sc, UINT sync, UINT fl) {
    if (presentHook(sc, sync, fl)) return S_OK;
    return o_Present(sc, sync, fl);
}
static HRESULT STDMETHODCALLTYPE hk_Present1(IDXGISwapChain1* sc, UINT sync, UINT fl, const DXGI_PRESENT_PARAMETERS* pp) {
    if (presentHook(sc, sync, fl)) return S_OK;
    return o_Present1(sc, sync, fl, pp);
}

static void hookSwapChain(IDXGISwapChain* sc) {
    if (!sc) return;
    void** vt = *(void***)sc;
    if (patchPtr(&vt[8], (void*)hk_Present, (void**)&o_Present)) logf("HOOK Present installed");
    IDXGISwapChain1* sc1 = nullptr;
    if (SUCCEEDED(sc->QueryInterface(__uuidof(IDXGISwapChain1), (void**)&sc1)) && sc1) {
        void** vt1 = *(void***)sc1;
        if (patchPtr(&vt1[22], (void*)hk_Present1, (void**)&o_Present1)) logf("HOOK Present1 installed");
        sc1->Release();
    }
}

static HRESULT STDMETHODCALLTYPE hk_CreateSwapChain(IDXGIFactory* f, IUnknown* dev, DXGI_SWAP_CHAIN_DESC* d, IDXGISwapChain** out) {
    HRESULT hr = o_CreateSwapChain(f, dev, d, out);
    if (d) {
        logf("SWAPCHAIN CreateSwapChain hr=%08lx %ux%u fmt=%d buffers=%u effect=%d windowed=%d flags=%x", hr, d->BufferDesc.Width,
             d->BufferDesc.Height, d->BufferDesc.Format, d->BufferCount, d->SwapEffect, d->Windowed, d->Flags);
        if (d->Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) { g_waitableSwapchain = true; logf("SWAPCHAIN is waitable: frozen picture disabled"); }
    }
    if (SUCCEEDED(hr) && out) hookSwapChain(*out);
    return hr;
}

static HRESULT STDMETHODCALLTYPE hk_CreateSwapChainForHwnd(IDXGIFactory2* f, IUnknown* dev, HWND w, const DXGI_SWAP_CHAIN_DESC1* d,
                                                           const DXGI_SWAP_CHAIN_FULLSCREEN_DESC* fs, IDXGIOutput* o, IDXGISwapChain1** out) {
    HRESULT hr = o_CreateSwapChainForHwnd(f, dev, w, d, fs, o, out);
    if (d) {
        logf("SWAPCHAIN ForHwnd hr=%08lx %ux%u fmt=%d buffers=%u effect=%d flags=%x", hr, d->Width, d->Height, d->Format,
             d->BufferCount, d->SwapEffect, d->Flags);
        if (d->Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT) { g_waitableSwapchain = true; logf("SWAPCHAIN is waitable: frozen picture disabled"); }
    }
    if (SUCCEEDED(hr) && out) hookSwapChain(*out);
    return hr;
}

static void hookFactory(IUnknown* any) {
    if (!any) return;
    IDXGIFactory* f = nullptr;
    if (SUCCEEDED(any->QueryInterface(__uuidof(IDXGIFactory), (void**)&f)) && f) {
        void** vt = *(void***)f;
        if (patchPtr(&vt[10], (void*)hk_CreateSwapChain, (void**)&o_CreateSwapChain)) logf("HOOK CreateSwapChain installed");
        f->Release();
    }
    IDXGIFactory2* f2 = nullptr;
    if (SUCCEEDED(any->QueryInterface(__uuidof(IDXGIFactory2), (void**)&f2)) && f2) {
        void** vt = *(void***)f2;
        if (patchPtr(&vt[15], (void*)hk_CreateSwapChainForHwnd, (void**)&o_CreateSwapChainForHwnd)) logf("HOOK CreateSwapChainForHwnd installed");
        f2->Release();
    }
}

static HRESULT WINAPI hk_CreateDXGIFactory1(REFIID riid, void** out) {
    HRESULT hr = o_CreateDXGIFactory1(riid, out);
    logf("DXGI CreateDXGIFactory1 hr=%08lx", hr);
    if (SUCCEEDED(hr) && out && *out) hookFactory((IUnknown*)*out);
    return hr;
}

static HRESULT WINAPI hk_D3D11CreateDevice(IDXGIAdapter* ad, D3D_DRIVER_TYPE dt, HMODULE sw, UINT fl, const D3D_FEATURE_LEVEL* fls,
                                           UINT nfl, UINT sdk, ID3D11Device** dev, D3D_FEATURE_LEVEL* outFl, ID3D11DeviceContext** ctx) {
    HRESULT hr = o_D3D11CreateDevice(ad, dt, sw, fl, fls, nfl, sdk, dev, outFl, ctx);
    logf("D3D11CreateDevice hr=%08lx flags=%x level=%x", hr, fl, outFl ? *outFl : 0);
    if (SUCCEEDED(hr) && dev && *dev) {
        ID3D11DeviceContext* ic = nullptr; (*dev)->GetImmediateContext(&ic);
        hudHookDevice(*dev, ic);
        if (ic) ic->Release();
    }
    // Fallback: the swap chain may be created from the device's parent factory.
    if (SUCCEEDED(hr) && dev && *dev) {
        IDXGIDevice* dd = nullptr;
        if (SUCCEEDED((*dev)->QueryInterface(__uuidof(IDXGIDevice), (void**)&dd)) && dd) {
            IDXGIAdapter* a = nullptr;
            if (SUCCEEDED(dd->GetAdapter(&a)) && a) {
                IDXGIFactory* f = nullptr;
                if (SUCCEEDED(a->GetParent(__uuidof(IDXGIFactory), (void**)&f)) && f) { hookFactory(f); f->Release(); }
                a->Release();
            }
            dd->Release();
        }
    }
    return hr;
}

// ---------------------------------------------------------------------------
// IAT patching of the game exe
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Online co-op guard. The game plays online only through Steam: lobbies (ISteamMatchmaking009) and
// PSP-adhoc traffic over ISteamNetworkingMessages002 / ISteamNetworkingSockets012. Speeding up or freezing
// one side of a networked session could desync it, so while the game is in a lobby or exchanged any
// network message in the last CoopQuietSeconds, the mod does nothing at all.
// Vtable slots were read from this game's own steam_api64.dll flat-API thunks (mov rax,[rcx]; jmp [rax+slot*8]).
// ---------------------------------------------------------------------------
static std::atomic<int64_t> g_netLastUs{0};
static std::atomic<bool> g_inLobby{false};
static std::atomic<bool> g_userOnline{false};        // F6 pressed (player says: online now), cleared by F7
static std::atomic<uint64_t> g_netPolls{0};          // receive calls, including empty ones
static int64_t g_coopQuietUs = 60 * 1000000LL;
static std::atomic<uint64_t> g_netCalls[16];
static const char* kNetNames[16] = {"CreateLobby", "JoinLobby", "LeaveLobby", "SendMessageToUser", "ReceiveMessagesOnChannel>0",
                                    "AcceptSessionWithUser", "ConnectP2P", "CreateListenSocketP2P", "SendMessageToConnection",
                                    "SendMessages", "ReceiveMessagesOnConnection>0", "ReceiveMessagesOnPollGroup>0"};
static bool coopActive() {
    if (g_inLobby.load() || g_userOnline.load()) return true;
    int64_t t = g_netLastUs.load();
    return t && nowUs() - t < g_coopQuietUs;
}
static void netEvent(int id, bool traffic) {
    if (g_netCalls[id]++ == 0) logf("NET first %s call (%s)", kNetNames[id], traffic ? "co-op traffic: mod paused" : "logged only");
    if (traffic) g_netLastUs = nowUs();
}
typedef uint64_t(__fastcall* PFN_MM_CreateLobby)(void*, int, int);
typedef uint64_t(__fastcall* PFN_MM_JoinLobby)(void*, uint64_t);
typedef void(__fastcall* PFN_MM_LeaveLobby)(void*, uint64_t);
typedef int(__fastcall* PFN_NM_Send)(void*, const void*, const void*, uint32_t, int, int);
typedef int(__fastcall* PFN_NM_Recv)(void*, int, void**, int);
typedef bool(__fastcall* PFN_NM_Accept)(void*, const void*);
typedef uint32_t(__fastcall* PFN_NS_Connect)(void*, const void*, int, int, const void*);
typedef uint32_t(__fastcall* PFN_NS_Listen)(void*, int, int, const void*);
typedef int(__fastcall* PFN_NS_SendConn)(void*, uint32_t, const void*, uint32_t, int, int64_t*);
typedef void(__fastcall* PFN_NS_SendMsgs)(void*, int, void* const*, int64_t*);
typedef int(__fastcall* PFN_NS_Recv)(void*, uint32_t, void**, int);
static PFN_MM_CreateLobby o_mmCreate; static PFN_MM_JoinLobby o_mmJoin; static PFN_MM_LeaveLobby o_mmLeave;
static PFN_NM_Send o_nmSend; static PFN_NM_Recv o_nmRecv; static PFN_NM_Accept o_nmAccept;
static PFN_NS_Connect o_nsConnect; static PFN_NS_Listen o_nsListen; static PFN_NS_SendConn o_nsSendConn;
static PFN_NS_SendMsgs o_nsSendMsgs; static PFN_NS_Recv o_nsRecvConn, o_nsRecvPoll;
static uint64_t __fastcall hk_mmCreate(void* t, int type, int maxm) {
    g_inLobby = true; netEvent(0, true); logf("NET lobby create (type %d, %d players): co-op, mod paused", type, maxm);
    return o_mmCreate(t, type, maxm);
}
static uint64_t __fastcall hk_mmJoin(void* t, uint64_t id) {
    g_inLobby = true; netEvent(1, true); logf("NET lobby join: co-op, mod paused");
    return o_mmJoin(t, id);
}
static void __fastcall hk_mmLeave(void* t, uint64_t id) {
    netEvent(2, true); g_inLobby = false;
    logf("NET lobby left: the mod resumes after %lld s without network traffic", (long long)(g_coopQuietUs / 1000000));
    o_mmLeave(t, id);
}
static int __fastcall hk_nmSend(void* t, const void* who, const void* d, uint32_t n, int fl, int ch) { netEvent(3, true); return o_nmSend(t, who, d, n, fl, ch); }
static int __fastcall hk_nmRecv(void* t, int ch, void** m, int max) { ++g_netPolls; int r = o_nmRecv(t, ch, m, max); if (r > 0) netEvent(4, true); return r; }
static bool __fastcall hk_nmAccept(void* t, const void* who) { netEvent(5, true); return o_nmAccept(t, who); }
static uint32_t __fastcall hk_nsConnect(void* t, const void* who, int vp, int n, const void* o) { netEvent(6, true); return o_nsConnect(t, who, vp, n, o); }
static uint32_t __fastcall hk_nsListen(void* t, int vp, int n, const void* o) { netEvent(7, false); return o_nsListen(t, vp, n, o); }
static int __fastcall hk_nsSendConn(void* t, uint32_t c, const void* d, uint32_t n, int fl, int64_t* id) { netEvent(8, true); return o_nsSendConn(t, c, d, n, fl, id); }
static void __fastcall hk_nsSendMsgs(void* t, int n, void* const* m, int64_t* r) { netEvent(9, true); o_nsSendMsgs(t, n, m, r); }
static int __fastcall hk_nsRecvConn(void* t, uint32_t c, void** m, int max) { ++g_netPolls; int r = o_nsRecvConn(t, c, m, max); if (r > 0) netEvent(10, true); return r; }
static int __fastcall hk_nsRecvPoll(void* t, uint32_t g, void** m, int max) { ++g_netPolls; int r = o_nsRecvPoll(t, g, m, max); if (r > 0) netEvent(11, true); return r; }

// One log line with everything that might tell online play apart from single play.
static bool safeCopy(void* dst, const void* src, size_t n);
static void netSnapshot(const char* label) {
    char buf[600]; int n = 0;
    uint32_t st = 0; uint64_t stage = 0; uint32_t gmMode = 0;
    bool known = g_knownVersion;
    if (known) {
        safeCopy(&st, (void*)(g_exeBase + g_statusRva), 4);
        safeCopy(&stage, (void*)(g_exeBase + 0x10a6cd0), 8);
        safeCopy(&gmMode, (void*)(g_exeBase + 0x10a6cf0 + 0x70), 4);
    }
    int64_t last = g_netLastUs.load();
    n += snprintf(buf + n, sizeof(buf) - n, "%s: status=%08x stage=%016llx gm_mode=%u | coop=%d lobby=%d F6=%d last_packet=%s",
                  label, st, (unsigned long long)stage, gmMode, (int)coopActive(), (int)g_inLobby.load(), (int)g_userOnline.load(),
                  last ? "" : "never");
    if (last) n += snprintf(buf + n, sizeof(buf) - n, "%.1fs ago", (nowUs() - last) / 1e6);
    n += snprintf(buf + n, sizeof(buf) - n, " | receive polls=%llu", (unsigned long long)g_netPolls.load());
    for (int i = 0; i < 12 && n < (int)sizeof(buf) - 40; ++i)
        if (g_netCalls[i]) n += snprintf(buf + n, sizeof(buf) - n, " %s=%llu", kNetNames[i], (unsigned long long)g_netCalls[i].load());
    logf("NET-SNAPSHOT %s", buf);
}

static void hookVtSlot(void** vt, int slot, void* hook, void** orig, const char* name) {
    if (vt[slot] == hook) return;
    if (*orig && vt[slot] != *orig) { logf("NET %s: unexpected second implementation, not hooked", name); return; }
    if (patchPtr(&vt[slot], hook, orig)) logf("NET hooked %s", name);
}
// Called with every Steam interface the game (or we) obtained. Each class has one vtable, so patching it once
// catches every call, whichever object or thread the game uses.
static void netHookInterface(const char* ver, void* obj) {
    if (!obj || !ver) return;
    void** vt = *(void***)obj;
    if (!strcmp(ver, "SteamMatchMaking009")) {
        hookVtSlot(vt, 13, (void*)hk_mmCreate, (void**)&o_mmCreate, "Matchmaking.CreateLobby");
        hookVtSlot(vt, 14, (void*)hk_mmJoin, (void**)&o_mmJoin, "Matchmaking.JoinLobby");
        hookVtSlot(vt, 15, (void*)hk_mmLeave, (void**)&o_mmLeave, "Matchmaking.LeaveLobby");
    } else if (!strcmp(ver, "SteamNetworkingMessages002")) {
        hookVtSlot(vt, 0, (void*)hk_nmSend, (void**)&o_nmSend, "NetworkingMessages.SendMessageToUser");
        hookVtSlot(vt, 1, (void*)hk_nmRecv, (void**)&o_nmRecv, "NetworkingMessages.ReceiveMessagesOnChannel");
        hookVtSlot(vt, 2, (void*)hk_nmAccept, (void**)&o_nmAccept, "NetworkingMessages.AcceptSessionWithUser");
    } else if (!strcmp(ver, "SteamNetworkingSockets012")) {
        hookVtSlot(vt, 2, (void*)hk_nsListen, (void**)&o_nsListen, "NetworkingSockets.CreateListenSocketP2P");
        hookVtSlot(vt, 3, (void*)hk_nsConnect, (void**)&o_nsConnect, "NetworkingSockets.ConnectP2P");
        hookVtSlot(vt, 11, (void*)hk_nsSendConn, (void**)&o_nsSendConn, "NetworkingSockets.SendMessageToConnection");
        hookVtSlot(vt, 12, (void*)hk_nsSendMsgs, (void**)&o_nsSendMsgs, "NetworkingSockets.SendMessages");
        hookVtSlot(vt, 14, (void*)hk_nsRecvConn, (void**)&o_nsRecvConn, "NetworkingSockets.ReceiveMessagesOnConnection");
        hookVtSlot(vt, 27, (void*)hk_nsRecvPoll, (void**)&o_nsRecvPoll, "NetworkingSockets.ReceiveMessagesOnPollGroup");
    }
}
typedef void*(__cdecl* PFN_FindIface)(int, const char*);
static PFN_FindIface o_FindIface;
static std::atomic<int> g_netHooked{0};
static void* __cdecl hk_FindIface(int user, const char* ver) {
    void* r = o_FindIface(user, ver);
    if (r && ver && (!strcmp(ver, "SteamMatchMaking009") || !strcmp(ver, "SteamNetworkingMessages002") ||
                     !strcmp(ver, "SteamNetworkingSockets012"))) {
        static std::atomic<int> logged{0};
        if (logged++ < 20) logf("NET game asked Steam for %s", ver);
        netHookInterface(ver, r);
        ++g_netHooked;
    }
    return r;
}
// Fallback from the monitor thread: ask Steam for the same interfaces ourselves (same objects and vtables),
// in case the game fetched them before our IAT hook was in place.
static bool netHookDirect() {
    HMODULE sa = GetModuleHandleW(L"steam_api64.dll");
    if (!sa) return false;
    auto find = (PFN_FindIface)GetProcAddress(sa, "SteamInternal_FindOrCreateUserInterface");
    auto user = (int(__cdecl*)())GetProcAddress(sa, "SteamAPI_GetHSteamUser");
    if (!find || !user) return false;
    int u = user();
    if (!u) return false;                                 // Steam API not initialised yet
    const char* vers[3] = {"SteamMatchMaking009", "SteamNetworkingMessages002", "SteamNetworkingSockets012"};
    int got = 0;
    for (auto v : vers) { void* o = (o_FindIface ? o_FindIface : find)(u, v); if (o) { netHookInterface(v, o); ++got; } else logf("NET Steam has no %s", v); }
    logf("NET co-op guard active (%d of 3 Steam interfaces watched)", got);
    return true;
}

struct IatHook { const char* dll; const char* fn; void* hook; void** orig; void** slot; };
static IatHook g_hooks[] = {
    {"kernel32.dll", "CreateFileW", (void*)hk_CreateFileW, (void**)&o_CreateFileW, nullptr},
    {"kernel32.dll", "CreateFileA", (void*)hk_CreateFileA, (void**)&o_CreateFileA, nullptr},
    {"kernel32.dll", "ReadFile", (void*)hk_ReadFile, (void**)&o_ReadFile, nullptr},
    {"kernel32.dll", "WriteFile", (void*)hk_WriteFile, (void**)&o_WriteFile, nullptr},
    {"kernel32.dll", "CloseHandle", (void*)hk_CloseHandle, (void**)&o_CloseHandle, nullptr},
    {"kernel32.dll", "Sleep", (void*)hk_Sleep, (void**)&o_Sleep, nullptr},
    {"kernel32.dll", "WaitForSingleObject", (void*)hk_WaitForSingleObject, (void**)&o_WaitForSingleObject, nullptr},
    {"kernel32.dll", "WaitForSingleObjectEx", (void*)hk_WaitForSingleObjectEx, (void**)&o_WaitForSingleObjectEx, nullptr},
    {"kernel32.dll", "SetEvent", (void*)hk_SetEvent, (void**)&o_SetEvent, nullptr},
    {"kernel32.dll", "ResetEvent", (void*)hk_ResetEvent, (void**)&o_ResetEvent, nullptr},
    {"kernel32.dll", "ReleaseSemaphore", (void*)hk_ReleaseSemaphore, (void**)&o_ReleaseSemaphore, nullptr},
    {"kernel32.dll", "CreateEventA", (void*)hk_CreateEventA, (void**)&o_CreateEventA, nullptr},
    {"kernel32.dll", "CreateEventW", (void*)hk_CreateEventW, (void**)&o_CreateEventW, nullptr},
    {"kernel32.dll", "CreateSemaphoreA", (void*)hk_CreateSemaphoreA, (void**)&o_CreateSemaphoreA, nullptr},
    {"kernel32.dll", "CreateThread", (void*)hk_CreateThread, (void**)&o_CreateThread, nullptr},
    {"kernel32.dll", "LoadLibraryExA", (void*)hk_LoadLibraryExA, (void**)&o_LoadLibraryExA, nullptr},
    {"kernel32.dll", "LoadLibraryExW", (void*)hk_LoadLibraryExW, (void**)&o_LoadLibraryExW, nullptr},
    {"kernel32.dll", "GetProcAddress", (void*)hk_GetProcAddress, (void**)&o_GetProcAddress, nullptr},
    {"kernel32.dll", "QueryPerformanceCounter", (void*)hk_QueryPerformanceCounter, (void**)&o_QueryPerformanceCounter, nullptr},
    {"dxgi.dll", "CreateDXGIFactory1", (void*)hk_CreateDXGIFactory1, (void**)&o_CreateDXGIFactory1, nullptr},
    {"d3d11.dll", "D3D11CreateDevice", (void*)hk_D3D11CreateDevice, (void**)&o_D3D11CreateDevice, nullptr},
    {"steam_api64.dll", "SteamInternal_FindOrCreateUserInterface", (void*)hk_FindIface, (void**)&o_FindIface, nullptr},
};

static void findIatSlots() {
    auto base = (uint8_t*)g_exeBase;
    auto dos = (IMAGE_DOS_HEADER*)base;
    auto nt = (IMAGE_NT_HEADERS64*)(base + dos->e_lfanew);
    auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress) return;
    for (auto imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; ++imp) {
        const char* dll = (const char*)(base + imp->Name);
        if (!imp->OriginalFirstThunk) continue;
        auto names = (IMAGE_THUNK_DATA64*)(base + imp->OriginalFirstThunk);
        auto slots = (IMAGE_THUNK_DATA64*)(base + imp->FirstThunk);
        for (size_t i = 0; names[i].u1.AddressOfData; ++i) {
            if (IMAGE_SNAP_BY_ORDINAL64(names[i].u1.Ordinal)) continue;
            auto ibn = (IMAGE_IMPORT_BY_NAME*)(base + names[i].u1.AddressOfData);
            for (auto& h : g_hooks)
                if (!h.slot && _stricmp(dll, h.dll) == 0 && strcmp((const char*)ibn->Name, h.fn) == 0)
                    h.slot = (void**)&slots[i].u1.Function;
        }
    }
}

static int applyIatHooks(bool report) {
    int changed = 0;
    for (auto& h : g_hooks) {
        if (!h.slot) { if (report) logf("IAT %s!%s not imported", h.dll, h.fn); continue; }
        if (*h.slot == h.hook) continue;
        if (!*h.orig) *h.orig = *h.slot;
        DWORD old;
        if (VirtualProtect(h.slot, sizeof(void*), PAGE_READWRITE, &old)) {
            *h.slot = h.hook;
            VirtualProtect(h.slot, sizeof(void*), old, &old);
            ++changed;
            if (report) logf("IAT hooked %s!%s", h.dll, h.fn);
        }
    }
    return changed;
}

// ---------------------------------------------------------------------------
// Memory snapshot of the decrypted exe image (for offline analysis; stays on this PC)
// ---------------------------------------------------------------------------
static bool safeCopy(void* dst, const void* src, size_t n) {
    __try { memcpy(dst, src, n); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

static void dumpImage() {
    auto nt = (IMAGE_NT_HEADERS64*)(g_exeBase + ((IMAGE_DOS_HEADER*)g_exeBase)->e_lfanew);
    size_t size = nt->OptionalHeader.SizeOfImage;
    std::wstring dir = g_exeDir + L"\\pw_seamless\\dump";
    CreateDirectoryW(dir.c_str(), nullptr);
    wchar_t name[64];
    swprintf(name, 64, L"\\pw_image_%08lx.bin", nt->FileHeader.TimeDateStamp);
    std::wstring path = dir + name;
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        logf("DUMP already exists for this game version: %s", narrow(path.c_str()).c_str());
        return;
    }

    std::vector<uint8_t> img(size, 0);
    size_t copied = 0, skipped = 0;
    for (uintptr_t a = g_exeBase; a < g_exeBase + size;) {
        MEMORY_BASIC_INFORMATION mbi{};
        if (!VirtualQuery((void*)a, &mbi, sizeof(mbi))) break;
        uintptr_t end = std::min<uintptr_t>((uintptr_t)mbi.BaseAddress + mbi.RegionSize, g_exeBase + size);
        bool readable = mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
        if (readable && safeCopy(&img[a - g_exeBase], (void*)a, end - a)) copied += end - a;
        else skipped += end - a;
        a = end;
    }

    // Make the file layout equal to the memory layout so disassemblers open it directly.
    auto dnt = (IMAGE_NT_HEADERS64*)(img.data() + ((IMAGE_DOS_HEADER*)img.data())->e_lfanew);
    dnt->OptionalHeader.FileAlignment = dnt->OptionalHeader.SectionAlignment;
    dnt->OptionalHeader.ImageBase = g_exeBase;   // pointers in data are already relocated to this base
    auto sec = IMAGE_FIRST_SECTION(dnt);
    for (int i = 0; i < dnt->FileHeader.NumberOfSections; ++i) {
        DWORD va = sec[i].VirtualAddress;
        DWORD vs = std::max(sec[i].Misc.VirtualSize, sec[i].SizeOfRawData);
        sec[i].PointerToRawData = va;
        sec[i].SizeOfRawData = (DWORD)std::min<size_t>((vs + 0xfff) & ~0xfffu, size - va);
    }

    // Is the code really decrypted? Compare the start of .text with the file on disk.
    int differs = -1;
    auto msec = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
        if (memcmp(msec[i].Name, ".text", 5) != 0) continue;
        HANDLE f = CreateFileW(g_exePath.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            std::vector<uint8_t> disk(0x1000);
            DWORD got = 0;
            LARGE_INTEGER off; off.QuadPart = msec[i].PointerToRawData;
            if (SetFilePointerEx(f, off, nullptr, FILE_BEGIN) && ReadFile(f, disk.data(), 0x1000, &got, nullptr) && got == 0x1000)
                differs = memcmp(disk.data(), &img[msec[i].VirtualAddress], 0x1000) != 0;
            CloseHandle(f);
        }
    }

    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD w = 0;
    bool ok = f != INVALID_HANDLE_VALUE && WriteFile(f, img.data(), (DWORD)img.size(), &w, nullptr) && w == img.size();
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    logf("DUMP %s \"%s\" bytes=%zu copied=%zu unreadable=%zu text_differs_from_disk=%d (1 = decrypted code)", ok ? "written" : "FAILED",
         narrow(path.c_str()).c_str(), size, copied, skipped, differs);
}

// ---------------------------------------------------------------------------
// LAB: stage-loader actor (+cc0f0). Called once per logic frame by the actor dispatcher on the game main thread.
// [actor+7C] = state: 1 loading (calls the step loader), 2/3 finishing, 0 normal.
// ---------------------------------------------------------------------------
static const uint8_t kStagePrologue[12] = {0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0xFF, 0x81, 0x80, 0x00, 0x00, 0x00};
typedef void (*PFN_Actor)(uint8_t*);
static PFN_Actor g_stageTramp = nullptr;
static std::atomic<bool> g_stageHooked{false};
static std::atomic<uint8_t*> g_stageActor{nullptr};
struct ActorSeen { uint8_t* p; int lastState; };
static ActorSeen g_actors[8];      // main thread only
static int g_actorsN = 0;

// --- LAB: per-logic-frame watch of game globals (main thread only)
static uint32_t* g_wPrev = nullptr;
static uint32_t* g_wLastChg = nullptr;
static uint64_t g_wFrame = 0;
static int64_t g_wBudgetSec = 0; static int g_wBudget = 0, g_wDropped = 0;
static bool watchAlways(uintptr_t rva) {
    return rva == 0x10a6c50 || rva == 0x10a6c44 || rva == 0x10a6d60 || rva == 0x10a6d64 || rva == 0x10a6d6c ||
           rva == 0x10a6d70 || rva == 0x10a6d74 || rva == 0x10a6d88 || rva == 0x10a6cd0;
}
// Broad watch: whole .data, every logic frame. "Quiet" changes (value stable >= 30 logic frames before)
// go to a binary file: records of 4 x u32 {logic frame, rva, old, new}. Off while fast-forwarding.
static uint32_t* g_bPrev = nullptr;
static uint32_t* g_bLast = nullptr;
static bool g_bResync = true, g_bFailed = false;
static SRWLOCK g_bLock = SRWLOCK_INIT;
static std::vector<uint32_t> g_bBuf;
static uint64_t g_bDropped = 0;
static HANDLE g_bFile = INVALID_HANDLE_VALUE;

static void broadWatch() {
    if (g_bFailed) return;
    const size_t n = (g_broadEnd - g_broadBegin) / 4;
    const uint32_t* cur = (const uint32_t*)(g_exeBase + g_broadBegin);
    if (!g_bPrev) {
        g_bPrev = (uint32_t*)VirtualAlloc(nullptr, n * 4, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        g_bLast = (uint32_t*)VirtualAlloc(nullptr, n * 4, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!g_bPrev || !g_bLast || !safeCopy(g_bPrev, cur, n * 4)) {
            g_bFailed = true; logf("WATCH broad: cannot read +%llx..+%llx, disabled", (unsigned long long)g_broadBegin, (unsigned long long)g_broadEnd);
            return;
        }
        g_bResync = false;
        logf("WATCH broad started: +%llx..+%llx (%zu KB) -> %ls_watch.bin", (unsigned long long)g_broadBegin,
             (unsigned long long)g_broadEnd, n * 4 / 1024, g_logBase.c_str());
        return;
    }
    if (g_speed.load() > 1) { g_bResync = true; return; }
    if (g_bResync) { memcpy(g_bPrev, cur, n * 4); g_bResync = false; logf("WATCH broad resync L%llu", (unsigned long long)g_wFrame); return; }
    const uint32_t fr = (uint32_t)g_wFrame;
    uint32_t local[4 * 256]; int k = 0;
    auto flushLocal = [&]() {
        if (!k) return;
        AcquireSRWLockExclusive(&g_bLock);
        if (g_bBuf.size() < (64u << 20) / 4) g_bBuf.insert(g_bBuf.end(), local, local + k); else g_bDropped += k / 4;
        ReleaseSRWLockExclusive(&g_bLock);
        k = 0;
    };
    const size_t chunk = 1024;   // dwords (4 KB)
    for (size_t c = 0; c < n; c += chunk) {
        size_t m = std::min(chunk, n - c);
        if (memcmp(g_bPrev + c, cur + c, m * 4) == 0) continue;
        for (size_t i = c; i < c + m; ++i) {
            uint32_t v = cur[i];
            if (v == g_bPrev[i]) continue;
            if (fr - g_bLast[i] >= 30) {
                local[k++] = fr; local[k++] = (uint32_t)(g_broadBegin + i * 4); local[k++] = g_bPrev[i]; local[k++] = v;
                if (k == 4 * 256) flushLocal();
            }
            g_bLast[i] = fr; g_bPrev[i] = v;
        }
    }
    flushLocal();
}

static void broadFlush() {   // monitor thread
    std::vector<uint32_t> out;
    AcquireSRWLockExclusive(&g_bLock);
    out.swap(g_bBuf);
    ReleaseSRWLockExclusive(&g_bLock);
    if (out.empty()) return;
    if (g_bFile == INVALID_HANDLE_VALUE) {
        g_bFile = CreateFileW((g_logBase + L"_watch.bin").c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (g_bFile == INVALID_HANDLE_VALUE) return;
    }
    DWORD w = 0;
    WriteFile(g_bFile, out.data(), (DWORD)(out.size() * 4), &w, nullptr);
}

static void watchGlobals() {
    if (!g_watchOn || !g_knownVersion) return;
    struct BroadAtEnd { ~BroadAtEnd() { if (g_wPrev && g_broadOn) broadWatch(); } } broadAtEnd;
    const size_t n = (g_watchEnd - g_watchBegin) / 4;
    const uint32_t* cur = (const uint32_t*)(g_exeBase + g_watchBegin);
    ++g_wFrame;
    if (!g_wPrev) {
        g_wPrev = (uint32_t*)calloc(n, 4); g_wLastChg = (uint32_t*)calloc(n, 4);
        if (!g_wPrev || !g_wLastChg) { g_watchOn = false; return; }
        memcpy(g_wPrev, cur, n * 4);
        logf("WATCH started: +%llx..+%llx", (unsigned long long)g_watchBegin, (unsigned long long)g_watchEnd);
        return;
    }
    if (memcmp(g_wPrev, cur, n * 4) == 0) return;
    int64_t sec = nowUs() / 1000000;
    if (sec != g_wBudgetSec) {
        if (g_wDropped) logf("WATCH (%d changes not logged: too many in one second)", g_wDropped);
        g_wBudgetSec = sec; g_wBudget = 400; g_wDropped = 0;
    }
    for (size_t i = 0; i < n; ++i) {
        uint32_t v = cur[i];
        if (v == g_wPrev[i]) continue;
        uintptr_t rva = g_watchBegin + i * 4;
        uint32_t stable = (uint32_t)g_wFrame - g_wLastChg[i];
        bool always = watchAlways(rva);
        if (always || stable >= 30) {
            if (g_wBudget > 0 || always) {
                --g_wBudget;
                if (rva == 0x10a6c50)
                    logf("WATCH L%llu STATUS %08x -> %08x  set=%08x cleared=%08x", (unsigned long long)g_wFrame, g_wPrev[i], v,
                         v & ~g_wPrev[i], g_wPrev[i] & ~v);
                else
                    logf("WATCH L%llu +%llx %08x -> %08x (stable %u)", (unsigned long long)g_wFrame, (unsigned long long)rva,
                         g_wPrev[i], v, stable);
            } else ++g_wDropped;
        }
        g_wLastChg[i] = (uint32_t)g_wFrame;
        g_wPrev[i] = v;
    }
}

// --- LAB: automatic fast-forward of a zone transition, driven by the game's status word (main thread).
// Normal transition:  LOCK set + scripted walk target written (Snake walks out, always 196 logic frames)
//                     -> REQ|FADE set (fade out, stage load) -> LOCK briefly drops -> LOCK set again
//                     -> FADE cleared (new zone visible, Snake walks in) -> LOCK cleared = player has control.
// Small transition:   LOCK set + walk target -> SMALL pulse after ~135-150 frames -> LOCK cleared.
// Story scenes also set LOCK and may request a stage; they do not match the walk-out pattern and are left alone.
static uint64_t g_lf = 0;
static uint64_t g_stageDoneLf = 0;         // logic frame when the stage actor last finished a load (state 3 -> 0)
static uint32_t g_prevMove[4] = {};
static const uint32_t ST_EXPECTED = 0x08000000 | 0x1000 | 0x8000 | 0x100000 | 0x2000;
static const uint32_t ST_GAMEOVER = 0x80000000, ST_CONTINUE = 0x800000, ST_MISSIONEND = 0x4000;
static bool g_fastContinue = false;          // ini FastContinue: speed up the reload after GAME OVER -> Continue
static void autoEnd(const char* why, uint64_t startLf, bool clean = false) {
    if (!clean) fadeAbort(why);            // not a normal "control is back": no held picture, no crossfade
    g_autoActive = false;
    if (!g_manualOn) g_speed = 1;
    logf("AUTO end #%llu (%s) after %llu logic frames", (unsigned long long)g_autoNo.load(), why, (unsigned long long)(g_lf - startLf));
}
static void autoBegin(const char* why, uint32_t st) {
    g_autoActive = true; ++g_autoNo;
    g_speed = g_turboFactor;
    logf("AUTO start #%llu (%s), status=%08x", (unsigned long long)g_autoNo.load(), why, st);
}
static bool readMoveTarget(uint32_t out[4]) {
    for (int i = 0; i < 4; ++i)
        if (!safeCopy(&out[i], (void*)(g_exeBase + g_moveTargetRva + i * 8), 4)) return false;
    return true;
}
static void autoTransition() {
    static uint32_t prev = 0; static bool init = false;
    static uint64_t startLf = 0, lockLf = 0, reqLf = 0;
    static int phase = 0;                 // 0 idle, 1 walking out (fast), 2 fade/load/walk-in (fast)
    static bool walkOut = false;          // the current LOCK episode looks like a zone exit
    static uint32_t moveAtLock[4] = {};
    static bool armed = false, smallKind = false;
    static int freeFrames = 0;            // frames with neither LOCK nor FADE after the load finished
    static uint32_t lockRise = 0;         // bits that rose in the same frame as LOCK
    static bool gameOver = false;         // GAME OVER sequence seen (0x80000000), waiting for the Continue reload
    static uint64_t contLf = 0;           // frame when the Continue screen closed (0x800000 cleared)
    uint32_t st = 0;
    if (!safeCopy(&st, (void*)(g_exeBase + g_statusRva), 4)) return;
    if (!init) { init = true; prev = st; return; }
    static bool wasOff = false;
    if (!g_autoTransition) {               // turned off (ini or in-game key): stop at once, track nothing
        if (g_autoActive) autoEnd("fast transitions turned off", startLf);
        phase = 0; walkOut = false; armed = false; prev = st; wasOff = true;
        return;
    }
    if (wasOff) {                          // turned back on: start clean from the current state
        wasOff = false; prev = st; phase = 0; walkOut = false; armed = false;
        gameOver = (st & (ST_GAMEOVER | ST_CONTINUE)) != 0;
        return;
    }
    uint32_t rise = st & ~prev, fall = prev & ~st;
    prev = st;
    if (g_autoCancel.exchange(false) && g_autoActive) { autoEnd("cancelled with F8", startLf); phase = 0; return; }
    if (coopActive()) {                    // online co-op: never touch the game's speed
        if (g_autoActive) autoEnd("online co-op", startLf);
        phase = 0; walkOut = false;
        return;
    }
    if (g_fadeBusy && rise) {              // control was just returned: any new flag means the game is doing something
        logf("AUTO status bits %08x appeared while the picture is held/fading", rise);
        fadeAbort("the game raised new status flags");
    }
    if (!g_autoActive) phase = 0;

    if (phase == 0) {
        // GAME OVER -> Continue: 0x80000000 (death) ... 0x800000 cleared (choice made) -> REQ|FADE without LOCK
        if (rise & ST_GAMEOVER) { gameOver = true; logf("AUTO game over seen (status %08x)", st); }
        if (gameOver && (fall & ST_CONTINUE) && !(st & ST_GAMEOVER)) contLf = g_lf;
        if (gameOver && (rise & ST_REQ)) {
            bool ok = contLf && g_lf - contLf <= 10 && (st & ST_FADE) && !(st & (ST_LOCK | ST_MISSIONEND));
            gameOver = false;
            if (ok && g_fastContinue) {
                startLf = g_lf; reqLf = g_lf; phase = 2; armed = false; smallKind = false; freeFrames = 0; walkOut = false;
                autoBegin("reload after Continue", st);
                return;
            }
            logf("AUTO stage request after game over not accelerated (%llu frames after Continue, status %08x)",
                 (unsigned long long)(contLf ? g_lf - contLf : 0), st);
        }
        if (rise & ST_LOCK) {               // a new "player has no control" episode
            lockLf = g_lf; walkOut = false; lockRise = rise;
            // the walk target is written in the same frame as LOCK: compare with what it was before the lock
            memcpy(moveAtLock, g_prevMove, sizeof(moveAtLock));
        }
        if ((st & ST_LOCK) && !walkOut && g_lf - lockLf <= 3 && !(st & ST_FADE)) {
            uint32_t mv[4];
            // a real walk target has coordinates; {0,0,0,n} shows up when a new zone starts with a scripted scene
            // and a real one has at least two non-zero coordinates; {5,0,0,0} with status bit 0x100 is an in-zone scene
            int nz = 0;
            if (readMoveTarget(mv) && (memcmp(mv, moveAtLock, sizeof(mv)) != 0) && (nz = (mv[0] != 0) + (mv[1] != 0) + (mv[2] != 0)) >= 2 &&
                !(lockRise & ~ST_LOCK)) {
                walkOut = true;
                logf("AUTO walk-out detected %llu frames after the lock (target %08x %08x %08x %08x)",
                     (unsigned long long)(g_lf - lockLf), mv[0], mv[1], mv[2], mv[3]);
                if (g_skipWalkOut) { startLf = g_lf; phase = 1; autoBegin("Snake walks out of the zone", st); }
            }
        }
        if ((st & ST_LOCK) && (rise & (ST_REQ | ST_SMALL))) {
            uint64_t d = g_lf - lockLf;
            bool timingZone = (rise & ST_REQ) && (st & ST_FADE) && d >= 185 && d <= 210;
            bool timingSmall = (rise & ST_SMALL) && d >= 115 && d <= 175;
            bool fadeOk = !(rise & ST_REQ) || (st & ST_FADE);
            if ((walkOut && fadeOk) || timingZone || timingSmall) {
                startLf = g_lf; reqLf = g_lf; phase = 2; armed = false; smallKind = (rise & ST_SMALL) != 0; freeFrames = 0;
                autoBegin((rise & ST_REQ) ? "zone change requested" : "small load", st);
            } else {
                logf("AUTO ignored a %s %llu frames after the lock (not a zone exit: story scene?)",
                     (rise & ST_REQ) ? "stage request" : "small load", (unsigned long long)d);
            }
        }
    } else if (phase == 1) {
        if ((rise & ST_REQ) && !(st & ST_FADE)) {
            // zone changes always fade out; a stage request without the fade leads into a story scene
            autoEnd("stage request without fade-out: a scene follows, playing it normally", startLf); phase = 0; walkOut = false;
        } else if (rise & (ST_REQ | ST_SMALL)) {
            reqLf = g_lf; phase = 2; armed = false; smallKind = (rise & ST_SMALL) != 0; freeFrames = 0;
            logf("AUTO #%llu: %s %llu frames after the walk-out began", (unsigned long long)g_autoNo.load(),
                 (rise & ST_REQ) ? "stage requested" : "small load", (unsigned long long)(g_lf - lockLf));
        } else if (g_lf - lockLf > 215 || (fall & ST_LOCK)) {
            autoEnd("walk-out did not lead to a transition", startLf); phase = 0; walkOut = false;
        } else if (rise & ~ST_EXPECTED) {
            logf("AUTO status bits %08x appeared during the walk-out", rise & ~ST_EXPECTED);
            autoEnd("something other than a transition started", startLf); phase = 0; walkOut = false;
        }
    } else {
        // zone change: wait until the stage loader has finished (some zones load in two steps), then the fade-in;
        // small transition: until the small load pulse is over
        bool loaded = smallKind || !g_stageHooked ? true : (g_stageDoneLf > reqLf);
        if (!armed && loaded && g_lf - reqLf >= 10 && !(st & (ST_FADE | ST_SMALL))) armed = true;
        freeFrames = (armed && !(st & (ST_LOCK | ST_FADE))) ? freeFrames + 1 : 0;
        if (armed && (fall & ST_LOCK)) { autoEnd("player control is back", startLf, true); phase = 0; walkOut = false; }
        else if (freeFrames >= 20) { autoEnd("loaded and no lock: control is back", startLf, true); phase = 0; walkOut = false; }
        else if (rise & ~ST_EXPECTED) {
            logf("AUTO status bits %08x appeared after the load (scene, radio call?)", rise & ~ST_EXPECTED);
            autoEnd("something other than the walk-in started", startLf); phase = 0; walkOut = false;
        }
        else if (g_lf - reqLf > 900) { autoEnd("safety limit: 15 s of game time after the request", startLf); phase = 0; walkOut = false; }
    }
}

static void perLogicFrame() {
    ++g_lf;
    if (g_knownVersion) {
        autoTransition();
        uint32_t mv[4];
        if (readMoveTarget(mv)) memcpy(g_prevMove, mv, sizeof(mv));
    }
    watchGlobals();
}

static void hk_StageActor(uint8_t* a) {
    int before = *(int*)(a + 0x7C);
    ActorSeen* seen = nullptr;
    for (int i = 0; i < g_actorsN; ++i) if (g_actors[i].p == a) { seen = &g_actors[i]; break; }
    if (!seen && g_actorsN < 8) {
        seen = &g_actors[g_actorsN++];
        seen->p = a; seen->lastState = before;
        logf("STAGE actor object %p, state %d", a, before);
    }
    g_stageActor = a;
    if (seen && before != seen->lastState) {
        logf("STAGE %p state %d -> %d (set by someone else since the last frame)", a, seen->lastState, before);
        if (seen->lastState == 3 && before == 0) g_stageDoneLf = g_lf;
    }
    g_stageTramp(a);
    int after = *(int*)(a + 0x7C);
    if (after != before) logf("STAGE %p state %d -> %d (by the actor itself)", a, before, after);
    if (before == 3 && after == 0) g_stageDoneLf = g_lf;
    if (seen) seen->lastState = after;
}

static bool installStageHook() {
    uint8_t* target = (uint8_t*)(g_exeBase + g_stageRva);
    uint8_t cur[12] = {};
    if (!safeCopy(cur, target, 12) || memcmp(cur, kStagePrologue, 12) != 0) {
        logf("STAGE hook NOT installed: code at +%llx is not what the mod expects (%02x %02x %02x %02x ...)",
             (unsigned long long)g_stageRva, cur[0], cur[1], cur[2], cur[3]);
        return false;
    }
    DWORD tid = g_mainTid.load();
    HANDLE th = tid ? OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tid) : nullptr;
    if (!th) { logf("STAGE hook NOT installed: game main thread unknown"); return false; }

    uint8_t* tr = (uint8_t*)VirtualAlloc(nullptr, 64, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tr) { CloseHandle(th); return false; }
    memcpy(tr, target, 12);                                         // the 3 original instructions
    tr[12] = 0x48; tr[13] = 0xB8; uint64_t back = (uint64_t)(target + 12); memcpy(tr + 14, &back, 8);   // mov rax, back
    tr[22] = 0xFF; tr[23] = 0xE0;                                   // jmp rax
    FlushInstructionCache(GetCurrentProcess(), tr, 24);
    g_stageTramp = (PFN_Actor)tr;

    uint8_t patch[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};   // mov rax, hook ; jmp rax
    uint64_t hk = (uint64_t)&hk_StageActor; memcpy(patch + 2, &hk, 8);
    bool ok = false;
    for (int attempt = 0; attempt < 50 && !ok; ++attempt) {
        if (SuspendThread(th) == (DWORD)-1) break;
        CONTEXT c{}; c.ContextFlags = CONTEXT_CONTROL;
        bool inside = !GetThreadContext(th, &c) || (c.Rip >= (DWORD64)target && c.Rip < (DWORD64)target + 12);
        if (!inside) {
            DWORD old;
            if (VirtualProtect(target, 12, PAGE_EXECUTE_READWRITE, &old)) {
                memcpy(target, patch, 12);
                VirtualProtect(target, 12, old, &old);
                FlushInstructionCache(GetCurrentProcess(), target, 12);
                ok = true;
            }
        }
        ResumeThread(th);
        if (!ok) Sleep(1);
    }
    CloseHandle(th);
    logf(ok ? "STAGE hook installed at +%llx" : "STAGE hook NOT installed at +%llx (could not patch safely)", (unsigned long long)g_stageRva);
    g_stageHooked = ok;
    return ok;
}

// Hardware write breakpoint (DR0) on the actor's state, in the game main thread: reveals who writes it.
static std::atomic<uintptr_t> g_trapAddr{0};

static void walkFromContext(const CONTEXT* in, char* out, size_t n) {
    CONTEXT c = *in;
    size_t used = 0; int shown = 0; out[0] = 0;
    for (int i = 0; i < 24 && shown < 8; ++i) {
        DWORD64 rip = c.Rip;
        if (!rip) break;
        if (rip >= g_exeBase && rip < g_exeEnd) {
            int w = snprintf(out + used, n - used, "%s+%llx", shown ? "<" : "", (unsigned long long)(rip - g_exeBase));
            if (w < 0 || (size_t)w >= n - used) break;
            used += w; ++shown;
        }
        DWORD64 imgBase = 0;
        PRUNTIME_FUNCTION fe = RtlLookupFunctionEntry(c.Rip, &imgBase, nullptr);
        if (!fe) {
            DWORD64 ret = 0;
            if (!safeCopy(&ret, (void*)c.Rsp, 8)) break;
            c.Rip = ret; c.Rsp += 8;
        } else {
            void* hd = nullptr; DWORD64 est = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, imgBase, c.Rip, fe, &c, &hd, &est, nullptr);
        }
    }
    if (!shown) snprintf(out, n, "-");
}

static LONG CALLBACK trapHandler(EXCEPTION_POINTERS* ep) {
    if (ep->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP) return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* c = ep->ContextRecord;
    if (!(c->Dr6 & 1)) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t addr = g_trapAddr.load();
    uint32_t v = 0;
    if (addr) safeCopy(&v, (void*)addr, 4);
    c->Dr6 = 0;
    static uint32_t last = 0; static bool haveLast = false;
    static int64_t secStart = 0; static int secHits = 0, logged = 0;
    int64_t now = nowUs();
    if (now - secStart > 1000000) { secStart = now; secHits = 0; }
    if (++secHits > 20000) {                              // written far too often: switch the trap off
        c->Dr7 &= ~1ull;
        logf("WRITE-TRAP disabled: more than 20000 writes per second");
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (addr == g_exeBase + g_statusRva) {
        uint32_t was = haveLast ? last : v; haveLast = true; last = v;
        uint32_t changed = was ^ v;
        if ((changed & (ST_LOCK | ST_REQ | ST_SMALL)) && logged < 3000) {
            ++logged;
            char stk[256]; walkFromContext(c, stk, sizeof(stk));
            logf("WRITE-TRAP L%llu STATUS %08x -> %08x (%s%s) by %s", (unsigned long long)g_lf, was, v,
                 (changed & ST_LOCK) ? ((v & ST_LOCK) ? "LOCK on " : "LOCK off ") : "",
                 (changed & (ST_REQ | ST_SMALL)) ? "req/small" : "", stk);
        }
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (logged++ < 300) {
        char stk[256]; walkFromContext(c, stk, sizeof(stk));
        logf("WRITE-TRAP stage state := %d, written by %s", (int)v, stk);
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

static bool armTrap(DWORD tid, uintptr_t addr) {
    static PVOID veh = nullptr;
    if (!veh) veh = AddVectoredExceptionHandler(1, trapHandler);
    HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_SET_CONTEXT, FALSE, tid);
    if (!th) return false;
    bool ok = false;
    g_trapAddr = addr;
    if (SuspendThread(th) != (DWORD)-1) {
        CONTEXT c{}; c.ContextFlags = CONTEXT_DEBUG_REGISTERS;
        if (GetThreadContext(th, &c)) {
            c.Dr0 = addr;
            c.Dr7 = (c.Dr7 & ~(0x3ull | 0xF0000ull)) | 1ull | (1ull << 16) | (3ull << 18);   // L0, write, 4 bytes
            ok = SetThreadContext(th, &c) != 0;
        }
        ResumeThread(th);
    }
    CloseHandle(th);
    return ok;
}

// ---------------------------------------------------------------------------
// Monitor thread: log flushing, LOAD summaries, per-second stats, hotkeys
// ---------------------------------------------------------------------------
static std::atomic<bool> g_stop{false};
static HANDLE g_monitor = nullptr;

static void endLoad() {
    LoadStart s;
    AcquireSRWLockShared(&g_loadLock);
    s = g_ls;
    ReleaseSRWLockShared(&g_loadLock);
    int64_t end = g_lastIoUs.load();
    uint64_t endFrame = g_lastIoFrame.load();
    double dur = (end - s.t) / 1000.0;
    uint64_t frames = endFrame - s.frames;
    uint64_t ioFrames = g_ioFrames.load() - s.ioFrames;
    uint64_t opens = g_totOpens.load() - s.opens;

    std::string files;
    std::vector<std::pair<uint64_t, std::string>> fl;
    AcquireSRWLockExclusive(&g_fileLock);
    for (auto& kv : g_loadFiles) fl.push_back({kv.second, kv.first});
    g_loadFiles.clear();
    ReleaseSRWLockExclusive(&g_fileLock);
    std::sort(fl.begin(), fl.end(), [](auto& a, auto& b) { return a.first > b.first; });
    for (size_t i = 0; i < fl.size() && i < 8; ++i) {
        char t[64]; snprintf(t, sizeof(t), " %.2fMB; ", fl[i].first / 1048576.0);
        files += fl[i].second + t;
    }
    logf("==== LOAD #%d END: duration=%.0fms frames=%llu frames_with_file_ops=%llu opens=%llu reads=%llu data=%.2fMB "
         "pure_io=%.0fms avg_ms_per_open=%.1f max_frame_gap=%.0fms ====",
         g_loadNo.load(), dur, (unsigned long long)frames, (unsigned long long)ioFrames, (unsigned long long)opens,
         (unsigned long long)(g_totReads.load() - s.reads), (g_totBytes.load() - s.bytes) / 1048576.0,
         (g_totIoUs.load() - s.ioUs) / 1000.0, opens ? dur / opens : 0.0, g_maxGapUs.load() / 1000.0);
    logf("     load #%d files: %s", g_loadNo.load(), files.empty() ? "-" : files.c_str());
}

static DWORD WINAPI monitorThread(LPVOID) {
    const int kTickMs = 50;
    int tick = 0, transition = 0;
    bool prevKey[3] = {false, false, false};
    const int keys[3] = {VK_F9, VK_F10, VK_F11};
    int64_t lastFps = nowUs(); uint64_t lastFpsFrames = 0;
    bool dumped = false;
    int dumpTick = 400;                                   // 20 s after start (code is decrypted long before)
    char env[32];
    if (GetEnvironmentVariableA("PW_SCOUT_DUMP_AFTER_MS", env, sizeof(env))) dumpTick = std::max(1, atoi(env) / kTickMs);
    int capAtMs = -1;                                     // test hook: PW_LAB_TEST_CAPTURE_MS
    if (GetEnvironmentVariableA("PW_LAB_TEST_CAPTURE_MS", env, sizeof(env))) capAtMs = atoi(env);
    int markOnMs = -1, markOffMs = -1;                    // test hook: PW_LAB_TEST_ONLINE_MARK=f6Ms,f7Ms
    if (GetEnvironmentVariableA("PW_LAB_TEST_ONLINE_MARK", env, sizeof(env))) sscanf_s(env, "%d,%d", &markOnMs, &markOffMs);
    int forceOnMs = -1, forceOffMs = -1;                  // test hook: PW_LAB_FORCE_TURBO=startMs,endMs
    if (GetEnvironmentVariableA("PW_LAB_FORCE_TURBO", env, sizeof(env))) sscanf_s(env, "%d,%d", &forceOnMs, &forceOffMs);
    bool warnedUnknown = false;
    bool turboToggled = false, turboKeyPrev = false;
    int turboNo = 0;
    int64_t turboStartUs = 0; uint64_t turboStartTicks = 0, turboStartFrames = 0;
    uint64_t lastTicks = 0, lastFrames = 0;
    DWORD lastStageReady = 0xffffffff; bool lastSubBusy = false;
    bool stageTried = false, statusTrapArmed = false;
    bool lastManual = false; int lastWant = 1;
    uintptr_t trapArmedFor = 0;
    int stageAfterTicks = 40;                             // 2 s after start
    if (GetEnvironmentVariableA("PW_LAB_TEST_STAGE_RVA", env, sizeof(env))) stageAfterTicks = 4;
    uint64_t lastShown = 0, lastSkipped = 0;

    while (!g_stop) {
        Sleep(kTickMs);
        ++tick;
        int64_t now = nowUs();

        // --- LOAD end
        if (g_loadActive && now - g_lastIoUs.load() > kLoadIdleUs) {
            g_loadActive = false;
            endLoad();
        }

        // --- hotkeys (only when our game window is in front)
        DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        bool focused = pid == GetCurrentProcessId();
        for (int k = 0; k < 3; ++k) {
            bool down = keys[k] != g_toggleKey && (GetAsyncKeyState(keys[k]) & 0x8000) != 0;   // old log marks; the toggle key wins
            if (down && !prevKey[k] && focused) {
                if (k == 0) {
                    ++transition; g_lastF9Us = now; g_transitionOpen = true;
                    logf("######## TRANSITION %d: F9 START (transition began) ########", transition);
                } else if (k == 1) {
                    logf("######## TRANSITION %d: F10 ANIMATION (Snake walking) +%.0fms after F9 ########", transition,
                         (now - g_lastF9Us.load()) / 1000.0);
                } else {
                    g_transitionOpen = false;
                    logf("######## TRANSITION %d: F11 CONTROL (player has control) +%.0fms after F9 ########", transition,
                         (now - g_lastF9Us.load()) / 1000.0);
                }
            }
            prevKey[k] = down;
        }


        // --- in-game on/off key for fast transitions; settings file changes; welcome message
        {
            static bool togglePrev = false, welcomed = false;
            static FILETIME iniTime{};
            static int toggleTestMs = -2;
            if (toggleTestMs == -2) { toggleTestMs = -1; if (GetEnvironmentVariableA("PW_LAB_TEST_TOGGLE_MS", env, sizeof(env))) toggleTestMs = atoi(env); }
            bool down = (GetAsyncKeyState(g_toggleKey) & 0x8000) != 0;
            bool testPress = toggleTestMs >= 0 && now / 1000 >= toggleTestMs && now / 1000 < toggleTestMs + 100;
            if (testPress) { down = true; }
            if (down && !togglePrev && (focused || testPress)) {
                bool on = !g_autoTransition.load();
                g_autoTransition = on;
                WritePrivateProfileStringW(L"lab", L"AutoTransition", on ? L"1" : L"0", g_iniPath.c_str());
                WIN32_FILE_ATTRIBUTE_DATA fa;
                if (GetFileAttributesExW(g_iniPath.c_str(), GetFileExInfoStandard, &fa)) iniTime = fa.ftLastWriteTime;
                logf("######## FAST TRANSITIONS %s (in-game key) ########", on ? "ON" : "OFF");
                if (on) { beep(900, 60); beep(1400, 90); } else { beep(1100, 60); beep(600, 110); }
                bool ru = uiRussian();
                std::wstring msg = ru ? (on ? L"Быстрые переходы: ВКЛ" : L"Быстрые переходы: ВЫКЛ")
                                      : (on ? L"Fast transitions: ON" : L"Fast transitions: OFF");
                if (!g_knownVersion) msg = ru ? L"Быстрые переходы недоступны: другая версия игры" : L"Fast transitions unavailable: different game version";
                else if (coopActive()) msg += ru ? L"  (в онлайн-коопе мод не работает)" : L"  (the mod is off in online co-op)";
                toastShow(msg, on ? 0x3cc85a : 0x9a9a9a, 2200);
            }
            togglePrev = down;
            if (tick % 10 == 0 && !g_iniPath.empty()) {          // the settings window saves into the ini
                WIN32_FILE_ATTRIBUTE_DATA fa;
                if (GetFileAttributesExW(g_iniPath.c_str(), GetFileExInfoStandard, &fa)) {
                    if (iniTime.dwLowDateTime == 0 && iniTime.dwHighDateTime == 0) iniTime = fa.ftLastWriteTime;
                    else if (CompareFileTime(&fa.ftLastWriteTime, &iniTime) != 0) {
                        iniTime = fa.ftLastWriteTime;
                        Sleep(30);                                 // let the writer finish
                        readLiveSettings(false);
                    }
                }
            }
            if (!welcomed && g_shown.load() > 240) {               // a few seconds after the first frames
                welcomed = true;
                wchar_t kn[32] = L"F9"; UINT sc = MapVirtualKeyW(g_toggleKey, MAPVK_VK_TO_VSC);
                if (sc && !GetKeyNameTextW((LONG)(sc << 16), kn, 32)) wcscpy_s(kn, L"?");
                std::wstring msg = uiRussian()
                    ? std::wstring(L"PW Seamless: быстрые переходы ") + (g_autoTransition ? L"ВКЛ" : L"ВЫКЛ") + L"  ·  " + kn + L" — переключить"
                    : std::wstring(L"PW Seamless: fast transitions ") + (g_autoTransition ? L"ON" : L"OFF") + L"  ·  " + kn + L" to switch";
                toastShow(msg, g_autoTransition ? 0x3cc85a : 0x9a9a9a, 4000);
            }
        }

        // --- LAB: when does the player push a direction (keyboard or gamepad left stick)?
        {
            static bool moving = false; static int64_t moveSince = 0;
            static DWORD(WINAPI * xget)(DWORD, void*) = nullptr; static bool xtried = false;
            if (!xtried) {
                xtried = true;
                HMODULE xm = LoadLibraryExW(L"xinput1_4.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
                if (xm) xget = (DWORD(WINAPI*)(DWORD, void*))GetProcAddress(xm, "XInputGetState");
            }
            bool mv = false;
            if (focused) {
                const int mk[8] = {'W', 'A', 'S', 'D', VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT};
                for (int k : mk) if (GetAsyncKeyState(k) & 0x8000) mv = true;
                if (xget) {
                    struct { DWORD pkt; WORD btn; BYTE lt, rt; SHORT lx, ly, rx, ry; } st{};
                    for (DWORD u = 0; u < 4 && !mv; ++u)
                        if (xget(u, &st) == 0 && (abs(st.lx) > 12000 || abs(st.ly) > 12000 || (st.btn & 0x000F))) mv = true;
                }
            }
            if (mv != moving) {
                moving = mv;
                if (mv) { moveSince = now; logf("INPUT move pressed (L%llu)", (unsigned long long)g_wFrame); }
                else logf("INPUT move released after %.1fs (L%llu)", (now - moveSince) / 1e6, (unsigned long long)g_wFrame);
            }
        }

        // --- LAB turbo: hold the turbo key (or automatically while files are loading, if enabled)
        bool keyDown = g_turboKey > 0 && (GetAsyncKeyState(g_turboKey) & 0x8000) != 0;
        if (!g_turboHold && keyDown && !turboKeyPrev && focused) {
            if (g_autoActive && !turboToggled) g_autoCancel = true;   // F8 during an automatic transition = stop it
            else turboToggled = !turboToggled;
        }
        turboKeyPrev = keyDown;
        if (turboToggled && g_speed.load() > 1 && now - turboStartUs > (int64_t)g_turboMaxSec * 1000000) {
            turboToggled = false;
            logf("TURBO auto-off: %d s limit reached (F8 was not pressed a second time)", g_turboMaxSec);
        }
        bool manual = g_turboHold ? (focused && keyDown) : turboToggled;
        if (forceOnMs >= 0 && now / 1000 >= forceOnMs && now / 1000 < forceOffMs) manual = true;
        g_manualOn = manual;
        bool autoTr = g_autoActive.load();
        bool autoOn = (g_autoTurboOnLoad && g_loadActive) || autoTr;
        if ((manual || autoOn) && !g_knownVersion && !warnedUnknown) {
            warnedUnknown = true;
            logf("TURBO unavailable: this game version is not the one the mod was made for");
        }
        // --- online co-op guard
        {
            static bool netDirectDone = false; static bool lastCoop = false;
            static bool f6Prev = false, f7Prev = false, capPrev = false;
            bool capKey = g_captureKey > 0 && (GetAsyncKeyState(g_captureKey) & 0x8000) != 0;
            if (capAtMs >= 0 && now / 1000 >= capAtMs && now / 1000 < capAtMs + 100) { capKey = true; focused = true; }
            if (capKey && !capPrev && focused) {
                int z = 0;
                if (g_capState.compare_exchange_strong(z, 1)) { logf("######## HUD CAPTURE requested (F5) ########"); beep(2000, 40); }
            }
            capPrev = capKey;
            bool f6 = (GetAsyncKeyState(VK_F6) & 0x8000) != 0, f7 = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
            if (markOnMs >= 0 && now / 1000 >= markOnMs && now / 1000 < markOnMs + 100) { f6 = true; focused = true; }
            if (markOffMs >= 0 && now / 1000 >= markOffMs && now / 1000 < markOffMs + 100) { f7 = true; focused = true; }
            if (f6 && !f6Prev && focused) {
                g_userOnline = true;
                logf("######## ONLINE START (F6): the player entered online play ########");
                netSnapshot("F6 online start");
                beep(1200, 80); beep(1600, 80);
            }
            if (f7 && !f7Prev && focused) {
                bool was = g_userOnline.exchange(false);
                logf("######## ONLINE END (F7): the player left online play%s ########", was ? "" : " (F6 was not pressed)");
                netSnapshot("F7 online end");
                beep(900, 80); beep(500, 120);
            }
            f6Prev = f6; f7Prev = f7;
            if (!netDirectDone && tick % 20 == 0 && tick >= 40) netDirectDone = netHookDirect();
            bool coop = coopActive();
            if (coop != lastCoop) {
                lastCoop = coop;
                if (coop) logf("COOP online co-op detected: fast-forward, frozen picture and crossfade are off");
                else logf("COOP no lobby, no F6 mark and no network traffic for %lld s: the mod works again", (long long)(g_coopQuietUs / 1000000));
                netSnapshot(coop ? "co-op began" : "co-op ended");
                if (coop && (turboToggled || g_autoActive)) beep(500, 150);
            }
            if (coop) { turboToggled = false; manual = false; autoOn = false; g_manualOn = false; }
        }
        int want = ((manual || autoOn) && g_knownVersion) ? g_turboFactor : 1;
        if (want != lastWant) {
            lastWant = want;
            if (want > 1) {
                turboStartUs = now; turboStartTicks = g_logicTicks.load(); turboStartFrames = g_frames.load();
                g_speed = want;
                lastManual = manual;
                if (manual) { ++turboNo; logf("######## TRANSITION %d START (F8) ########", turboNo); beep(1400, 90); }
                logf(">>>> TURBO ON x%d (%s) >>>>", want, manual ? "F8" : autoTr ? "auto: zone transition" : "auto: loading");
            } else {
                if (!g_autoActive || coopActive()) g_speed = 1;
                double sec = (now - turboStartUs) / 1e6;
                uint64_t lt = g_logicTicks.load() - turboStartTicks, fr = g_frames.load() - turboStartFrames;
                logf("<<<< TURBO OFF after %.2fs: logic frames=%llu (%.0f/s, normal is 60/s) presented frames=%llu ~ %.1fs of game time <<<<",
                     sec, (unsigned long long)lt, sec > 0 ? lt / sec : 0.0, (unsigned long long)fr, lt / 60.0);
                if (turboNo && lastManual) { logf("######## TRANSITION %d END ########", turboNo); beep(600, 120); }
            }
        }

        // --- LAB: loader flags (known build only)
        if (g_knownVersion) {
            DWORD sr = 0, sj = 0;
            if (safeCopy(&sr, (void*)(g_exeBase + g_flagStageReady), 4) && sr != lastStageReady) {
                if (lastStageReady != 0xffffffff) logf("FLAG stage_ready(+%llx) %lu -> %lu", (unsigned long long)g_flagStageReady, lastStageReady, sr);
                lastStageReady = sr;
            }
            if (safeCopy(&sj, (void*)(g_exeBase + g_flagSubJobs), 4)) {
                bool busy = (int)sj > 0;
                if (busy != lastSubBusy) { logf("FLAG loader_subjobs(+%llx) %s", (unsigned long long)g_flagSubJobs, busy ? "busy" : "idle"); lastSubBusy = busy; }
            }
        }

        // --- LAB: stage actor hook + write traps
        if (g_knownVersion && g_stageHookOn && !stageTried && g_mainTid.load() && tick >= stageAfterTicks) {
            stageTried = true;
            installStageHook();
        }
        if (g_knownVersion && g_statusTrapOn && !statusTrapArmed && g_mainTid.load() && tick >= stageAfterTicks) {
            statusTrapArmed = true;
            bool ok = armTrap(g_mainTid.load(), g_exeBase + g_statusRva);
            logf("TRAP %s on status word +%llx", ok ? "armed" : "FAILED to arm", (unsigned long long)g_statusRva);
        }
        if (g_stageHooked && g_stageTrapOn) {
            uint8_t* a = g_stageActor.load();
            if (a && (uintptr_t)(a + 0x7C) != trapArmedFor) {
                trapArmedFor = (uintptr_t)(a + 0x7C);
                bool ok = armTrap(g_mainTid.load(), trapArmedFor);
                logf("TRAP %s on stage state of actor %p", ok ? "armed" : "FAILED to arm", a);
            }
        }

        if (tick % 20 == 0) {                             // 1 s
            uint64_t lt = g_logicTicks.load(), fr = g_frames.load(), sh = g_shown.load(), sk = g_skipped.load();
            logf("RATE logic=%llu/s rendered=%llu/s shown=%llu/s hidden=%llu/s speed=x%d", (unsigned long long)(lt - lastTicks),
                 (unsigned long long)(fr - lastFrames), (unsigned long long)(sh - lastShown), (unsigned long long)(sk - lastSkipped),
                 g_speed.load());
            lastTicks = lt; lastFrames = fr; lastShown = sh; lastSkipped = sk;
        }
        broadFlush();
        if (tick % 20 == 0) dumpBlocks();                 // 1 s
        if (tick % 200 == 0) {                            // 10 s
            uint64_t fr = g_frames.load();
            if (fr) logf("FPS avg=%.1f over 10s (frames total %llu)", (fr - lastFpsFrames) * 1e6 / (double)(now - lastFps),
                         (unsigned long long)fr);
            lastFps = now; lastFpsFrames = fr;
        }
        if (tick <= 1200 && tick % 20 == 0) {             // first 60 s: re-check IAT (SteamStub may rewrite it)
            int n = applyIatHooks(false);
            if (n) logf("IAT re-hooked %d entries", n);
        }
        if (g_dumpImage && !dumped && tick >= dumpTick) { dumped = true; flushLog(); dumpImage(); }
        if (tick % 4 == 0) flushLog();                    // 200 ms
    }
    flushLog();
    return 0;
}

// ---------------------------------------------------------------------------
// Init
// ---------------------------------------------------------------------------
static void openLog() {
    std::wstring dir = g_exeDir + L"\\pw_seamless";
    CreateDirectoryW(dir.c_str(), nullptr);
    dir += L"\\logs";
    CreateDirectoryW(dir.c_str(), nullptr);
    SYSTEMTIME st; GetLocalTime(&st);
    wchar_t name[64];
    swprintf(name, 64, L"\\lab_%04u%02u%02u_%02u%02u%02u.log", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    g_logBase = dir + std::wstring(name).substr(0, wcslen(name) - 4);
    g_logFile = CreateFileW((dir + name).c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    // keep only the newest KeepLogs sessions (names sort by time; *_watch.bin files go with their log)
    std::wstring ini = g_exeDir + L"\\pw_seamless\\pw_seamless.ini";
    int keep = std::max(1, (int)GetPrivateProfileIntW(L"lab", L"KeepLogs", 15, ini.c_str()));
    std::vector<std::wstring> logs;
    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW((dir + L"\\lab_*.log").c_str(), &fd);
    if (fh != INVALID_HANDLE_VALUE) {
        do { logs.push_back(fd.cFileName); } while (FindNextFileW(fh, &fd));
        FindClose(fh);
    }
    std::sort(logs.begin(), logs.end());
    for (size_t i = 0; i + keep < logs.size(); ++i) {
        std::wstring base = dir + L"\\" + logs[i].substr(0, logs[i].size() - 4);
        DeleteFileW((base + L".log").c_str());
        DeleteFileW((base + L"_watch.bin").c_str());
    }
}


// Settings that may change while the game runs (the settings window writes the ini; the in-game key too).
static void readLiveSettings(bool first) {
    const wchar_t* ini = g_iniPath.c_str();
    bool at = GetPrivateProfileIntW(L"lab", L"AutoTransition", 1, ini) != 0;
    bool sw = GetPrivateProfileIntW(L"lab", L"SkipWalkOut", 1, ini) != 0;
    int fm = std::min(2000, std::max(0, (int)GetPrivateProfileIntW(L"lab", L"CrossfadeMs", 300, ini)));
    int tk = (int)GetPrivateProfileIntW(L"lab", L"ToggleKey", VK_F9, ini);
    if (tk < 1 || tk > 254) tk = VK_F9;
    bool sm = GetPrivateProfileIntW(L"lab", L"ShowMessages", 1, ini) != 0;
    bool hu = GetPrivateProfileIntW(L"lab", L"HudTweaks", 1, ini) != 0;
    int op = std::min(100, std::max(0, (int)GetPrivateProfileIntW(L"lab", L"HitCircleOpacity", 80, ini)));
    int ms = std::min(100, std::max(20, (int)GetPrivateProfileIntW(L"lab", L"HitMarkerScale", 50, ini)));
    int ds = std::min(100, std::max(50, (int)GetPrivateProfileIntW(L"lab", L"DamageNumberScale", 80, ini)));
    wchar_t lv[16]; GetPrivateProfileStringW(L"lab", L"Language", L"auto", lv, 16, ini);
    g_uiLang = parseLanguage(lv);
    bool changed = at != g_autoTransition.load() || sw != g_skipWalkOut || fm != g_fadeMs || tk != g_toggleKey || sm != g_showMsg ||
                   hu != g_hudOn || op != g_circleOpacity || ms != g_markerScale || ds != g_digitScale;
    g_autoTransition = at; g_skipWalkOut = sw; g_fadeMs = fm; g_toggleKey = tk; g_showMsg = sm;
    g_hudOn = hu; g_circleOpacity = op; g_markerScale = ms; g_digitScale = ds;
    if (changed && !first)
        logf("SETTINGS changed: AutoTransition=%d SkipWalkOut=%d CrossfadeMs=%d ToggleKey=0x%x ShowMessages=%d HudTweaks=%d "
             "HitCircleOpacity=%d HitMarkerScale=%d DamageNumberScale=%d (hit markers change at the next zone load)",
             (int)at, (int)sw, fm, tk, (int)sm, (int)hu, op, ms, ds);
}
static void loadConfig(DWORD peTimestamp) {
    std::wstring ini = g_exeDir + L"\\pw_seamless\\pw_seamless.ini";
    g_iniPath = ini;
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        const char* def =
            "; PW Seamless settings. The \"PW Seamless\" settings window edits this file; the game picks up changes by itself.\r\n"
            "[lab]\r\n"
            "; 1 = fast zone transitions; the in-game key below turns them on and off\r\n"
            "AutoTransition=1\r\n"
            "; virtual-key code of the in-game on/off key for fast transitions, 120 = F9\r\n"
            "ToggleKey=120\r\n"
            "; 1 = show a short message in the game when fast transitions are turned on or off\r\n"
            "ShowMessages=1\r\n"
            "; language of the settings window and in-game messages: auto (as Windows), ru or en\r\n"
            "Language=auto\r\n"
            "; 1 = change hit markers and damage numbers (values below)\r\n"
            "HudTweaks=1\r\n"
            "; developer: how many times faster the game logic runs during fast-forward (2..32)\r\n"
            "TurboFactor=8\r\n"
            "; developer: manual fast-forward key (virtual-key code, 119 = F8; 0 = off)\r\n"
            "TurboKey=0\r\n"
            "; 0 = press once to turn on, press again to turn off; 1 = turbo only while the key is held\r\n"
            "TurboHold=0\r\n"
            "; toggle mode: turbo turns itself off after this many seconds\r\n"
            "TurboMaxSeconds=20\r\n"
            "; 1 = turbo also turns on by itself while files are loading\r\n"
            "AutoTurboOnLoad=0\r\n"
            "; 1 = detailed thread-sync logging around loads (big logs)\r\n"
            "LogSync=0\r\n"
            "; 1 = while fast-forwarding, keep the last picture on screen instead of the sped-up game\r\n"
            "TurboFreezeFrame=1\r\n"
            "; crossfade from the frozen picture into the new zone, milliseconds (0 = cut)\r\n"
            "CrossfadeMs=300\r\n"
            "; online co-op: the mod is off while in a Steam lobby and this many seconds after the last network packet\r\n"
            "CoopQuietSeconds=60\r\n"
            "; 1 = after GAME OVER -> Continue, fast-forward the reload up to the moment Snake can move (off: player's choice)\r\n"
            "FastContinue=0\r\n"
            "; developer: this key saves one frame with all its draw calls and textures to pw_seamless\\capture (116 = F5; 0 = off)\r\n"
            "CaptureKey=0\r\n"
            "; hit circles (red/blue) when you hit someone: 0 = invisible, 100 = as in the game (applies at the next zone load)\r\n"
            "HitCircleOpacity=80\r\n"
            "; size of the hit markers in percent, 20..100 (100 = as in the game; applies at the next zone load)\r\n"
            "HitMarkerScale=50\r\n"
            "; size of the damage numbers in percent, 50..100 (100 = as in the game; applies at the next zone load)\r\n"
            "DamageNumberScale=80\r\n"
            "; keep the frozen picture at most this long while the new zone starts rendering smoothly\r\n"
            "SettleMaxMs=600\r\n"
            "; 1 = observe the stage loader (patches 12 bytes of game code in memory, after checking them)\r\n"
            "StageHook=1\r\n"
            "; debug log: 1 = log changes of game globals every logic frame (big logs)\r\n"
            "WatchGlobals=0\r\n"

            "; 1 = also fast-forward Snake walking out of the zone before the load\r\n"
            "SkipWalkOut=1\r\n"
            "; debug log: 1 = log which game code locks/unlocks player control (hardware write breakpoint)\r\n"
            "StatusTrap=0\r\n"
            "; 1 = record every change of the game's data to logs\\*_watch.bin (heavy, lowers FPS)\r\n"
            "BroadWatch=0\r\n"
            "; developer: 1 = save a copy of the game's code from memory to pw_seamless\\dump once (for research; stays on this PC)\r\n"
            "DumpGameImage=0\r\n"
            "; how many log files to keep in pw_seamless\\logs (older ones are deleted)\r\n"
            "KeepLogs=15\r\n";
        HANDLE f = CreateFileW(ini.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (f != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(f, def, (DWORD)strlen(def), &w, nullptr); CloseHandle(f); }
    }
    g_turboFactor = std::min(32, std::max(2, (int)GetPrivateProfileIntW(L"lab", L"TurboFactor", 8, ini.c_str())));
    g_turboKey = (int)GetPrivateProfileIntW(L"lab", L"TurboKey", 0, ini.c_str());
    g_turboHold = GetPrivateProfileIntW(L"lab", L"TurboHold", 0, ini.c_str()) != 0;
    g_turboMaxSec = std::min(120, std::max(3, (int)GetPrivateProfileIntW(L"lab", L"TurboMaxSeconds", 20, ini.c_str())));
    g_autoTurboOnLoad = GetPrivateProfileIntW(L"lab", L"AutoTurboOnLoad", 0, ini.c_str()) != 0;
    g_logSync = GetPrivateProfileIntW(L"lab", L"LogSync", 0, ini.c_str()) != 0;
    // keys added in lab-0.5: write them into an older ini so they are visible
    const wchar_t* newKeys[19][2] = {{L"ToggleKey", L"120"}, {L"ShowMessages", L"1"}, {L"HudTweaks", L"1"}, {L"HitCircleOpacity", L"80"}, {L"HitMarkerScale", L"50"}, {L"DamageNumberScale", L"80"}, {L"CaptureKey", L"0"}, {L"FastContinue", L"0"}, {L"CoopQuietSeconds", L"60"}, {L"TurboFreezeFrame", L"1"}, {L"StageHook", L"1"}, {L"WatchGlobals", L"0"},
                                    {L"AutoTransition", L"1"}, {L"StatusTrap", L"0"}, {L"BroadWatch", L"0"},
                                    {L"SkipWalkOut", L"1"}, {L"CrossfadeMs", L"300"}, {L"SettleMaxMs", L"600"}, {L"Language", L"auto"}};
    for (auto& k : newKeys) {
        wchar_t buf[16];
        if (GetPrivateProfileStringW(L"lab", k[0], L"<none>", buf, 16, ini.c_str()) && wcscmp(buf, L"<none>") == 0)
            WritePrivateProfileStringW(L"lab", k[0], k[1], ini.c_str());
    }
    g_fastContinue = GetPrivateProfileIntW(L"lab", L"FastContinue", 0, ini.c_str()) != 0;
    g_captureKey = (int)GetPrivateProfileIntW(L"lab", L"CaptureKey", 0, ini.c_str());
    g_dumpImage = GetPrivateProfileIntW(L"lab", L"DumpGameImage", 0, ini.c_str()) != 0;
    g_coopQuietUs = 1000000LL * std::min(3600, std::max(10, (int)GetPrivateProfileIntW(L"lab", L"CoopQuietSeconds", 60, ini.c_str())));
    g_settleMaxMs = std::min(3000, std::max(0, (int)GetPrivateProfileIntW(L"lab", L"SettleMaxMs", 600, ini.c_str())));
    g_freezeInTurbo = GetPrivateProfileIntW(L"lab", L"TurboFreezeFrame", 1, ini.c_str()) != 0;
    g_stageHookOn = GetPrivateProfileIntW(L"lab", L"StageHook", 1, ini.c_str()) != 0;
    g_stageTrapOn = GetPrivateProfileIntW(L"lab", L"WriteTrap", 0, ini.c_str()) != 0;   // old StageWriteTrap key is ignored
    g_watchOn = GetPrivateProfileIntW(L"lab", L"WatchGlobals", 0, ini.c_str()) != 0;
    readLiveSettings(true);
    g_statusTrapOn = GetPrivateProfileIntW(L"lab", L"StatusTrap", 0, ini.c_str()) != 0;
    g_broadOn = GetPrivateProfileIntW(L"lab", L"BroadWatch", 0, ini.c_str()) != 0;

    g_knownVersion = peTimestamp == kKnownPeTimestamp;
    // Test hook (fake game): PW_LAB_TEST_RVAS=timerBegin,timerEnd,frameWaitRet,mainThreadStart (hex)
    char env[128];
    if (GetEnvironmentVariableA("PW_LAB_TEST_RVAS", env, sizeof(env))) {
        unsigned long long a = 0, b = 0, c = 0, d = 0;
        if (sscanf_s(env, "%llx,%llx,%llx,%llx", &a, &b, &c, &d) == 4) {
            g_timerFnBegin = a; g_timerFnEnd = b; g_frameWaitRet = c; g_mainThreadStart = d;
            g_flagStageReady = g_flagSubJobs = 0x1000;   // harmless readable header bytes
            g_knownVersion = true;
        }
    }
    if (GetEnvironmentVariableA("PW_LAB_TEST_STAGE_RVA", env, sizeof(env))) g_stageRva = strtoull(env, nullptr, 16);
    if (GetEnvironmentVariableA("PW_LAB_TEST_WATCH", env, sizeof(env))) sscanf_s(env, "%llx,%llx", (unsigned long long*)&g_watchBegin, (unsigned long long*)&g_watchEnd);
    if (GetEnvironmentVariableA("PW_LAB_TEST_FADE_PROBE", env, sizeof(env))) g_fadeProbe = true;
    if (GetEnvironmentVariableA("PW_LAB_TEST_COOP_QUIET_MS", env, sizeof(env))) g_coopQuietUs = 1000LL * atoi(env);
    if (GetEnvironmentVariableA("PW_LAB_TEST_STATUS", env, sizeof(env))) g_statusRva = strtoull(env, nullptr, 16);
    if (GetEnvironmentVariableA("PW_LAB_TEST_MOVE", env, sizeof(env))) g_moveTargetRva = strtoull(env, nullptr, 16);
    if (GetEnvironmentVariableA("PW_LAB_TEST_BROAD", env, sizeof(env))) sscanf_s(env, "%llx,%llx", (unsigned long long*)&g_broadBegin, (unsigned long long*)&g_broadEnd);
}

static void init() {
    QueryPerformanceFrequency(&g_qpf);
    QueryPerformanceCounter(&g_qpc0);
    g_gpaSeen = new std::unordered_set<std::string>();

    HMODULE exe = GetModuleHandleW(nullptr);
    g_exeBase = (uintptr_t)exe;
    auto nt = (IMAGE_NT_HEADERS64*)(g_exeBase + ((IMAGE_DOS_HEADER*)exe)->e_lfanew);
    g_exeEnd = g_exeBase + nt->OptionalHeader.SizeOfImage;

    wchar_t path[MAX_PATH]; GetModuleFileNameW(exe, path, MAX_PATH);
    g_exePath = path;
    g_exeDir = g_exePath.substr(0, g_exePath.find_last_of(L"\\/"));

    openLog();
    SYSTEMTIME st; GetLocalTime(&st);
    logf("PW Seamless %s  started %04u-%02u-%02u %02u:%02u:%02u", SCOUT_VERSION, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    logf("exe \"%s\" base=%p size=0x%lx pe_timestamp=0x%08lx", narrow(path).c_str(), (void*)g_exeBase,
         nt->OptionalHeader.SizeOfImage, nt->FileHeader.TimeDateStamp);
    loadConfig(nt->FileHeader.TimeDateStamp);
    if (g_turboKey > 0)
        logf("Developer fast-forward key 0x%x: %s = game logic x%d.", g_turboKey, g_turboHold ? "hold" : "press to toggle", g_turboFactor);
    logf("settings: TurboFactor=%d TurboKey=0x%x TurboHold=%d TurboMaxSeconds=%d AutoTurboOnLoad=%d LogSync=%d "
         "TurboFreezeFrame=%d CrossfadeMs=%d SettleMaxMs=%d CoopQuietSeconds=%lld StageHook=%d WriteTrap=%d WatchGlobals=%d AutoTransition=%d SkipWalkOut=%d StatusTrap=%d BroadWatch=%d known_game_version=%d",
         g_turboFactor, g_turboKey, (int)g_turboHold, g_turboMaxSec, (int)g_autoTurboOnLoad, (int)g_logSync,
         (int)g_freezeInTurbo, g_fadeMs, g_settleMaxMs, (long long)(g_coopQuietUs / 1000000), (int)g_stageHookOn, (int)g_stageTrapOn, (int)g_watchOn, (int)g_autoTransition.load(), (int)g_skipWalkOut,
         (int)g_statusTrapOn, (int)g_broadOn, (int)g_knownVersion);

    findIatSlots();
    applyIatHooks(true);
    g_monitor = CreateThread(nullptr, 0, monitorThread, nullptr, 0, nullptr);
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(inst);
        init();
    } else if (reason == DLL_PROCESS_DETACH) {
        g_stop = true;
        // At process exit other threads are already gone and may have died holding the lock:
        // never block here, or the game would hang on exit.
        if (TryAcquireSRWLockExclusive(&g_logLock)) {
            g_logBuf += "process exit\r\n";
            if (g_logFile != INVALID_HANDLE_VALUE && !g_logBuf.empty()) {
                DWORD w = 0;
                WriteFile(g_logFile, g_logBuf.data(), (DWORD)g_logBuf.size(), &w, nullptr);
            }
            g_logBuf.clear();
            ReleaseSRWLockExclusive(&g_logLock);
        }
        if (g_logFile != INVALID_HANDLE_VALUE) FlushFileBuffers(g_logFile);
    }
    return TRUE;
}
