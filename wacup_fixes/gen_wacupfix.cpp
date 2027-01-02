#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include "wacupfix_helpers.h"
#include "../sdk/Winamp/gen.h"
#include "../sdk/Winamp/ipc_pe.h"
#include "../sdk/Winamp/wa_ipc.h"
#include "../sdk/gen_ml/ml.h"

#include <windows.h>
#include <commctrl.h>

#include <atomic>
#include <climits>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN64
static_assert(sizeof(itemRecordW) == 0xF0, "itemRecordW must be 240 bytes on x64");
#else
static_assert(sizeof(itemRecordW) == 0x80, "itemRecordW must be 128 bytes on x86");
#endif

#ifndef GPPHDR_VER_WACUP
#define GPPHDR_VER_WACUP 0x12
#endif

#ifndef IPC_GETINIFILEW
#define IPC_GETINIFILEW 1334
#endif

#ifndef IPC_GETMLINIFILEW
#define IPC_GETMLINIFILEW 1336
#endif

namespace {

using namespace wacupfix;

#ifdef _WIN64
// Verified against WACUP x64 Winamp.dll (LoadSingleGenPlugin @ 0x1800D4220):
// Winamp.dll requires version == 0x12 (GPPHDR_VER_WACUP), initial description starting with
// "wacup(<dll_filename>)", and writes host/service pointers up to +0x78.
struct WacupGenPluginX64 {
    int version;              // +0x00: 0x12 (GPPHDR_VER_WACUP)
    unsigned int pad0;        // +0x04
    wchar_t* description;     // +0x08
    int (__cdecl *init)();    // +0x10
    void (__cdecl *config)(); // +0x18
    void (__cdecl *quit)();   // +0x20
    HWND hwndParent;          // +0x28 (filled by WACUP)
    HINSTANCE hDllInstance;   // +0x30 (filled by WACUP)
    void* wacup_reserved[25]; // +0x38..+0xFF (total 0x100 bytes)
};

static_assert(sizeof(WacupGenPluginX64) == 0x100, "WacupGenPluginX64 must be 256 bytes");
static_assert(offsetof(WacupGenPluginX64, description) == 0x08, "description offset");
static_assert(offsetof(WacupGenPluginX64, init) == 0x10, "init offset");
static_assert(offsetof(WacupGenPluginX64, config) == 0x18, "config offset");
static_assert(offsetof(WacupGenPluginX64, quit) == 0x20, "quit offset");
static_assert(offsetof(WacupGenPluginX64, hwndParent) == 0x28, "hwndParent offset");
static_assert(offsetof(WacupGenPluginX64, hDllInstance) == 0x30, "hDllInstance offset");
#endif

constexpr wchar_t kIniSection[] = L"wacup_bugfixes";
constexpr wchar_t kPluginDisplayDesc[] = L"WACUP Bug Fixes & Stability Patches v1.0";

constexpr UINT WM_APP_WF_ML_CHECK           = WM_APP + 0x5741;
constexpr UINT WM_APP_WF_TREE_EXPAND_UNLOCK = WM_APP + 0x5742;

constexpr UINT_PTR kTimerPollMl          = 0x574601u;
constexpr UINT_PTR kTimerHealUntitledPl  = 0x574602u;
constexpr UINT_PTR kTimerMlCheck         = 0x574603u;

constexpr UINT_PTR kWinampSubclassId     = 0x57465741u; // 'WFWA'
constexpr UINT_PTR kMlSubclassId         = 0x57464D4Cu; // 'WFML'

constexpr int kMlNavTreeCtrlId           = 1021;
constexpr int kMlCurrentViewCtrlId       = 1337;

struct FixSettings {
    bool fix_ml_tree_freeze = true;
    bool fix_playlist_titles = true;
    bool fix_ml_autoadd = true;
    bool debug_log = false;
};

HINSTANCE g_dll_hinst = nullptr;
std::atomic<HWND> g_hwnd_winamp{nullptr};
HWND g_hwnd_ml = nullptr;
std::wstring g_ini_path;
FixSettings g_settings;
std::atomic<bool> g_debug_log{false};

bool g_winamp_subclassed = false;
bool g_ml_subclassed = false;
bool g_ml_plugin_registered = false;
bool g_startup_snapshot_done = false;
bool g_in_ml_update = false;
int g_ml_poll_ticks = 0;
LRESULT g_ipc_lib_get_wnd = 0;

// Fix 1 state: ML Navigation Tree (SkinnedTreeCtrl) orphaned TVN_ITEMEXPANDINGW redraw lock
int g_tree_expand_pending_locks = 0;
int g_in_tvn_expanding = 0;
bool g_tree_unlock_posted = false;
bool g_synthesizing_tree_expanded = false;
HWND g_tree_expand_hwnd = nullptr;

// Fix 2 state: Stalled untitled Playlist Editor entries
int g_heal_last_missing = -1;
int g_heal_last_total = -1;
int g_heal_progress_ticks = 0;
int g_heal_attempts = 0;

// Fix 3 state: Media Library auto-add recovery & immediate UI view refresh
std::wstring g_last_playing_filew_norm;
ULONGLONG g_last_playing_filew_tick = 0;
std::wstring g_last_notify_played_norm;
ULONGLONG g_last_notify_played_tick = 0;
ULONGLONG g_last_ml_refresh_tick = 0;

std::wstring g_pending_play_norm;
std::wstring g_pending_play_raw_path;
int g_pending_play_missing_ticks = 0;
bool g_pending_play_fallback_added = false;
std::wstring g_fallback_needs_playcount_norm;
MlViewListSignature g_pre_play_lv_sig;

bool g_known_library_initialized = false;
std::unordered_set<uint64_t> g_known_library_hashes;
std::unordered_map<std::wstring, ULONGLONG> g_recently_removed_norms;

std::atomic<bool> g_ml_check_posted{false};
std::atomic<bool> g_ml_check_followups_requested{false};
int g_ml_check_ticks_remaining = 0;

// Session diagnostics counters shown in Configure dialog
std::atomic<uint32_t> g_stat_tree_unlocks{0};
std::atomic<uint32_t> g_stat_titles_healed{0};
std::atomic<uint32_t> g_stat_ml_refreshes{0};
std::atomic<uint32_t> g_stat_ml_recoveries{0};

wchar_t g_plugin_desc_live[128] = L"WACUP Bug Fixes & Stability Patches v1.0";
#ifdef _WIN64
wchar_t g_plugin_desc_init[160] = L"wacup(gen_wacupfix.dll) WACUP Bug Fixes & Stability Patches v1.0";
#endif

int __cdecl FixInit();
void __cdecl FixConfig();
void __cdecl FixQuit();

#ifdef _WIN64
WacupGenPluginX64 g_plugin = {
    GPPHDR_VER_WACUP,
    0u,
    g_plugin_desc_init,
    FixInit,
    FixConfig,
    FixQuit,
    nullptr,
    nullptr,
    {}
};
#else
winampGeneralPurposePlugin g_plugin = {
    GPPHDR_VER_U,
    reinterpret_cast<char*>(g_plugin_desc_live),
    FixInit,
    FixConfig,
    FixQuit,
    nullptr,
    nullptr
};
#endif

void FixLog(const wchar_t* fmt, ...) {
    wchar_t log_path[MAX_PATH] = {};
    DWORD env_len = GetEnvironmentVariableW(L"WACUP_FIX_LOG", log_path, MAX_PATH);
    if (env_len == 0 || env_len >= MAX_PATH) {
        if (!g_debug_log.load(std::memory_order_relaxed) || g_ini_path.empty()) {
            return;
        }
        std::wstring dir = g_ini_path;
        size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            dir.resize(slash);
        }
        std::wstring fallback = dir + L"\\wacup_bugfixes.log";
        if (fallback.size() >= MAX_PATH) return;
        wcscpy_s(log_path, fallback.c_str());
    }

    wchar_t msg[1024] = {};
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _countof(msg), _TRUNCATE, fmt, ap);
    va_end(ap);

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t line[1200] = {};
    _snwprintf_s(line, _countof(line), _TRUNCATE,
                 L"[%02u:%02u:%02u.%03u] %ls\r\n",
                 st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);

    int u8_len = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (u8_len <= 1) return;
    std::string u8(static_cast<size_t>(u8_len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, line, -1, &u8[0], u8_len, nullptr, nullptr);

    HANDLE h = CreateFileW(log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(h, u8.data(), static_cast<DWORD>(u8.size()), &wr, nullptr);
        CloseHandle(h);
    }
}

std::wstring ResolveIniFilePath(HWND hwnd_wa) {
    if (hwnd_wa && IsWindow(hwnd_wa)) {
        const wchar_t* p = reinterpret_cast<const wchar_t*>(
            SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETINIFILEW));
        if (p && p[0]) return std::wstring(p);
    }
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::wstring dir(buf, n);
        size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            dir.resize(slash);
            return dir + L"\\winamp.ini";
        }
    }
    return L"winamp.ini";
}

void LoadFixSettings() {
    if (g_ini_path.empty()) return;
    g_settings.fix_ml_tree_freeze  = GetPrivateProfileIntW(kIniSection, L"fix_ml_tree_freeze", 1, g_ini_path.c_str()) != 0;
    g_settings.fix_playlist_titles = GetPrivateProfileIntW(kIniSection, L"fix_playlist_titles", 1, g_ini_path.c_str()) != 0;
    g_settings.fix_ml_autoadd      = GetPrivateProfileIntW(kIniSection, L"fix_ml_autoadd", 1, g_ini_path.c_str()) != 0;
    g_settings.debug_log           = GetPrivateProfileIntW(kIniSection, L"debug_log", 0, g_ini_path.c_str()) != 0;
    g_debug_log.store(g_settings.debug_log, std::memory_order_relaxed);
}

void SaveFixSettings() {
    if (g_ini_path.empty()) return;
    WritePrivateProfileStringW(kIniSection, L"fix_ml_tree_freeze",  g_settings.fix_ml_tree_freeze ? L"1" : L"0", g_ini_path.c_str());
    WritePrivateProfileStringW(kIniSection, L"fix_playlist_titles", g_settings.fix_playlist_titles ? L"1" : L"0", g_ini_path.c_str());
    WritePrivateProfileStringW(kIniSection, L"fix_ml_autoadd",      g_settings.fix_ml_autoadd ? L"1" : L"0", g_ini_path.c_str());
    WritePrivateProfileStringW(kIniSection, L"debug_log",           g_settings.debug_log ? L"1" : L"0", g_ini_path.c_str());
    g_debug_log.store(g_settings.debug_log, std::memory_order_relaxed);
}

HWND GetPlaylistEditorWnd() {
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (!hwnd_wa || !IsWindow(hwnd_wa)) return nullptr;
    HWND pe = reinterpret_cast<HWND>(SendMessageW(hwnd_wa, WM_WA_IPC, IPC_GETWND_PE, IPC_GETWND));
    if (pe && IsWindow(pe)) return pe;
    return FindWindowW(L"Winamp PE", nullptr);
}

HWND GetMediaLibraryHwnd() {
    if (g_hwnd_ml && IsWindow(g_hwnd_ml)) {
        return g_hwnd_ml;
    }
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (!hwnd_wa || !IsWindow(hwnd_wa)) {
        return nullptr;
    }
    if (g_ipc_lib_get_wnd <= 65536) {
        g_ipc_lib_get_wnd = SendMessageW(hwnd_wa, WM_WA_IPC,
                                         reinterpret_cast<WPARAM>("LibraryGetWnd"),
                                         IPC_REGISTER_WINAMP_IPCMESSAGE);
    }
    if (g_ipc_lib_get_wnd > 65536) {
        HWND h = reinterpret_cast<HWND>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, g_ipc_lib_get_wnd));
        if (h && IsWindow(h)) {
            g_hwnd_ml = h;
            return g_hwnd_ml;
        }
    }
    // WACUP x64 integrates Media Library directly into Winamp.dll and exposes it via IPC_GETWND (wParam=4).
    HWND h_wacup = reinterpret_cast<HWND>(SendMessageW(hwnd_wa, WM_WA_IPC, 4, IPC_GETWND));
    if (h_wacup && IsWindow(h_wacup)) {
        g_hwnd_ml = h_wacup;
        return g_hwnd_ml;
    }
    return nullptr;
}

// ============================================================================
// Fix 2: Stalled Untitled Playlist Editor Entries (Winamp.dll x86 & x64)
// ============================================================================

int GetReadInfoOnLoadMode(HWND hwnd_wa) {
    if (!hwnd_wa || !IsWindow(hwnd_wa)) return 4;
    const wchar_t* ini = reinterpret_cast<const wchar_t*>(
        SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETINIFILEW));
    if (!ini || !ini[0]) return 4;
    // Winamp.dll default is 4 (read on display/background); 2 = read only on play.
    return static_cast<int>(GetPrivateProfileIntW(L"Winamp", L"riol", 4, ini));
}

void ResetPlaylistUntitledHealState() {
    g_heal_last_missing = -1;
    g_heal_last_total = -1;
    g_heal_progress_ticks = 0;
    g_heal_attempts = 0;
}

void SchedulePlaylistUntitledHeal(HWND hwnd_wa) {
    if (!g_settings.fix_playlist_titles || !hwnd_wa || !IsWindow(hwnd_wa)) return;
    ResetPlaylistUntitledHealState();
    SetTimer(hwnd_wa, kTimerHealUntitledPl, 250, nullptr);
}

// Workaround for stock WACUP Winamp.dll (Build 25892+, x86 & x64) background title-scanner bugs:
// 1. When playing an album from Media Library (ML_IPC_SENDTOWINAMP -> PlaylistLoad), Winamp.dll enters
//    batch lock, appends entries with title=NULL and DB length>0 (which skips per-item QueueBgRead),
//    and skips resetting its background scan cursor (next_scan_idx / prev_topidx) in PlaylistDirty.
//    If the previous playlist left next_scan_idx > 0 while topidx stayed 0, the visible-row scanner
//    starts past the new shorter playlist's end and exits immediately, leaving non-playing tracks
//    permanently rendering their full file path alongside their DB duration.
// 2. The visible-row scanner also uses TryEnterCriticalSection(playlist_cs) and still increments
//    next_scan_idx on contention, permanently skipping any track that collided with the UI thread.
// Calling documented IPC_REFRESHPLCACHE with a specific untitled filename resets the scan cursor
// and queues that entry directly onto the blocking background reader queue without flushing titled rows.
void HealStalledPlaylistTitles(HWND hwnd_wa) {
    if (!g_settings.fix_playlist_titles || !hwnd_wa || !IsWindow(hwnd_wa)) {
        if (hwnd_wa && IsWindow(hwnd_wa)) KillTimer(hwnd_wa, kTimerHealUntitledPl);
        ResetPlaylistUntitledHealState();
        return;
    }

    HWND hwnd_pe = GetPlaylistEditorWnd();
    const int total = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETLISTLENGTH));
    if (!hwnd_pe || !IsWindow(hwnd_pe) || total <= 0) {
        KillTimer(hwnd_wa, kTimerHealUntitledPl);
        ResetPlaylistUntitledHealState();
        return;
    }

    const int riol = GetReadInfoOnLoadMode(hwnd_wa);
    if (riol == 2) {
        // User explicitly configured "Read metadata only when played" — respect it.
        KillTimer(hwnd_wa, kTimerHealUntitledPl);
        ResetPlaylistUntitledHealState();
        return;
    }

    int vis_rows = (riol == 0) ? 12 : 20;
    RECT rc = {};
    if (GetClientRect(hwnd_pe, &rc) && rc.bottom > rc.top) {
        int list_h = (rc.bottom - rc.top) - 54;
        int est = (list_h > 0) ? (list_h / 12 + 2) : 8;
        int min_rows = (riol == 0) ? 6 : 12;
        int max_rows = (riol == 0) ? 32 : 48;
        if (est < min_rows) est = min_rows;
        if (est > max_rows) est = max_rows;
        vis_rows = est;
    }

    const int head_end = (total < vis_rows) ? total : vis_rows;
    const int cur_pos = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETLISTPOS));

    std::vector<int> indices;
    indices.reserve(static_cast<size_t>(head_end) + static_cast<size_t>(vis_rows) + 4u);
    for (int i = 0; i < head_end; ++i) {
        indices.push_back(i);
    }
    if (cur_pos >= 0 && cur_pos < total) {
        int win_start = cur_pos - 4;
        if (win_start < head_end) win_start = head_end;
        int win_end = cur_pos + vis_rows;
        if (win_end > total) win_end = total;
        for (int i = win_start; i < win_end; ++i) {
            indices.push_back(i);
        }
    }

    int missing_count = 0;
    std::vector<std::wstring> missing_fns;
    std::unordered_set<std::wstring> missing_norms;
    for (int idx : indices) {
        fileinfo2W fi = {};
        fi.fileindex = idx;
        if (SendMessageW(hwnd_pe, WM_WA_IPC, IPC_PE_GETINDEXTITLEW, reinterpret_cast<LPARAM>(&fi)) != 0) {
            continue;
        }
        if (fi.filetitle[0] != L'\0') {
            continue;
        }
        const wchar_t* fn = reinterpret_cast<const wchar_t*>(
            SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(idx), IPC_GETPLAYLISTFILEW));
        if (!fn || !fn[0] || fn[0] == L'*') {
            continue;
        }
        if (wcsstr(fn, L"://") != nullptr || IsBareCuePath(fn)) {
            continue;
        }
        ++missing_count;
        if (missing_fns.size() < 16) {
            std::wstring norm = NormalizePathForCompare(fn);
            if (!norm.empty() && missing_norms.insert(norm).second) {
                missing_fns.emplace_back(fn);
            }
        }
    }

    if (missing_count == 0) {
        KillTimer(hwnd_wa, kTimerHealUntitledPl);
        ResetPlaylistUntitledHealState();
        return;
    }

    if (g_heal_last_missing < 0 || g_heal_last_total != total) {
        g_heal_last_missing = missing_count;
        g_heal_last_total = total;
        g_heal_progress_ticks = 0;
        return;
    }

    if (missing_count < g_heal_last_missing && g_heal_progress_ticks < 6) {
        g_heal_last_missing = missing_count;
        ++g_heal_progress_ticks;
        return;
    }

    if (g_heal_attempts >= 2) {
        KillTimer(hwnd_wa, kTimerHealUntitledPl);
        ResetPlaylistUntitledHealState();
        return;
    }

    ++g_heal_attempts;
    g_heal_last_missing = missing_count;
    size_t refresh_count = (g_heal_attempts == 1) ? 1u : missing_fns.size();
    if (refresh_count > missing_fns.size()) refresh_count = missing_fns.size();
    for (size_t i = 0; i < refresh_count; ++i) {
        SendMessageW(hwnd_wa, WM_WA_IPC, reinterpret_cast<WPARAM>(missing_fns[i].c_str()), IPC_REFRESHPLCACHE);
    }
    g_stat_titles_healed.fetch_add(static_cast<uint32_t>(refresh_count), std::memory_order_relaxed);
    FixLog(L"HealStalledPlaylistTitles: refreshed %zu/%zu stalled untitled entries (missing=%d, total=%d, vis=%d, attempt=%d)",
           refresh_count, missing_fns.size(), missing_count, total, vis_rows, g_heal_attempts);
    SetTimer(hwnd_wa, kTimerHealUntitledPl, 350, nullptr);
}

// ============================================================================
// Fix 3: Media Library Auto-Add Reliability & Immediate UI Refresh (ml_ll/Winamp)
// ============================================================================

BOOL CALLBACK CollectMlViewListSigProc(HWND h, LPARAM lp) {
    auto* sig = reinterpret_cast<MlViewListSignature*>(lp);
    if (!sig || !IsWindow(h)) return TRUE;
    int id = GetDlgCtrlID(h);
    int slot = -1;
    if (id == 1000) slot = 0;
    else if (id == 1001) slot = 1;
    else if (id == 1002) slot = 2;
    else if (id == 1004) slot = 3;
    if (slot < 0) return TRUE;
    wchar_t cls[32] = {};
    if (GetClassNameW(h, cls, 32) > 0 && _wcsicmp(cls, L"SysListView32") == 0) {
        sig->cnt[slot] = static_cast<int>(SendMessageW(h, LVM_GETITEMCOUNT, 0, 0));
        sig->valid = true;
    }
    return TRUE;
}

MlViewListSignature CaptureMlViewListSignature(HWND hwnd_ml) {
    MlViewListSignature sig;
    if (!hwnd_ml || !IsWindow(hwnd_ml)) return sig;
    HWND cur_view = reinterpret_cast<HWND>(SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_GETCURRENTVIEW));
    if (!cur_view || !IsWindow(cur_view)) {
        cur_view = GetDlgItem(hwnd_ml, kMlCurrentViewCtrlId);
    }
    if (!cur_view || !IsWindow(cur_view)) return sig;
    sig.view = cur_view;
    EnumChildWindows(cur_view, CollectMlViewListSigProc, reinterpret_cast<LPARAM>(&sig));
    return sig;
}

bool QueryAllLocalLibraryItems(HWND hwnd_ml, mlQueryStructW& q) {
    static wchar_t qstr_all[] = L"filename isnotempty";
    static wchar_t qstr_audio[] = L"type = 0";

    q = {};
    q.query = qstr_all;
    q.max_results = 0;
    LRESULT qres = SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_RUNQUERYW);
    if (qres == 1 || (q.results.Items && q.results.Size > 0)) {
        return true;
    }
    if (q.results.Items) {
        SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_FREEQUERYRESULTSW);
    }

    q = {};
    q.query = qstr_audio;
    q.max_results = 0;
    qres = SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_RUNQUERYW);
    bool ok = (qres == 1 || (q.results.Items && q.results.Size > 0));
    if (!ok && q.results.Items) {
        SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_FREEQUERYRESULTSW);
        q.results.Items = nullptr;
        q.results.Size = 0;
        q.results.Alloc = 0;
    }
    return ok;
}

void RefreshMediaLibraryViews(HWND hwnd_ml) {
    if (!hwnd_ml || !IsWindow(hwnd_ml)) return;
    // Enforce a minimum cooldown so we never post a second ML_CHILDIPC_REFRESH_SEARCH while ml_ll's
    // 250ms filter-refresh timer (0x68/0x69) from an earlier refresh is still in flight.
    const ULONGLONG now_tick = GetTickCount64();
    if (g_last_ml_refresh_tick != 0 && (now_tick - g_last_ml_refresh_tick) < 400ULL) {
        return;
    }
    // Avoid cancelling an active in-place ListView label edit.
    HWND h_focus = GetFocus();
    if (h_focus && IsWindow(h_focus)) {
        HWND h_parent = GetParent(h_focus);
        if (h_parent && IsWindow(h_parent)) {
            wchar_t cls[32] = {};
            wchar_t pcls[32] = {};
            if (GetClassNameW(h_focus, cls, 32) > 0 && _wcsicmp(cls, L"Edit") == 0 &&
                GetClassNameW(h_parent, pcls, 32) > 0 && _wcsicmp(pcls, L"SysListView32") == 0) {
                return;
            }
        }
    }
    HWND cur_view = reinterpret_cast<HWND>(SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_GETCURRENTVIEW));
    if (!cur_view || !IsWindow(cur_view)) {
        cur_view = GetDlgItem(hwnd_ml, kMlCurrentViewCtrlId);
    }
    if (cur_view && IsWindow(cur_view)) {
        g_last_ml_refresh_tick = now_tick;
        PostMessageW(cur_view, WM_ML_CHILDIPC, 0, ML_CHILDIPC_REFRESH_SEARCH);
        g_stat_ml_refreshes.fetch_add(1, std::memory_order_relaxed);
    }
}

bool IsMlAutoAddPlaysEnabled() {
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (!hwnd_wa || !IsWindow(hwnd_wa)) return false;
    const wchar_t* ml_ini = reinterpret_cast<const wchar_t*>(
        SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETMLINIFILEW));
    std::wstring path;
    if (ml_ini && ml_ini[0]) {
        path = ml_ini;
    } else {
        const wchar_t* ini_dir = reinterpret_cast<const wchar_t*>(
            SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETINIDIRECTORYW));
        if (ini_dir && ini_dir[0]) {
            path = ini_dir;
            if (!path.empty() && path.back() != L'\\' && path.back() != L'/') path += L'\\';
            path += L"Plugins\\gen_ml.ini";
        }
    }
    if (path.empty()) return true;
    return GetPrivateProfileIntW(L"gen_ml_config", L"autoaddplays", 1, path.c_str()) != 0;
}

bool IsCurrentlyPlayingFileNorm(const std::wstring& target_norm) {
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (target_norm.empty() || !hwnd_wa || !IsWindow(hwnd_wa)) return false;
    int st = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_ISPLAYING));
    if (st != 1 && st != 3) return false;
    int pos = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETLISTPOS));
    if (pos < 0) return false;
    const wchar_t* fn = reinterpret_cast<const wchar_t*>(
        SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(pos), IPC_GETPLAYLISTFILEW));
    if (!fn || !fn[0]) return false;
    return NormalizePathForCompare(CanonicalizePathIfShortW(fn)) == target_norm;
}

void PruneRecentlyRemovedNorms(ULONGLONG now_tick) {
    for (auto it = g_recently_removed_norms.begin(); it != g_recently_removed_norms.end(); ) {
        if ((now_tick - it->second) > 5000ULL) {
            it = g_recently_removed_norms.erase(it);
        } else {
            ++it;
        }
    }
}

bool WasRecentlyRemoved(const std::wstring& norm, ULONGLONG now_tick) {
    auto it = g_recently_removed_norms.find(norm);
    return it != g_recently_removed_norms.end() && (now_tick - it->second) <= 5000ULL;
}

void ClearPendingStandaloneTrack() {
    g_pending_play_norm.clear();
    g_pending_play_raw_path.clear();
    g_pending_play_missing_ticks = 0;
    g_pending_play_fallback_added = false;
    g_pre_play_lv_sig = MlViewListSignature{};
}

void ScheduleMlAutoAddCheck(bool with_followups) {
    if (!g_settings.fix_ml_autoadd) return;
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (!hwnd_wa || !IsWindow(hwnd_wa)) return;
    if (with_followups) {
        g_ml_check_followups_requested.store(true, std::memory_order_release);
    }
    if (!g_ml_check_posted.exchange(true, std::memory_order_acq_rel)) {
        if (!PostMessageW(hwnd_wa, WM_APP_WF_ML_CHECK, with_followups ? 1 : 0, 0)) {
            g_ml_check_posted.store(false, std::memory_order_release);
        }
    }
}

void ArmMlAutoAddTimer(bool with_followups) {
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (!hwnd_wa || !IsWindow(hwnd_wa)) return;
    int want_ticks = with_followups ? 6 : 1;
    if (g_ml_check_ticks_remaining < want_ticks) {
        g_ml_check_ticks_remaining = want_ticks;
    }
    // Fire at 900ms — safely past both ml_ll's 500ms commit window and its 250ms self-refresh
    // timer (0x68/0x69) — so we never race ml_ll's own background filter refresh when the played
    // track belongs to the currently selected album. Startup baseline runs once at 500ms.
    const UINT initial_delay_ms = g_known_library_initialized ? 900u : 500u;
    SetTimer(hwnd_wa, kTimerMlCheck, initial_delay_ms, nullptr);
}

void RunMlAutoAddAndRefreshCheck() {
    if (!g_settings.fix_ml_autoadd || g_in_ml_update) {
        return;
    }
    HWND hwnd_ml = GetMediaLibraryHwnd();
    if (!hwnd_ml || !IsWindow(hwnd_ml)) {
        return;
    }

    struct ScopedMlGuard {
        bool prev;
        ScopedMlGuard() : prev(g_in_ml_update) { g_in_ml_update = true; }
        ~ScopedMlGuard() { g_in_ml_update = prev; }
    } ml_guard;

    mlQueryStructW q = {};
    if (!QueryAllLocalLibraryItems(hwnd_ml, q)) {
        return;
    }

    const ULONGLONG now_tick = GetTickCount64();
    PruneRecentlyRemovedNorms(now_tick);

    bool updated_fallback_playcount = false;
    bool any_new_record_in_db = false;
    bool found_pending_track = false;
    std::wstring found_pending_filename;
    int64_t found_pending_lastupd = 0;

    std::unordered_set<uint64_t> next_known;
    if (q.results.Items && q.results.Size > 0) {
        next_known.reserve(static_cast<size_t>(q.results.Size) + 16u);
        for (int i = 0; i < q.results.Size; ++i) {
            const itemRecordW& it = q.results.Items[i];
            if (!it.filename || !it.filename[0]) continue;
            if (it.type != 0) continue;

            std::wstring fn_norm = NormalizePathForCompare(it.filename);
            if (fn_norm.empty()) continue;

            // If this record was just recovered via ML_IPC_DB_ADDORUPDATEFILEW after Winamp.dll
            // dropped ml_ll's play notification, populate playcount=1 and lastplay=now on the full
            // populated itemRecordW so all tags/artwork fields are preserved intact.
            if (!g_fallback_needs_playcount_norm.empty() &&
                fn_norm == g_fallback_needs_playcount_norm) {
                if (it.playcount <= 0) {
                    itemRecordW updated = it;
                    updated.playcount = 1;
                    updated.lastplay = static_cast<__time64_t>(std::time(nullptr));
                    if (SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&updated),
                                     ML_IPC_DB_UPDATEITEMW) == 1) {
                        updated_fallback_playcount = true;
                    }
                }
                g_fallback_needs_playcount_norm.clear();
            }

            uint64_t h = HashWString64(fn_norm);
            next_known.insert(h);
            if (g_known_library_initialized && g_known_library_hashes.count(h) == 0) {
                any_new_record_in_db = true;
            }
            if (!g_pending_play_norm.empty() && fn_norm == g_pending_play_norm) {
                found_pending_track = true;
                found_pending_filename = it.filename;
                found_pending_lastupd = static_cast<int64_t>(it.lastupd);
            }
        }
    }
    SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_FREEQUERYRESULTSW);

    bool view_refreshed_this_pass = false;
    if (updated_fallback_playcount) {
        SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_DB_SYNCDB);
        RefreshMediaLibraryViews(hwnd_ml);
        view_refreshed_this_pass = true;
        FixLog(L"RunMlAutoAddAndRefreshCheck: patched playcount=1 & lastplay and refreshed ML view");
    }

    if (!g_pending_play_norm.empty()) {
        if (found_pending_track) {
            const __time64_t now_ts = static_cast<__time64_t>(std::time(nullptr));
            const bool newly_added_at_startup =
                !g_known_library_initialized &&
                (g_pending_play_missing_ticks > 0 ||
                 (found_pending_lastupd > 0 && now_ts >= found_pending_lastupd &&
                  (now_ts - found_pending_lastupd) <= 15));
            const MlViewListSignature cur_lv_sig = CaptureMlViewListSignature(hwnd_ml);
            const bool ml_already_refreshed = DidMlViewAlreadyRefresh(g_pre_play_lv_sig, cur_lv_sig);
            if ((any_new_record_in_db || newly_added_at_startup) && !view_refreshed_this_pass &&
                !ml_already_refreshed) {
                RefreshMediaLibraryViews(hwnd_ml);
                view_refreshed_this_pass = true;
                FixLog(L"RunMlAutoAddAndRefreshCheck: refreshed ML view for newly added track '%ls'",
                       found_pending_filename.c_str());
            } else if (ml_already_refreshed) {
                view_refreshed_this_pass = true;
            }
            ClearPendingStandaloneTrack();
        } else if (!IsMlAutoAddPlaysEnabled() || WasRecentlyRemoved(g_pending_play_norm, now_tick)) {
            // Auto-add on play is disabled, or track was intentionally removed (by user or CUE dedup).
            ClearPendingStandaloneTrack();
        } else {
            // Recover from Winamp.dll's native track-switch race (where ML_MSG_PLAYING_FILE is dropped
            // when switching tracks without stop): if ml_ll still hasn't added the actively playing file
            // by tick 2 (~1.25s) and autoaddplays is enabled, invoke ML_IPC_DB_ADDORUPDATEFILEW once
            // with the canonical Unicode long path.
            ++g_pending_play_missing_ticks;
            if (g_pending_play_missing_ticks >= 2 && !g_pending_play_fallback_added &&
                !g_pending_play_raw_path.empty() &&
                IsCurrentlyPlayingFileNorm(g_pending_play_norm)) {
                std::wstring add_path = CanonicalizePathIfShortW(g_pending_play_raw_path);
                if (FileExistsW(add_path)) {
                    g_pending_play_fallback_added = true;
                    LMDB_FILE_ADD_INFOW add_info = {};
                    add_info.fileName = &add_path[0];
                    add_info.meta_mode = -1;
                    add_info.gues_mode = -1;
                    LRESULT added_res = SendMessageW(hwnd_ml, WM_ML_IPC,
                                                     reinterpret_cast<WPARAM>(&add_info),
                                                     ML_IPC_DB_ADDORUPDATEFILEW);
                    if (added_res == 1) {
                        // Defer RefreshMediaLibraryViews to the 50ms follow-up tick (right after
                        // playcount=1 & lastplay=now are patched) so we only refresh the UI once.
                        g_fallback_needs_playcount_norm = g_pending_play_norm;
                        SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_DB_SYNCDB);
                        view_refreshed_this_pass = true;
                        g_stat_ml_recoveries.fetch_add(1, std::memory_order_relaxed);
                        if (g_ml_check_ticks_remaining < 2) {
                            g_ml_check_ticks_remaining = 2;
                        }
                        FixLog(L"RunMlAutoAddAndRefreshCheck: recovered dropped ml_ll play-add via ML_IPC_DB_ADDORUPDATEFILEW for '%ls'",
                               add_path.c_str());
                    }
                }
            }
        }
    }

    if (any_new_record_in_db && !view_refreshed_this_pass) {
        RefreshMediaLibraryViews(hwnd_ml);
        view_refreshed_this_pass = true;
        FixLog(L"RunMlAutoAddAndRefreshCheck: refreshed ML view after detecting new Local Library record(s)");
    }

    g_known_library_hashes.swap(next_known);
    g_known_library_initialized = true;
}

void OnStandaloneFilePlayed(const wchar_t* fn) {
    if (!g_settings.fix_ml_autoadd || !fn || !fn[0]) return;
    if (IsCuePathOrUri(fn) || wcsstr(fn, L"://") != nullptr) {
        ClearPendingStandaloneTrack();
        return;
    }

    // Keep IPC_PLAYING_FILEW free of filesystem I/O for normal long paths.
    std::wstring canonical_fn = CanonicalizePathIfShortW(fn);
    std::wstring norm = NormalizePathForCompare(canonical_fn);
    const ULONGLONG now_tick = GetTickCount64();
    if (!norm.empty() && norm == g_last_notify_played_norm &&
        (now_tick - g_last_notify_played_tick) < 250ULL) {
        // Ignore back-to-back duplicate notifications (IPC_PLAYING_FILEW + ML_MSG_PLAYING_FILE + IPC_PLAYING_FILE),
        // upgrading any stored 8.3 short path to the canonical long path.
        if (canonical_fn.find(L'~') == std::wstring::npos &&
            g_pending_play_raw_path.find(L'~') != std::wstring::npos) {
            g_pending_play_raw_path = canonical_fn;
        }
        return;
    }
    g_last_notify_played_norm = norm;
    g_last_notify_played_tick = now_tick;

    g_recently_removed_norms.erase(norm);
    g_pending_play_missing_ticks = 0;
    g_pending_play_fallback_added = false;
    g_pending_play_norm = norm;
    g_pending_play_raw_path = canonical_fn;
    g_pre_play_lv_sig = CaptureMlViewListSignature(GetMediaLibraryHwnd());

    ScheduleMlAutoAddCheck(true);
}

// Lightweight ML plugin callback (for ML_MSG_PLAYING_FILE only; adds zero menus/Send-To entries)
INT_PTR __cdecl FixMlPluginMessageProc(int message_type, INT_PTR param1, INT_PTR, INT_PTR) {
    if (message_type == ML_MSG_PLAYING_FILE && param1) {
        const wchar_t* fn = reinterpret_cast<const wchar_t*>(param1);
        if (fn && fn[0]) {
            if (!IsCuePathOrUri(fn)) {
                OnStandaloneFilePlayed(fn);
            } else {
                ClearPendingStandaloneTrack();
            }
        }
    }
    return 0;
}

static wchar_t g_ml_helper_desc[] = L"WACUP Bug Fixes ML Helper";
winampMediaLibraryPlugin g_ml_plugin = {
    MLHDR_VER,
    reinterpret_cast<char*>(g_ml_helper_desc),
    nullptr,
    nullptr,
    FixMlPluginMessageProc,
    nullptr,
    nullptr,
    nullptr,
    nullptr
#ifdef _WIN64
    , {}
#endif
};

// ============================================================================
// Fix 1: Media Library Navigation Tree Freeze + ML IPC observer
// ============================================================================

LRESULT CALLBACK MlSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                UINT_PTR uIdSubclass, DWORD_PTR /*dwRefData*/) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, MlSubclassProc, uIdSubclass);
        g_ml_subclassed = false;
        g_tree_expand_pending_locks = 0;
        g_in_tvn_expanding = 0;
        g_tree_unlock_posted = false;
        g_synthesizing_tree_expanded = false;
        g_tree_expand_hwnd = nullptr;
        if (g_hwnd_ml == hwnd) {
            g_hwnd_ml = nullptr;
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    // Workaround for stock WACUP Winamp.dll SkinnedTreeCtrl bug (x86 & x64):
    // SkinnedTreeCtrl::OnReflectedNotify calls SkinWnd::LockRedraw() on TVN_ITEMEXPANDINGW
    // (which calls DefWindowProcW(hTree, WM_SETREDRAW, FALSE, 0), directly clearing WS_VISIBLE)
    // and only calls UnlockRedraw() on TVN_ITEMEXPANDEDW. When COMCTL32!TV_Expand aborts early
    // (e.g. double-clicking Playlists/Podcasts which report cChildren != 0 but have hKids == NULL,
    // or a vetoed/no-op expand), TVN_ITEMEXPANDEDW is never sent, leaving hTree permanently
    // invisible (WS_VISIBLE == 0) and unclickable until restart.
    if (msg == WM_APP_WF_TREE_EXPAND_UNLOCK) {
        g_tree_unlock_posted = false;
        if (g_in_tvn_expanding > 0) {
            if (PostMessageW(hwnd, WM_APP_WF_TREE_EXPAND_UNLOCK, 0, 0)) {
                g_tree_unlock_posted = true;
            }
            return 0;
        }
        while (g_tree_expand_pending_locks > 0) {
            --g_tree_expand_pending_locks;
            HWND h_tree = g_tree_expand_hwnd;
            if (!h_tree || !IsWindow(h_tree)) {
                h_tree = GetDlgItem(hwnd, kMlNavTreeCtrlId);
            }
            if (h_tree && IsWindow(h_tree)) {
                NMTREEVIEWW fake_nm = {};
                fake_nm.hdr.hwndFrom = h_tree;
                fake_nm.hdr.idFrom = static_cast<UINT_PTR>(GetDlgCtrlID(h_tree));
                fake_nm.hdr.code = TVN_ITEMEXPANDEDW;
                g_synthesizing_tree_expanded = true;
                DefSubclassProc(hwnd, WM_NOTIFY, fake_nm.hdr.idFrom, reinterpret_cast<LPARAM>(&fake_nm));
                g_synthesizing_tree_expanded = false;
                g_stat_tree_unlocks.fetch_add(1, std::memory_order_relaxed);
                FixLog(L"MlSubclassProc: balanced orphaned TVN_ITEMEXPANDINGW redraw lock on hTree=0x%p (style=0x%08lX)",
                       h_tree, static_cast<unsigned long>(GetWindowLongW(h_tree, GWL_STYLE)));
            }
        }
        return 0;
    }

    if (g_settings.fix_ml_tree_freeze && msg == WM_NOTIFY && lParam != 0 && !g_synthesizing_tree_expanded) {
        const auto* nmh = reinterpret_cast<const NMHDR*>(lParam);
        if (nmh->hwndFrom && IsWindow(nmh->hwndFrom)) {
            HWND h_tree = GetDlgItem(hwnd, kMlNavTreeCtrlId);
            if (h_tree && nmh->hwndFrom == h_tree) {
                if (nmh->code == TVN_ITEMEXPANDINGW) {
                    const bool vis_before = (GetWindowLongW(h_tree, GWL_STYLE) & WS_VISIBLE) != 0;
                    const bool already_locked = (g_tree_expand_pending_locks > 0);
                    ++g_in_tvn_expanding;
                    LRESULT ret = DefSubclassProc(hwnd, msg, wParam, lParam);
                    --g_in_tvn_expanding;
                    const bool vis_after = (GetWindowLongW(h_tree, GWL_STYLE) & WS_VISIBLE) != 0;
                    if ((vis_before && !vis_after) || already_locked) {
                        ++g_tree_expand_pending_locks;
                        g_tree_expand_hwnd = h_tree;
                        if (!g_tree_unlock_posted && PostMessageW(hwnd, WM_APP_WF_TREE_EXPAND_UNLOCK, 0, 0)) {
                            g_tree_unlock_posted = true;
                        }
                    }
                    return ret;
                }
                if (nmh->code == TVN_ITEMEXPANDEDW) {
                    if (g_tree_expand_pending_locks > 0) {
                        --g_tree_expand_pending_locks;
                    }
                    return DefSubclassProc(hwnd, msg, wParam, lParam);
                }
            }
        }
    }

    // Observe explicit removals (e.g. user deletion or in_cuesheet.dll removing a CUE-paired raw image)
    // so our dropped-play-add fallback never re-adds a file that was intentionally removed.
    if (!g_in_ml_update && msg == WM_ML_IPC && wParam != 0 && lParam == ML_IPC_DB_REMOVEITEMW) {
        const wchar_t* rm_fn = reinterpret_cast<const wchar_t*>(wParam);
        if (rm_fn && rm_fn[0]) {
            std::wstring rm_norm = NormalizePathForCompare(CanonicalizePathIfShortW(rm_fn));
            if (!rm_norm.empty()) {
                g_recently_removed_norms[rm_norm] = GetTickCount64();
                if (rm_norm == g_pending_play_norm) {
                    ClearPendingStandaloneTrack();
                }
                if (rm_norm == g_fallback_needs_playcount_norm) {
                    g_fallback_needs_playcount_norm.clear();
                }
            }
        }
    }

    LRESULT ret = DefSubclassProc(hwnd, msg, wParam, lParam);

    if (!g_in_ml_update && g_settings.fix_ml_autoadd) {
        if (msg == WM_ML_IPC &&
            (lParam == ML_IPC_DB_ADDORUPDATEFILEW || lParam == ML_IPC_DB_ADDORUPDATEFILE ||
             lParam == ML_IPC_DB_ADDORUPDATEITEMW || lParam == ML_IPC_DB_ADDORUPDATEITEM ||
             lParam == ML_IPC_HANDLEDROP)) {
            ScheduleMlAutoAddCheck(false);
        } else if (msg == WM_ML_CHILDIPC && lParam == ML_CHILDIPC_DROPITEM) {
            ScheduleMlAutoAddCheck(false);
        }
    }

    return ret;
}

void TryAttachMediaLibrary() {
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (!hwnd_wa || !IsWindow(hwnd_wa)) return;

    HWND hwnd_ml = GetMediaLibraryHwnd();
    if (!hwnd_ml || !IsWindow(hwnd_ml)) return;

    if (!g_ml_subclassed) {
        if (SetWindowSubclass(hwnd_ml, MlSubclassProc, kMlSubclassId, 0)) {
            g_ml_subclassed = true;
            FixLog(L"Subclassed Media Library HWND=0x%p", hwnd_ml);
        }
    }

    if (!g_ml_plugin_registered) {
        g_ml_plugin.hwndWinampParent = hwnd_wa;
        g_ml_plugin.hwndLibraryParent = hwnd_ml;
        g_ml_plugin.hDllInstance = g_dll_hinst;
        LRESULT res = SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&g_ml_plugin), ML_IPC_ADD_PLUGIN);
        if (res == -1) {
            g_ml_plugin.hDllInstance = nullptr;
            res = SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&g_ml_plugin), ML_IPC_ADD_PLUGIN);
        }
        g_ml_plugin_registered = (res == 1);
        FixLog(L"ML_IPC_ADD_PLUGIN result=%ld", static_cast<long>(res));
    }

    if (!g_startup_snapshot_done) {
        g_startup_snapshot_done = true;
        if (g_settings.fix_ml_autoadd) {
            ScheduleMlAutoAddCheck(false);
        }
    }
}

// ============================================================================
// Main Winamp Window Subclass
// ============================================================================

LRESULT CALLBACK WinampSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                    UINT_PTR uIdSubclass, DWORD_PTR /*dwRefData*/) {
    if (msg == WM_NCDESTROY) {
        KillTimer(hwnd, kTimerPollMl);
        KillTimer(hwnd, kTimerHealUntitledPl);
        KillTimer(hwnd, kTimerMlCheck);
        ResetPlaylistUntitledHealState();
        ClearPendingStandaloneTrack();
        g_last_playing_filew_norm.clear();
        g_last_playing_filew_tick = 0;
        RemoveWindowSubclass(hwnd, WinampSubclassProc, uIdSubclass);
        g_winamp_subclassed = false;
        HWND expected = hwnd;
        g_hwnd_winamp.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_TIMER && wParam == kTimerPollMl) {
        TryAttachMediaLibrary();
        if (++g_ml_poll_ticks >= 40 || (g_ml_subclassed && g_ml_plugin_registered)) {
            KillTimer(hwnd, kTimerPollMl);
        }
        return 0;
    }

    if (msg == WM_TIMER && wParam == kTimerHealUntitledPl) {
        HealStalledPlaylistTitles(hwnd);
        return 0;
    }

    if (msg == WM_APP_WF_ML_CHECK) {
        g_ml_check_posted.store(false, std::memory_order_release);
        bool with_followups = (wParam != 0) ||
                              g_ml_check_followups_requested.exchange(false, std::memory_order_acq_rel);
        ArmMlAutoAddTimer(with_followups);
        return 0;
    }

    if (msg == WM_TIMER && wParam == kTimerMlCheck) {
        if (g_ml_check_ticks_remaining > 0) {
            --g_ml_check_ticks_remaining;
        }
        RunMlAutoAddAndRefreshCheck();
        if (g_ml_check_ticks_remaining > 0 &&
            (!g_pending_play_norm.empty() || !g_fallback_needs_playcount_norm.empty())) {
            UINT delay_ms = 1000;
            if (g_pending_play_fallback_added &&
                (!g_pending_play_norm.empty() || !g_fallback_needs_playcount_norm.empty())) {
                delay_ms = 50;
            } else if (!g_pending_play_norm.empty() && g_pending_play_missing_ticks == 1) {
                delay_ms = 350;
            }
            SetTimer(hwnd, kTimerMlCheck, delay_ms, nullptr);
        } else {
            g_ml_check_ticks_remaining = 0;
            ClearPendingStandaloneTrack();
            g_fallback_needs_playcount_norm.clear();
            KillTimer(hwnd, kTimerMlCheck);
        }
        return 0;
    }

    LRESULT ret = DefSubclassProc(hwnd, msg, wParam, lParam);

    if (msg == WM_WA_IPC && lParam == IPC_PLAYLIST_MODIFIED) {
        SchedulePlaylistUntitledHeal(hwnd);
    } else if (msg == WM_DROPFILES) {
        SchedulePlaylistUntitledHeal(hwnd);
    } else if (msg == WM_COPYDATA && lParam) {
        const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
        if (cds && (cds->dwData == IPC_ENQUEUEFILE || cds->dwData == IPC_ENQUEUEFILEW)) {
            SchedulePlaylistUntitledHeal(hwnd);
        }
    } else if (msg == WM_WA_IPC && (lParam == IPC_ENQUEUEFILE || lParam == IPC_ENQUEUEFILEW)) {
        SchedulePlaylistUntitledHeal(hwnd);
    } else if (msg == WM_WA_IPC && lParam == IPC_PLAYING_FILEW && wParam) {
        const wchar_t* playing_fn = reinterpret_cast<const wchar_t*>(wParam);
        if (playing_fn && playing_fn[0]) {
            std::wstring canonical_fn = CanonicalizePathIfShortW(playing_fn);
            g_last_playing_filew_norm = NormalizePathForCompare(canonical_fn);
            g_last_playing_filew_tick = GetTickCount64();
            if (!IsCuePathOrUri(canonical_fn.c_str())) {
                OnStandaloneFilePlayed(canonical_fn.c_str());
            } else {
                ClearPendingStandaloneTrack();
            }
            SchedulePlaylistUntitledHeal(hwnd);
        }
    } else if (msg == WM_WA_IPC && lParam == IPC_PLAYING_FILE && wParam) {
        const char* playing_a = reinterpret_cast<const char*>(wParam);
        if (playing_a && playing_a[0] && std::strchr(playing_a, '?') == nullptr) {
            size_t raw_len = std::strlen(playing_a);
            if (raw_len > 0 && raw_len <= static_cast<size_t>(INT_MAX)) {
                int slen = static_cast<int>(raw_len);
                int wlen = MultiByteToWideChar(CP_ACP, 0, playing_a, slen, nullptr, 0);
                if (wlen > 0) {
                    std::wstring playing_w(static_cast<size_t>(wlen), L'\0');
                    int written = MultiByteToWideChar(CP_ACP, 0, playing_a, slen, &playing_w[0], wlen);
                    if (written > 0) {
                        playing_w.resize(static_cast<size_t>(written));
                        playing_w = CanonicalizePathIfShortW(playing_w);
                        std::wstring norm_w = NormalizePathForCompare(playing_w);
                        const ULONGLONG now_tick = GetTickCount64();
                        const bool dup_of_wide = !norm_w.empty() &&
                                                 norm_w == g_last_playing_filew_norm &&
                                                 (now_tick - g_last_playing_filew_tick) < 500ULL;
                        if (!dup_of_wide) {
                            if (playing_w.find(L'~') != std::wstring::npos) {
                                int pos = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETLISTPOS));
                                if (pos >= 0) {
                                    const wchar_t* pl_fn = reinterpret_cast<const wchar_t*>(
                                        SendMessageW(hwnd, WM_WA_IPC, static_cast<WPARAM>(pos), IPC_GETPLAYLISTFILEW));
                                    if (pl_fn && pl_fn[0]) {
                                        std::wstring pl_canon = CanonicalizePathIfShortW(pl_fn);
                                        if (NormalizePathForCompare(pl_canon) == g_last_playing_filew_norm &&
                                            (now_tick - g_last_playing_filew_tick) < 500ULL) {
                                            return ret;
                                        }
                                        if (NormalizePathForCompare(pl_canon) == norm_w) {
                                            playing_w = std::move(pl_canon);
                                        }
                                    }
                                }
                            }
                            if (!IsCuePathOrUri(playing_w.c_str())) {
                                OnStandaloneFilePlayed(playing_w.c_str());
                            } else {
                                ClearPendingStandaloneTrack();
                            }
                            SchedulePlaylistUntitledHeal(hwnd);
                        }
                    }
                }
            }
        }
    }

    return ret;
}

// ============================================================================
// In-Memory Win32 Configuration Dialog
// ============================================================================

constexpr int IDC_CHK_TREE    = 1001;
constexpr int IDC_CHK_TITLES  = 1002;
constexpr int IDC_CHK_AUTOADD = 1003;
constexpr int IDC_CHK_LOG     = 1004;
constexpr int IDC_LBL_STATS   = 1005;

class DlgTemplateBuilder {
public:
    void AlignDword() {
        while ((buf_.size() & 3u) != 0) buf_.push_back(0);
    }
    void AppendWord(uint16_t w) {
        buf_.push_back(static_cast<uint8_t>(w & 0xFF));
        buf_.push_back(static_cast<uint8_t>((w >> 8) & 0xFF));
    }
    void AppendDword(uint32_t d) {
        AppendWord(static_cast<uint16_t>(d & 0xFFFF));
        AppendWord(static_cast<uint16_t>((d >> 16) & 0xFFFF));
    }
    void AppendWStr(const wchar_t* s) {
        if (!s) {
            AppendWord(0);
            return;
        }
        while (*s) {
            AppendWord(static_cast<uint16_t>(*s++));
        }
        AppendWord(0);
    }
    void BeginDialog(const wchar_t* title, short x, short y, short cx, short cy, DWORD style) {
        buf_.clear();
        item_count_offset_ = 8;
        AppendDword(style);
        AppendDword(0);
        AppendWord(0);
        AppendWord(static_cast<uint16_t>(x));
        AppendWord(static_cast<uint16_t>(y));
        AppendWord(static_cast<uint16_t>(cx));
        AppendWord(static_cast<uint16_t>(cy));
        AppendWord(0);
        AppendWord(0);
        AppendWStr(title);
        if ((style & DS_SETFONT) != 0) {
            AppendWord(9);
            AppendWStr(L"Segoe UI");
        }
    }
    void AddControlAtom(uint16_t atom, uint16_t id, const wchar_t* text,
                        short x, short y, short cx, short cy, DWORD style, DWORD ex_style = 0) {
        AlignDword();
        AppendDword(style | WS_CHILD | WS_VISIBLE);
        AppendDword(ex_style);
        AppendWord(static_cast<uint16_t>(x));
        AppendWord(static_cast<uint16_t>(y));
        AppendWord(static_cast<uint16_t>(cx));
        AppendWord(static_cast<uint16_t>(cy));
        AppendWord(id);
        AppendWord(0xFFFF);
        AppendWord(atom);
        AppendWStr(text);
        AppendWord(0);
        IncrementItemCount();
    }
    const DLGTEMPLATE* Data() const {
        return reinterpret_cast<const DLGTEMPLATE*>(buf_.data());
    }

private:
    void IncrementItemCount() {
        uint16_t cur = static_cast<uint16_t>(buf_[item_count_offset_] | (buf_[item_count_offset_ + 1] << 8));
        ++cur;
        buf_[item_count_offset_] = static_cast<uint8_t>(cur & 0xFF);
        buf_[item_count_offset_ + 1] = static_cast<uint8_t>((cur >> 8) & 0xFF);
    }
    std::vector<uint8_t> buf_;
    size_t item_count_offset_ = 8;
};

INT_PTR CALLBACK FixConfigDlgProc(HWND hdlg, UINT msg, WPARAM wParam, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG: {
            CheckDlgButton(hdlg, IDC_CHK_TREE,    g_settings.fix_ml_tree_freeze ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_TITLES,  g_settings.fix_playlist_titles ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_AUTOADD, g_settings.fix_ml_autoadd ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_LOG,     g_settings.debug_log ? BST_CHECKED : BST_UNCHECKED);

            wchar_t stats[256] = {};
            _snwprintf_s(stats, _countof(stats), _TRUNCATE,
                         L"Session stats: ML tree unlocks=%lu | Playlist titles healed=%lu | ML views refreshed=%lu | Dropped tracks recovered=%lu",
                         static_cast<unsigned long>(g_stat_tree_unlocks.load(std::memory_order_relaxed)),
                         static_cast<unsigned long>(g_stat_titles_healed.load(std::memory_order_relaxed)),
                         static_cast<unsigned long>(g_stat_ml_refreshes.load(std::memory_order_relaxed)),
                         static_cast<unsigned long>(g_stat_ml_recoveries.load(std::memory_order_relaxed)));
            SetDlgItemTextW(hdlg, IDC_LBL_STATS, stats);
            return TRUE;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == IDOK) {
                g_settings.fix_ml_tree_freeze  = IsDlgButtonChecked(hdlg, IDC_CHK_TREE) == BST_CHECKED;
                g_settings.fix_playlist_titles = IsDlgButtonChecked(hdlg, IDC_CHK_TITLES) == BST_CHECKED;
                g_settings.fix_ml_autoadd      = IsDlgButtonChecked(hdlg, IDC_CHK_AUTOADD) == BST_CHECKED;
                g_settings.debug_log           = IsDlgButtonChecked(hdlg, IDC_CHK_LOG) == BST_CHECKED;
                SaveFixSettings();
                EndDialog(hdlg, IDOK);
                return TRUE;
            }
            if (id == IDCANCEL) {
                EndDialog(hdlg, IDCANCEL);
                return TRUE;
            }
            break;
        }
        case WM_CLOSE:
            EndDialog(hdlg, IDCANCEL);
            return TRUE;
    }
    return FALSE;
}

void ShowFixConfigDialog(HWND hwnd_parent) {
    DlgTemplateBuilder b;
    b.BeginDialog(L"WACUP Bug Fixes & Stability Patches", 0, 0, 316, 146,
                  DS_MODALFRAME | DS_CENTER | DS_SETFONT | WS_POPUP | WS_CAPTION | WS_SYSMENU);

    b.AddControlAtom(0x0080, IDC_CHK_TREE,
                     L"Fix Media Library navigation tree freeze (SkinnedTreeCtrl redraw lock)",
                     10, 12, 296, 14, BS_AUTOCHECKBOX | WS_TABSTOP);
    b.AddControlAtom(0x0080, IDC_CHK_TITLES,
                     L"Fix stalled untitled entries in Playlist Editor (Winamp.dll scan cursor)",
                     10, 30, 296, 14, BS_AUTOCHECKBOX | WS_TABSTOP);
    b.AddControlAtom(0x0080, IDC_CHK_AUTOADD,
                     L"Fix Media Library auto-add delays, dropped plays && immediate UI refresh",
                     10, 48, 296, 14, BS_AUTOCHECKBOX | WS_TABSTOP);
    b.AddControlAtom(0x0080, IDC_CHK_LOG,
                     L"Write diagnostic log (wacup_bugfixes.log in settings folder)",
                     10, 70, 296, 14, BS_AUTOCHECKBOX | WS_TABSTOP);

    b.AddControlAtom(0x0082, IDC_LBL_STATS, L"", 10, 92, 296, 22, SS_LEFT);

    b.AddControlAtom(0x0080, IDOK, L"OK", 196, 120, 52, 16, BS_DEFPUSHBUTTON | WS_TABSTOP);
    b.AddControlAtom(0x0080, IDCANCEL, L"Cancel", 254, 120, 52, 16, BS_PUSHBUTTON | WS_TABSTOP);

    DialogBoxIndirectParamW(g_dll_hinst, b.Data(), hwnd_parent, FixConfigDlgProc, 0);
}

// ============================================================================
// Plugin Lifecycle (Init / Config / Quit)
// ============================================================================

int __cdecl FixInit() {
#ifdef _WIN64
    g_plugin.description = g_plugin_desc_live;
#else
    g_plugin.description = reinterpret_cast<char*>(g_plugin_desc_live);
#endif
    HWND hwnd_wa = g_plugin.hwndParent;
    if (g_plugin.hDllInstance) {
        g_dll_hinst = g_plugin.hDllInstance;
    }
    g_hwnd_winamp.store(hwnd_wa, std::memory_order_release);
    g_ini_path = ResolveIniFilePath(hwnd_wa);
    LoadFixSettings();

    FixLog(L"FixInit() hwndParent=0x%p ini='%ls' (tree=%d titles=%d autoadd=%d)",
           hwnd_wa, g_ini_path.c_str(),
           g_settings.fix_ml_tree_freeze ? 1 : 0,
           g_settings.fix_playlist_titles ? 1 : 0,
           g_settings.fix_ml_autoadd ? 1 : 0);

    if (hwnd_wa && IsWindow(hwnd_wa)) {
        g_ipc_lib_get_wnd = SendMessageW(hwnd_wa, WM_WA_IPC,
                                         reinterpret_cast<WPARAM>("LibraryGetWnd"),
                                         IPC_REGISTER_WINAMP_IPCMESSAGE);
        g_ml_poll_ticks = 0;
        if (SetWindowSubclass(hwnd_wa, WinampSubclassProc, kWinampSubclassId, 0)) {
            g_winamp_subclassed = true;
            TryAttachMediaLibrary();
            if (!g_ml_subclassed || !g_ml_plugin_registered) {
                SetTimer(hwnd_wa, kTimerPollMl, 250, nullptr);
            }
            SchedulePlaylistUntitledHeal(hwnd_wa);
        }
    }

    return GEN_INIT_SUCCESS;
}

void __cdecl FixConfig() {
    ShowFixConfigDialog(g_plugin.hwndParent);
}

void __cdecl FixQuit() {
    FixLog(L"FixQuit()");
    HWND hwnd_wa = g_hwnd_winamp.exchange(nullptr, std::memory_order_acq_rel);
    if (hwnd_wa && IsWindow(hwnd_wa)) {
        KillTimer(hwnd_wa, kTimerPollMl);
        KillTimer(hwnd_wa, kTimerHealUntitledPl);
        KillTimer(hwnd_wa, kTimerMlCheck);
        if (g_winamp_subclassed) {
            RemoveWindowSubclass(hwnd_wa, WinampSubclassProc, kWinampSubclassId);
        }
    }
    g_winamp_subclassed = false;
    ResetPlaylistUntitledHealState();

    if (g_ml_plugin_registered && g_hwnd_ml && IsWindow(g_hwnd_ml)) {
        SendMessageW(g_hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&g_ml_plugin), ML_IPC_REMOVE_PLUGIN);
    }
    g_ml_plugin_registered = false;

    if (g_ml_subclassed && g_hwnd_ml && IsWindow(g_hwnd_ml)) {
        RemoveWindowSubclass(g_hwnd_ml, MlSubclassProc, kMlSubclassId);
    }
    g_ml_subclassed = false;
    g_hwnd_ml = nullptr;

    g_tree_expand_pending_locks = 0;
    g_in_tvn_expanding = 0;
    g_tree_unlock_posted = false;
    g_synthesizing_tree_expanded = false;
    g_tree_expand_hwnd = nullptr;

    ClearPendingStandaloneTrack();
    g_fallback_needs_playcount_norm.clear();
    g_known_library_initialized = false;
    g_known_library_hashes.clear();
    g_recently_removed_norms.clear();
    g_last_playing_filew_norm.clear();
    g_last_playing_filew_tick = 0;
    g_last_notify_played_norm.clear();
    g_last_notify_played_tick = 0;
    g_last_ml_refresh_tick = 0;
    g_startup_snapshot_done = false;
    g_in_ml_update = false;
    g_ml_check_ticks_remaining = 0;
    g_ml_check_posted.store(false, std::memory_order_release);
    g_ml_check_followups_requested.store(false, std::memory_order_release);
}

#ifdef _WIN64
void UpdateX64InitDescriptionFromModuleName() {
    if (!g_dll_hinst) return;
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(g_dll_hinst, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;
    std::wstring fname(buf, n);
    size_t slash = fname.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        fname = fname.substr(slash + 1);
    }
    if (!fname.empty() && fname.size() < 80) {
        _snwprintf_s(g_plugin_desc_init, _countof(g_plugin_desc_init), _TRUNCATE,
                     L"wacup(%ls) %ls", fname.c_str(), kPluginDisplayDesc);
    }
}
#endif

} // namespace

extern "C" {

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        g_dll_hinst = hinstDLL;
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

#ifdef _WIN64
__declspec(dllexport) WacupGenPluginX64* __cdecl winampGetGeneralPurposePlugin() {
    UpdateX64InitDescriptionFromModuleName();
    return &g_plugin;
}
#else
__declspec(dllexport) winampGeneralPurposePlugin* __cdecl winampGetGeneralPurposePlugin() {
    return &g_plugin;
}
#endif

__declspec(dllexport) int __cdecl winampUninstallPlugin(HINSTANCE, HWND, int) {
    return GEN_PLUGIN_UNINSTALL_REBOOT;
}

} // extern "C"
