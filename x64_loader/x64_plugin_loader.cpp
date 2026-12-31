#include "pe_inspector.h"
#include "../sdk/Winamp/wa_ipc.h"

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <winver.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#ifndef GPPHDR_VER_U
#define GPPHDR_VER_U 0x11
#endif

#ifndef GPPHDR_VER_WACUP
#define GPPHDR_VER_WACUP 0x12
#endif

#ifndef GEN_INIT_SUCCESS
#define GEN_INIT_SUCCESS 0
#endif

#ifndef GEN_PLUGIN_UNINSTALL_REBOOT
#define GEN_PLUGIN_UNINSTALL_REBOOT 0x0
#endif

#ifndef IPC_GETINIFILEW
#define IPC_GETINIFILEW 1334
#endif

#ifndef IPC_GETPLUGINDIRECTORYW
#define IPC_GETPLUGINDIRECTORYW 1335
#endif

namespace {

using namespace x64loader;

// Verified against WACUP x64 Winamp.dll (0x1800D05CF..0x1800D0660):
// Winamp.dll populates host/service/internal pointers up to +0x78; allocate 0x100 bytes with zero padding.
struct WacupGenPluginX64 {
    int version;              // +0x00: 0x10 (ANSI), 0x11 (UTF-16), 0x12 (WACUP)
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

// Minimal layout of WACUP x64 In_Module (verified against Winamp.dll x64) for FileExtensions normalization.
struct WacupInModuleX64View {
    int version;                  // +0x00
    unsigned int wacup_flags;     // +0x04
    void* description;            // +0x08
    HWND hMainWindow;             // +0x10
    HINSTANCE hDllInstance;       // +0x18
    void* FileExtensions;         // +0x20 (WACUP x64 unconditionally parses this as UTF-16LE wchar_t*)
    unsigned char pad[0xC8];      // +0x28..+0xEF
    void (__cdecl *PreUpdateExts)(); // +0xF0
};

static_assert(offsetof(WacupInModuleX64View, FileExtensions) == 0x20, "x64 In_Module::FileExtensions offset");
static_assert(offsetof(WacupInModuleX64View, PreUpdateExts) == 0xF0, "x64 In_Module::PreUpdateExts offset");

constexpr wchar_t kIniSection[] = L"x64_plugin_loader";
constexpr wchar_t kIniDisabledSection[] = L"x64_plugin_loader_disabled";
constexpr UINT_PTR kDeferredMlTimerId = 0x5836344D; // 'X64M'
constexpr int kMaxDeferredMlTicks = 40;             // up to ~6 seconds after startup

struct LoaderSettings {
    bool enabled = true;
    bool load_out = true;
    bool load_in = true;
    bool load_ml = true;
    bool load_gen = true;
    bool debug_log = false;
    std::set<std::wstring> disabled_dlls; // lowercase filenames
};

enum class PluginLoadState {
    BuiltInPreloaded,
    Loaded,
    DisabledByUser,
    DisabledByCategory,
    Skipped32Bit,
    SkippedHelperDll,
    SkippedInvalidPe,
    SkippedMlInactive,
    SkippedNoResolver,
    LoadFailed
};

struct DiscoveredPlugin {
    std::wstring filename;
    std::wstring full_path;
    PluginCategory category = PluginCategory::Unknown;
    PeArch arch = PeArch::Invalid;
    PluginLoadState state = PluginLoadState::SkippedInvalidPe;
    std::wstring detail;
};

wchar_t g_plugin_desc_init[] = L"wacup(gen_bigclock2.dll) x64 3rd-Party Plug-in Loader v1.0";
wchar_t g_plugin_desc[] = L"x64 3rd-Party Plug-in Loader v1.0";

int __cdecl LoaderInit();
void __cdecl LoaderConfig();
void __cdecl LoaderQuit();

WacupGenPluginX64 g_plugin = {
    GPPHDR_VER_WACUP,
    0u,
    g_plugin_desc_init,
    LoaderInit,
    LoaderConfig,
    LoaderQuit,
    nullptr,
    nullptr,
    {}
};

std::mutex g_state_mutex;
LoaderSettings g_settings;
std::atomic<bool> g_debug_log{false};
std::atomic<bool> g_scan_in_progress{false};
WinampLoaderFns g_loaders;
std::wstring g_ini_path;
std::wstring g_plugins_dir;
std::wstring g_self_filename_lower = L"gen_bigclock2.dll";
std::vector<DiscoveredPlugin> g_discovered;
std::set<std::wstring> g_loaded_by_us; // lowercase filenames loaded by this loader
std::unordered_map<void*, std::vector<wchar_t>> g_converted_ext_buffers; // deduplicated per In_Module*, pointer-stable nodes
bool g_module_pinned = false;
int g_deferred_ml_ticks = 0;
bool g_deferred_ml_armed = false;

struct ScanReentrancyGuard {
    bool acquired = false;
    ScanReentrancyGuard() {
        bool expected = false;
        acquired = g_scan_in_progress.compare_exchange_strong(
            expected, true, std::memory_order_acq_rel);
    }
    ~ScanReentrancyGuard() {
        if (acquired) {
            g_scan_in_progress.store(false, std::memory_order_release);
        }
    }
    ScanReentrancyGuard(const ScanReentrancyGuard&) = delete;
    ScanReentrancyGuard& operator=(const ScanReentrancyGuard&) = delete;
};

const wchar_t* StateToString(PluginLoadState s) {
    switch (s) {
        case PluginLoadState::BuiltInPreloaded:   return L"Built-in / Preloaded";
        case PluginLoadState::Loaded:             return L"Loaded";
        case PluginLoadState::DisabledByUser:     return L"Disabled";
        case PluginLoadState::DisabledByCategory: return L"Category disabled";
        case PluginLoadState::Skipped32Bit:       return L"Skipped (32-bit x86)";
        case PluginLoadState::SkippedHelperDll:   return L"Skipped (not a plug-in)";
        case PluginLoadState::SkippedInvalidPe:   return L"Skipped (invalid DLL)";
        case PluginLoadState::SkippedMlInactive:  return L"Skipped (ML inactive)";
        case PluginLoadState::SkippedNoResolver:  return L"Skipped (resolver unavailable)";
        case PluginLoadState::LoadFailed:         return L"Failed to load";
        default:                                  return L"Unknown";
    }
}

void TraceLog(const wchar_t* fmt, ...) {
    wchar_t log_path[MAX_PATH] = {};
    DWORD env_len = GetEnvironmentVariableW(L"WACUP_X64_LOADER_LOG", log_path, MAX_PATH);
    if (env_len == 0 || env_len >= MAX_PATH) {
        if (!g_debug_log.load(std::memory_order_relaxed) || g_ini_path.empty()) {
            return;
        }
        std::wstring dir = g_ini_path;
        size_t slash = dir.find_last_of(L"\\/");
        if (slash != std::wstring::npos) {
            dir.resize(slash);
        }
        std::wstring fallback = dir + L"\\x64_plugin_loader.log";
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

    int utf8_len = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
    if (utf8_len <= 1) return;
    std::string utf8(static_cast<size_t>(utf8_len - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, line, -1, &utf8[0], utf8_len, nullptr, nullptr);

    HANDLE h = CreateFileW(log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size()), &written, nullptr);
        CloseHandle(h);
    }
}

std::wstring GetModuleFilenameLower(HMODULE hMod) {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(hMod, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L"gen_bigclock2.dll";
    std::wstring path(buf, n);
    size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        path = path.substr(slash + 1);
    }
    return ToLowerAsciiW(path);
}

std::wstring GetExeDir() {
    wchar_t buf[MAX_PATH] = {};
    DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L"";
    std::wstring path(buf, n);
    size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        path.resize(slash);
    }
    return path;
}

std::wstring ResolveIniFilePath(HWND hwndMain) {
    if (hwndMain && IsWindow(hwndMain)) {
        const wchar_t* p = reinterpret_cast<const wchar_t*>(
            SendMessageW(hwndMain, WM_WA_IPC, 0, IPC_GETINIFILEW));
        if (p && p[0]) {
            return std::wstring(p);
        }
    }
    std::wstring exe_dir = GetExeDir();
    return exe_dir.empty() ? L"winamp.ini" : (exe_dir + L"\\winamp.ini");
}

std::wstring ResolvePluginsDir(HWND hwndMain) {
    if (hwndMain && IsWindow(hwndMain)) {
        const wchar_t* p = reinterpret_cast<const wchar_t*>(
            SendMessageW(hwndMain, WM_WA_IPC, 0, IPC_GETPLUGINDIRECTORYW));
        if (p && p[0]) {
            std::wstring dir(p);
            while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) {
                dir.pop_back();
            }
            return dir;
        }
    }
    std::wstring exe_dir = GetExeDir();
    return exe_dir.empty() ? L"Plugins" : (exe_dir + L"\\Plugins");
}

void LoadLoaderSettings() {
    LoaderSettings loaded;
    if (!g_ini_path.empty()) {
        loaded.enabled = GetPrivateProfileIntW(kIniSection, L"enabled", 1, g_ini_path.c_str()) != 0;
        loaded.load_out = GetPrivateProfileIntW(kIniSection, L"load_out", 1, g_ini_path.c_str()) != 0;
        loaded.load_in = GetPrivateProfileIntW(kIniSection, L"load_in", 1, g_ini_path.c_str()) != 0;
        loaded.load_ml = GetPrivateProfileIntW(kIniSection, L"load_ml", 1, g_ini_path.c_str()) != 0;
        loaded.load_gen = GetPrivateProfileIntW(kIniSection, L"load_gen", 1, g_ini_path.c_str()) != 0;
        loaded.debug_log = GetPrivateProfileIntW(kIniSection, L"debug_log", 0, g_ini_path.c_str()) != 0;

        std::vector<wchar_t> sec_buf(32768, L'\0');
        DWORD got = GetPrivateProfileSectionW(kIniDisabledSection, sec_buf.data(),
                                              static_cast<DWORD>(sec_buf.size()), g_ini_path.c_str());
        if (got > 0) {
            const wchar_t* p = sec_buf.data();
            while (*p) {
                std::wstring entry(p);
                size_t eq = entry.find(L'=');
                if (eq != std::wstring::npos) {
                    std::wstring key = ToLowerAsciiW(entry.substr(0, eq));
                    std::wstring val = entry.substr(eq + 1);
                    if (!key.empty() && val != L"0") {
                        loaded.disabled_dlls.insert(key);
                    }
                }
                p += wcslen(p) + 1;
            }
        }
    }
    bool dbg = loaded.debug_log;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_settings = std::move(loaded);
    }
    g_debug_log.store(dbg, std::memory_order_relaxed);
}

void SaveLoaderSettings(const LoaderSettings& settings) {
    if (g_ini_path.empty()) return;

    WritePrivateProfileStringW(kIniSection, L"enabled", settings.enabled ? L"1" : L"0", g_ini_path.c_str());
    WritePrivateProfileStringW(kIniSection, L"load_out", settings.load_out ? L"1" : L"0", g_ini_path.c_str());
    WritePrivateProfileStringW(kIniSection, L"load_in", settings.load_in ? L"1" : L"0", g_ini_path.c_str());
    WritePrivateProfileStringW(kIniSection, L"load_ml", settings.load_ml ? L"1" : L"0", g_ini_path.c_str());
    WritePrivateProfileStringW(kIniSection, L"load_gen", settings.load_gen ? L"1" : L"0", g_ini_path.c_str());

    // Rewrite disabled section cleanly
    WritePrivateProfileStringW(kIniDisabledSection, nullptr, nullptr, g_ini_path.c_str());
    for (const auto& dll : settings.disabled_dlls) {
        WritePrivateProfileStringW(kIniDisabledSection, dll.c_str(), L"1", g_ini_path.c_str());
    }
}

bool IsCategoryEnabled(const LoaderSettings& settings, PluginCategory cat) {
    if (!settings.enabled) return false;
    switch (cat) {
        case PluginCategory::Output:       return settings.load_out;
        case PluginCategory::Input:        return settings.load_in;
        case PluginCategory::MediaLibrary: return settings.load_ml;
        case PluginCategory::General:      return settings.load_gen;
        default:                           return false;
    }
}

bool IsMediaLibraryActive(HWND hwndWinamp) {
    if (!hwndWinamp || !IsWindow(hwndWinamp)) return false;

    // WACUP x64 integrates gen_ml into Winamp.dll and exposes hwndLibraryParent via IPC_GETWND (wParam=4).
    HWND hwnd_ml = reinterpret_cast<HWND>(SendMessageW(hwndWinamp, WM_WA_IPC, 4, IPC_GETWND));
    if (hwnd_ml && IsWindow(hwnd_ml)) {
        return true;
    }

    // Classic Winamp / gen_ml.dll fallback via registered "LibraryGetWnd" IPC message.
    LRESULT ipc_get_ml_wnd = SendMessageW(hwndWinamp, WM_WA_IPC,
                                          reinterpret_cast<WPARAM>("LibraryGetWnd"),
                                          IPC_REGISTER_WINAMP_IPCMESSAGE);
    if (ipc_get_ml_wnd > 65536) {
        hwnd_ml = reinterpret_cast<HWND>(SendMessageW(hwndWinamp, WM_WA_IPC, 0, ipc_get_ml_wnd));
        if (hwnd_ml && IsWindow(hwnd_ml)) {
            return true;
        }
    }
    return false;
}

bool IsModuleAlreadyLoaded(const std::wstring& full_path, const std::wstring& filename) {
    if (GetModuleHandleW(full_path.c_str()) != nullptr) {
        return true;
    }
    HMODULE hByName = GetModuleHandleW(filename.c_str());
    return hByName != nullptr;
}

// Returns true if the DLL's VS_VERSION_INFO CompanyName is "WACUP" (stock WACUP plug-in).
// Stock plug-ins (including unused stock out_*.dll and disabled stock gen_*.dll) are managed by WACUP itself.
bool IsWacupBuiltInCompany(const std::wstring& full_path) {
    DWORD handle = 0;
    DWORD ver_size = GetFileVersionInfoSizeW(full_path.c_str(), &handle);
    if (ver_size == 0 || ver_size > 262144) {
        return false;
    }
    std::vector<uint8_t> buf(ver_size);
    if (!GetFileVersionInfoW(full_path.c_str(), 0, ver_size, buf.data())) {
        return false;
    }

    struct LangAndCodePage {
        WORD language;
        WORD codepage;
    };
    LangAndCodePage* trans = nullptr;
    UINT trans_bytes = 0;
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation",
                       reinterpret_cast<LPVOID*>(&trans), &trans_bytes) &&
        trans && trans_bytes >= sizeof(LangAndCodePage)) {
        UINT count = trans_bytes / sizeof(LangAndCodePage);
        for (UINT i = 0; i < count; ++i) {
            wchar_t subblock[64] = {};
            _snwprintf_s(subblock, _countof(subblock), _TRUNCATE,
                         L"\\StringFileInfo\\%04x%04x\\CompanyName",
                         trans[i].language, trans[i].codepage);
            wchar_t* company = nullptr;
            UINT chars = 0;
            if (VerQueryValueW(buf.data(), subblock, reinterpret_cast<LPVOID*>(&company), &chars) &&
                company && chars > 0 && _wcsicmp(company, L"WACUP") == 0) {
                return true;
            }
        }
    }

    // Fallback to standard US English Unicode translation block
    wchar_t* company = nullptr;
    UINT chars = 0;
    if (VerQueryValueW(buf.data(), L"\\StringFileInfo\\040904b0\\CompanyName",
                       reinterpret_cast<LPVOID*>(&company), &chars) &&
        company && chars > 0 && _wcsicmp(company, L"WACUP") == 0) {
        return true;
    }
    return false;
}

// Ensures a loaded 3rd-party x64 input plug-in's FileExtensions (+0x20) is UTF-16LE,
// because WACUP x64 unconditionally parses FileExtensions as UTF-16LE in Open file(s),
// All supported types, IPC_GET_EXTLISTW, drag-and-drop, and Preferences -> File Types.
void EnsureInputPluginFileExtensionsUtf16(const std::wstring& full_path,
                                          const std::wstring& filename,
                                          bool promote_for_dropdown,
                                          std::wstring& out_summary,
                                          bool& out_converted) {
    out_summary.clear();
    out_converted = false;

    HMODULE hMod = GetModuleHandleW(full_path.c_str());
    if (!hMod) hMod = GetModuleHandleW(filename.c_str());
    if (!hMod) return;

    using GetInModFn = WacupInModuleX64View* (__cdecl *)();
    auto fn = reinterpret_cast<GetInModFn>(GetProcAddress(hMod, "winampGetInModule2"));
    if (!fn) return;

    WacupInModuleX64View* mod = fn();
    if (!mod) return;

    if (mod->PreUpdateExts) {
        mod->PreUpdateExts();
    }
    if (mod->FileExtensions) {
        NormalizedExtList norm;
        if (!DetectAndConvertAnsiFileExtensions(mod->FileExtensions, norm)) {
            TraceLog(L"  FileExtensions unrecognized or empty for %ls", filename.c_str());
        } else {
            out_summary = norm.summary;
            if (norm.converted && !norm.wide_buf.empty()) {
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    // Pin gen_bigclock2.dll in memory once any FileExtensions buffer is patched so
                    // g_converted_ext_buffers outlives all in_*.dll plug-ins during shutdown.
                    if (!g_module_pinned) {
                        HMODULE hPinned = nullptr;
                        if (GetModuleHandleExW(
                                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                                reinterpret_cast<LPCWSTR>(&EnsureInputPluginFileExtensionsUtf16),
                                &hPinned)) {
                            g_module_pinned = true;
                        }
                    }
                    void* mod_key = static_cast<void*>(mod);
                    auto it = g_converted_ext_buffers.find(mod_key);
                    if (it != g_converted_ext_buffers.end() && it->second == norm.wide_buf) {
                        mod->FileExtensions = it->second.data();
                    } else {
                        auto& slot = g_converted_ext_buffers[mod_key];
                        slot = std::move(norm.wide_buf);
                        mod->FileExtensions = slot.data();
                    }
                }
                out_converted = true;
                TraceLog(L"  Converted narrow ANSI FileExtensions -> UTF-16LE for %ls: [%ls]",
                         filename.c_str(), out_summary.c_str());
            } else {
                TraceLog(L"  Verified UTF-16LE FileExtensions for %ls: [%ls]",
                         filename.c_str(), out_summary.c_str());
            }
        }
    }

    // Work around WACUP x64 Open file(s) dropdown cutoff (Winamp.dll stops Pass 2 at index 19)
    // by moving newly loaded 3rd-party input plug-ins from the tail of in_modules to the front.
    if (promote_for_dropdown && g_loaders.get_in_modules) {
        int count = 0;
        WinampInModuleVecX64* vec = g_loaders.get_in_modules(&count);
        if (vec && vec->begin && vec->end > vec->begin) {
            ptrdiff_t n = vec->end - vec->begin;
            if (n == count && n > 1 && vec->end[-1] == static_cast<void*>(mod)) {
                std::rotate(vec->begin, vec->end - 1, vec->end);
                TraceLog(L"  Promoted %ls to index 0 of in_modules (count=%d) for Open file(s) dropdown",
                         filename.c_str(), count);
            }
        }
    }
}

int ScanAndLoadThirdPartyPlugins(bool is_rescan);

VOID CALLBACK DeferredMlTimerProc(HWND hwnd, UINT, UINT_PTR idEvent, DWORD) {
    ++g_deferred_ml_ticks;
    if (IsMediaLibraryActive(hwnd)) {
        KillTimer(hwnd, idEvent);
        g_deferred_ml_armed = false;
        TraceLog(L"DeferredMlTimerProc: Media Library active on tick %d -> loading pending ml_*.dll", g_deferred_ml_ticks);
        ScanAndLoadThirdPartyPlugins(true);
        return;
    }
    if (g_deferred_ml_ticks >= kMaxDeferredMlTicks) {
        KillTimer(hwnd, idEvent);
        g_deferred_ml_armed = false;
        TraceLog(L"DeferredMlTimerProc: Media Library still inactive after %d ticks, giving up", g_deferred_ml_ticks);
    }
}

int ScanAndLoadThirdPartyPlugins(bool is_rescan) {
    ScanReentrancyGuard scan_guard;
    if (!scan_guard.acquired) {
        TraceLog(L"ScanAndLoadThirdPartyPlugins(rescan=%d): skipped (scan already in progress)",
                 is_rescan ? 1 : 0);
        return 0;
    }

    int newly_loaded = 0;

    if (g_plugins_dir.empty()) {
        return 0;
    }

    LoaderSettings settings_snap;
    std::set<std::wstring> loaded_snap;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        settings_snap = g_settings;
        loaded_snap = g_loaded_by_us;
    }

    // Snapshot filenames in Plugins directory
    std::vector<std::wstring> dll_names;
    WIN32_FIND_DATAW fd = {};
    std::wstring pattern = g_plugins_dir + L"\\*.dll";
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
            dll_names.emplace_back(fd.cFileName);
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }

    std::sort(dll_names.begin(), dll_names.end(), [](const std::wstring& a, const std::wstring& b) {
        return _wcsicmp(a.c_str(), b.c_str()) < 0;
    });

    // Load in strict dependency order: Output -> Input -> Media Library -> General
    const PluginCategory kOrder[] = {
        PluginCategory::Output,
        PluginCategory::Input,
        PluginCategory::MediaLibrary,
        PluginCategory::General
    };

    const bool ml_active = IsMediaLibraryActive(g_plugin.hwndParent);
    bool has_pending_ml = false;
    std::vector<DiscoveredPlugin> results;

    TraceLog(L"ScanAndLoadThirdPartyPlugins(rescan=%d) dir='%ls' candidates=%zu ml_active=%d",
             is_rescan ? 1 : 0, g_plugins_dir.c_str(), dll_names.size(), ml_active ? 1 : 0);

    for (PluginCategory cat : kOrder) {
        for (const auto& name : dll_names) {
            if (ClassifyByFilename(name) != cat) continue;

            std::wstring lower_name = ToLowerAsciiW(name);
            if (lower_name == g_self_filename_lower) continue;

            DiscoveredPlugin item;
            item.filename = name;
            item.full_path = g_plugins_dir + L"\\" + name;
            item.category = cat;

            if (IsModuleAlreadyLoaded(item.full_path, item.filename)) {
                item.arch = PeArch::X64;
                if (loaded_snap.count(lower_name) != 0) {
                    item.state = PluginLoadState::Loaded;
                    item.detail = L"Loaded by x64 loader";
                    if (cat == PluginCategory::Input) {
                        std::wstring ext_summary;
                        bool converted = false;
                        EnsureInputPluginFileExtensionsUtf16(item.full_path, item.filename, false, ext_summary, converted);
                        if (!ext_summary.empty()) {
                            item.detail = L"[" + ext_summary + L"]";
                            if (converted) item.detail += L" (ANSI->UTF-16)";
                        }
                    }
                } else {
                    item.state = PluginLoadState::BuiltInPreloaded;
                    item.detail = L"Loaded by WACUP";
                }
                results.push_back(std::move(item));
                continue;
            }

            if (IsWacupBuiltInCompany(item.full_path)) {
                item.arch = PeArch::X64;
                item.state = PluginLoadState::BuiltInPreloaded;
                item.detail = L"Built-in WACUP plug-in (managed by WACUP)";
                results.push_back(std::move(item));
                continue;
            }

            PeInspectionResult pe = InspectPluginPeFile(item.full_path);
            item.arch = pe.arch;

            if (!pe.valid || !pe.is_dll) {
                item.state = PluginLoadState::SkippedInvalidPe;
                item.detail = L"Not a valid PE DLL";
                TraceLog(L"  SKIP invalid PE: %ls", name.c_str());
                results.push_back(std::move(item));
                continue;
            }

            if (pe.arch == PeArch::X86) {
                item.state = PluginLoadState::Skipped32Bit;
                item.detail = L"32-bit x86 plug-in cannot run in 64-bit WACUP";
                TraceLog(L"  SKIP 32-bit x86 DLL: %ls", name.c_str());
                results.push_back(std::move(item));
                continue;
            }

            if (pe.arch != PeArch::X64) {
                item.state = PluginLoadState::SkippedInvalidPe;
                item.detail = L"Unsupported CPU architecture";
                results.push_back(std::move(item));
                continue;
            }

            if (!HasExpectedExportForCategory(pe, cat)) {
                item.state = PluginLoadState::SkippedHelperDll;
                item.detail = L"Missing standard Winamp plug-in export";
                TraceLog(L"  SKIP helper DLL (no plugin export): %ls", name.c_str());
                results.push_back(std::move(item));
                continue;
            }

            if (settings_snap.disabled_dlls.count(lower_name) != 0) {
                item.state = PluginLoadState::DisabledByUser;
                item.detail = L"Disabled in x64 Loader settings";
                TraceLog(L"  SKIP disabled by user: %ls", name.c_str());
                results.push_back(std::move(item));
                continue;
            }

            if (!IsCategoryEnabled(settings_snap, cat)) {
                item.state = PluginLoadState::DisabledByCategory;
                item.detail = L"Category disabled in settings";
                TraceLog(L"  SKIP category disabled: %ls", name.c_str());
                results.push_back(std::move(item));
                continue;
            }

            if (cat == PluginCategory::MediaLibrary && !ml_active) {
                item.state = PluginLoadState::SkippedMlInactive;
                item.detail = L"Waiting for Media Library window";
                has_pending_ml = true;
                TraceLog(L"  DEFER ML (window not active yet): %ls", name.c_str());
                results.push_back(std::move(item));
                continue;
            }

            bool ok = false;
            bool has_resolver = false;

            switch (cat) {
                case PluginCategory::Output:
                    if (g_loaders.load_out) {
                        has_resolver = true;
                        TraceLog(L"  LOAD out: %ls", name.c_str());
                        ok = g_loaders.load_out(name.c_str(), nullptr, nullptr);
                    }
                    break;
                case PluginCategory::Input:
                    if (g_loaders.load_in) {
                        has_resolver = true;
                        TraceLog(L"  LOAD in: %ls", name.c_str());
                        ok = g_loaders.load_in(name.c_str(), nullptr, 0, nullptr);
                    }
                    break;
                case PluginCategory::MediaLibrary:
                    if (g_loaders.load_ml) {
                        has_resolver = true;
                        TraceLog(L"  LOAD ml: %ls", name.c_str());
                        ok = g_loaders.load_ml(name.c_str(), 0, nullptr, nullptr);
                    }
                    break;
                case PluginCategory::General:
                    if (g_loaders.load_gen) {
                        has_resolver = true;
                        TraceLog(L"  LOAD gen: %ls", name.c_str());
                        ok = g_loaders.load_gen(name.c_str(), nullptr, 0, nullptr);
                    }
                    break;
                default:
                    break;
            }

            if (!has_resolver) {
                item.state = PluginLoadState::SkippedNoResolver;
                item.detail = L"Winamp.dll loader routine not resolved";
                TraceLog(L"  SKIP no resolver for %ls", name.c_str());
            } else if (ok) {
                item.state = PluginLoadState::Loaded;
                item.detail = L"Loaded by x64 loader";
                loaded_snap.insert(lower_name);
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    g_loaded_by_us.insert(lower_name);
                }
                ++newly_loaded;
                TraceLog(L"  OK loaded: %ls", name.c_str());
                if (cat == PluginCategory::Input) {
                    std::wstring ext_summary;
                    bool converted = false;
                    // Only rotate Winamp.dll's in_modules during single-threaded startup (!is_rescan)
                    EnsureInputPluginFileExtensionsUtf16(item.full_path, item.filename, !is_rescan, ext_summary, converted);
                    if (!ext_summary.empty()) {
                        item.detail = L"[" + ext_summary + L"]";
                        if (converted) item.detail += L" (ANSI->UTF-16)";
                    }
                }
            } else {
                item.state = PluginLoadState::LoadFailed;
                item.detail = L"Rejected by WACUP or Init() returned failure";
                TraceLog(L"  FAIL load: %ls", name.c_str());
            }

            results.push_back(std::move(item));
        }
    }

    size_t total_loaded_by_us = 0;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        g_discovered = std::move(results);
        total_loaded_by_us = g_loaded_by_us.size();
    }

    if (has_pending_ml && !g_deferred_ml_armed && g_plugin.hwndParent && IsWindow(g_plugin.hwndParent)) {
        g_deferred_ml_ticks = 0;
        if (SetTimer(g_plugin.hwndParent, kDeferredMlTimerId, 150, DeferredMlTimerProc) != 0) {
            g_deferred_ml_armed = true;
            TraceLog(L"Armed deferred ML load timer (150ms)");
        }
    }

    TraceLog(L"ScanAndLoadThirdPartyPlugins complete: newly_loaded=%d total_loaded_by_us=%zu",
             newly_loaded, total_loaded_by_us);
    return newly_loaded;
}

// ---------- In-memory Win32 Config Dialog ----------

constexpr int kIdStatusText   = 1001;
constexpr int kIdChkIn        = 1002;
constexpr int kIdChkGen       = 1003;
constexpr int kIdChkOut       = 1004;
constexpr int kIdChkMl        = 1005;
constexpr int kIdListPlugins  = 1006;
constexpr int kIdBtnToggle    = 1007;
constexpr int kIdBtnRescan    = 1008;
constexpr int kIdBtnOpenDir   = 1009;
constexpr int kIdNoteText     = 1010;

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
        AppendDword(0); // exStyle
        AppendWord(0);  // cdit (patched later)
        AppendWord(static_cast<uint16_t>(x));
        AppendWord(static_cast<uint16_t>(y));
        AppendWord(static_cast<uint16_t>(cx));
        AppendWord(static_cast<uint16_t>(cy));
        AppendWord(0); // menu
        AppendWord(0); // class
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
        AppendWord(0); // creation data
        IncrementItemCount();
    }
    void AddControlClass(const wchar_t* cls, uint16_t id, const wchar_t* text,
                         short x, short y, short cx, short cy, DWORD style, DWORD ex_style = 0) {
        AlignDword();
        AppendDword(style | WS_CHILD | WS_VISIBLE);
        AppendDword(ex_style);
        AppendWord(static_cast<uint16_t>(x));
        AppendWord(static_cast<uint16_t>(y));
        AppendWord(static_cast<uint16_t>(cx));
        AppendWord(static_cast<uint16_t>(cy));
        AppendWord(id);
        AppendWStr(cls);
        AppendWStr(text);
        AppendWord(0); // creation data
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

void RefreshConfigDialog(HWND hwndDlg) {
    std::vector<DiscoveredPlugin> snapshot;
    LoaderSettings settings_snap;
    {
        std::lock_guard<std::mutex> lock(g_state_mutex);
        snapshot = g_discovered;
        settings_snap = g_settings;
    }

    int loaded_cnt = 0;
    int skipped32_cnt = 0;
    for (const auto& item : snapshot) {
        if (item.state == PluginLoadState::Loaded) ++loaded_cnt;
        if (item.state == PluginLoadState::Skipped32Bit) ++skipped32_cnt;
    }

    wchar_t status[512] = {};
    _snwprintf_s(status, _countof(status), _TRUNCATE,
                 L"Resolvers: IN=%ls  GEN=%ls  OUT=%ls  ML=%ls   |   3rd-party loaded: %d   (32-bit skipped: %d)",
                 g_loaders.load_in ? L"OK" : L"ERR",
                 g_loaders.load_gen ? L"OK" : L"ERR",
                 g_loaders.load_out ? L"OK" : L"ERR",
                 g_loaders.load_ml ? L"OK" : L"ERR",
                 loaded_cnt, skipped32_cnt);
    SetDlgItemTextW(hwndDlg, kIdStatusText, status);

    CheckDlgButton(hwndDlg, kIdChkIn, settings_snap.load_in ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwndDlg, kIdChkGen, settings_snap.load_gen ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwndDlg, kIdChkOut, settings_snap.load_out ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(hwndDlg, kIdChkMl, settings_snap.load_ml ? BST_CHECKED : BST_UNCHECKED);

    HWND hList = GetDlgItem(hwndDlg, kIdListPlugins);
    if (!hList) return;

    ListView_DeleteAllItems(hList);
    int row = 0;
    for (const auto& item : snapshot) {
        // Show all third-party & skipped items; hide stock built-in WACUP plugins to keep the list clean.
        if (item.state == PluginLoadState::BuiltInPreloaded) continue;

        std::wstring lower_name = ToLowerAsciiW(item.filename);
        bool is_disabled = settings_snap.disabled_dlls.count(lower_name) != 0;

        LVITEMW lvi = {};
        lvi.mask = LVIF_TEXT;
        lvi.iItem = row;
        lvi.pszText = const_cast<wchar_t*>(item.filename.c_str());
        ListView_InsertItem(hList, &lvi);

        ListView_SetItemText(hList, row, 1, const_cast<wchar_t*>(CategoryDisplayName(item.category)));
        ListView_SetItemText(hList, row, 2, const_cast<wchar_t*>(ArchDisplayName(item.arch)));

        std::wstring st_text = StateToString(item.state);
        if (item.state == PluginLoadState::Loaded && !item.detail.empty() && item.detail[0] == L'[') {
            st_text += L" ";
            st_text += item.detail;
        }
        if (is_disabled && item.state == PluginLoadState::Loaded) {
            st_text = L"Loaded (disabled on next restart)";
        }
        ListView_SetItemText(hList, row, 3, const_cast<wchar_t*>(st_text.c_str()));
        ++row;
    }

    if (row == 0) {
        LVITEMW lvi = {};
        lvi.mask = LVIF_TEXT;
        lvi.iItem = 0;
        lvi.pszText = const_cast<wchar_t*>(L"(No 3rd-party DLLs found in Plugins folder)");
        ListView_InsertItem(hList, &lvi);
    }
}

INT_PTR CALLBACK ConfigDlgProc(HWND hwndDlg, UINT msg, WPARAM wParam, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG: {
            HWND hList = GetDlgItem(hwndDlg, kIdListPlugins);
            if (hList) {
                ListView_SetExtendedListViewStyle(hList, LVS_EX_FULLROWSELECT | LVS_EX_GRIDLINES);
                LVCOLUMNW col = {};
                col.mask = LVCF_TEXT | LVCF_WIDTH;

                col.pszText = const_cast<wchar_t*>(L"Plug-in DLL");
                col.cx = 175;
                ListView_InsertColumn(hList, 0, &col);

                col.pszText = const_cast<wchar_t*>(L"Type");
                col.cx = 85;
                ListView_InsertColumn(hList, 1, &col);

                col.pszText = const_cast<wchar_t*>(L"Arch");
                col.cx = 75;
                ListView_InsertColumn(hList, 2, &col);

                col.pszText = const_cast<wchar_t*>(L"Status");
                col.cx = 205;
                ListView_InsertColumn(hList, 3, &col);
            }
            RefreshConfigDialog(hwndDlg);
            return TRUE;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == kIdChkIn || id == kIdChkGen || id == kIdChkOut || id == kIdChkMl) {
                LoaderSettings settings_snap;
                {
                    std::lock_guard<std::mutex> lock(g_state_mutex);
                    g_settings.load_in = IsDlgButtonChecked(hwndDlg, kIdChkIn) == BST_CHECKED;
                    g_settings.load_gen = IsDlgButtonChecked(hwndDlg, kIdChkGen) == BST_CHECKED;
                    g_settings.load_out = IsDlgButtonChecked(hwndDlg, kIdChkOut) == BST_CHECKED;
                    g_settings.load_ml = IsDlgButtonChecked(hwndDlg, kIdChkMl) == BST_CHECKED;
                    settings_snap = g_settings;
                }
                SaveLoaderSettings(settings_snap);
                return TRUE;
            }
            if (id == kIdBtnToggle) {
                HWND hList = GetDlgItem(hwndDlg, kIdListPlugins);
                int sel = hList ? ListView_GetNextItem(hList, -1, LVNI_SELECTED) : -1;
                if (sel >= 0) {
                    wchar_t dll_buf[MAX_PATH] = {};
                    ListView_GetItemText(hList, sel, 0, dll_buf, MAX_PATH);
                    std::wstring lower_name = ToLowerAsciiW(dll_buf);
                    if (EndsWithInsensitiveW(lower_name, L".dll")) {
                        LoaderSettings settings_snap;
                        {
                            std::lock_guard<std::mutex> lock(g_state_mutex);
                            if (g_settings.disabled_dlls.count(lower_name) != 0) {
                                g_settings.disabled_dlls.erase(lower_name);
                            } else {
                                g_settings.disabled_dlls.insert(lower_name);
                            }
                            settings_snap = g_settings;
                        }
                        SaveLoaderSettings(settings_snap);
                        RefreshConfigDialog(hwndDlg);
                    }
                }
                return TRUE;
            }
            if (id == kIdBtnRescan) {
                int added = ScanAndLoadThirdPartyPlugins(true);
                RefreshConfigDialog(hwndDlg);
                wchar_t msg_buf[160] = {};
                _snwprintf_s(msg_buf, _countof(msg_buf), _TRUNCATE,
                             L"Scan complete. Newly loaded 3rd-party x64 plug-ins: %d.", added);
                MessageBoxW(hwndDlg, msg_buf, L"x64 3rd-Party Plug-in Loader", MB_OK | MB_ICONINFORMATION);
                return TRUE;
            }
            if (id == kIdBtnOpenDir) {
                if (!g_plugins_dir.empty()) {
                    ShellExecuteW(hwndDlg, L"open", g_plugins_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                }
                return TRUE;
            }
            if (id == IDOK || id == IDCANCEL) {
                EndDialog(hwndDlg, id);
                return TRUE;
            }
            break;
        }
        case WM_CLOSE:
            EndDialog(hwndDlg, IDCANCEL);
            return TRUE;
    }
    return FALSE;
}

void ShowLoaderConfigDialog(HWND hwndParent) {
    INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_LISTVIEW_CLASSES };
    InitCommonControlsEx(&icc);

    DlgTemplateBuilder b;
    b.BeginDialog(L"WACUP x64 3rd-Party Plug-in Loader", 0, 0, 345, 225,
                  DS_MODALFRAME | DS_CENTER | DS_SETFONT | WS_POPUP | WS_CAPTION | WS_SYSMENU);

    b.AddControlAtom(0x0082, kIdStatusText, L"", 8, 8, 329, 12, SS_LEFT);

    b.AddControlAtom(0x0080, kIdChkIn, L"Input (in_*.dll)", 8, 24, 72, 12, BS_AUTOCHECKBOX | WS_TABSTOP);
    b.AddControlAtom(0x0080, kIdChkGen, L"General (gen_*.dll)", 84, 24, 82, 12, BS_AUTOCHECKBOX | WS_TABSTOP);
    b.AddControlAtom(0x0080, kIdChkOut, L"Output (out_*.dll)", 170, 24, 78, 12, BS_AUTOCHECKBOX | WS_TABSTOP);
    b.AddControlAtom(0x0080, kIdChkMl, L"Media Library (ml_*.dll)", 252, 24, 88, 12, BS_AUTOCHECKBOX | WS_TABSTOP);

    b.AddControlClass(L"SysListView32", kIdListPlugins, L"", 8, 42, 329, 134,
                      LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_BORDER | WS_TABSTOP,
                      WS_EX_CLIENTEDGE);

    b.AddControlAtom(0x0082, kIdNoteText,
                     L"Loads native 64-bit third-party plug-ins (dsp_*.dll and vis_*.dll work natively; 32-bit x86 DLLs are skipped).",
                     8, 181, 329, 14, SS_LEFT);

    b.AddControlAtom(0x0080, kIdBtnToggle, L"Enable / Disable", 8, 201, 74, 16, BS_PUSHBUTTON | WS_TABSTOP);
    b.AddControlAtom(0x0080, kIdBtnRescan, L"Scan && Load Now", 86, 201, 78, 16, BS_PUSHBUTTON | WS_TABSTOP);
    b.AddControlAtom(0x0080, kIdBtnOpenDir, L"Plugins Folder...", 168, 201, 76, 16, BS_PUSHBUTTON | WS_TABSTOP);
    b.AddControlAtom(0x0080, IDOK, L"Close", 281, 201, 56, 16, BS_DEFPUSHBUTTON | WS_TABSTOP);

    DialogBoxIndirectParamW(g_plugin.hDllInstance, b.Data(), hwndParent, ConfigDlgProc, 0);
}

int __cdecl LoaderInit() {
    g_plugin.description = g_plugin_desc;
    g_self_filename_lower = GetModuleFilenameLower(g_plugin.hDllInstance);
    g_ini_path = ResolveIniFilePath(g_plugin.hwndParent);
    g_plugins_dir = ResolvePluginsDir(g_plugin.hwndParent);
    LoadLoaderSettings();

    TraceLog(L"LoaderInit() self='%ls' hwndParent=0x%p ini='%ls' plugins='%ls'",
             g_self_filename_lower.c_str(), g_plugin.hwndParent,
             g_ini_path.c_str(), g_plugins_dir.c_str());

    HMODULE hWinamp = GetModuleHandleW(L"Winamp.dll");
    if (!hWinamp) {
        hWinamp = GetModuleHandleW(nullptr);
    }

    bool resolved = ResolveWinampLoaders(hWinamp, g_loaders);
    TraceLog(L"ResolveWinampLoaders(hWinamp=0x%p) -> %d (IN=0x%X[%d] GEN=0x%X[%d] OUT=0x%X[%d] ML=0x%X[%d])",
             hWinamp, resolved ? 1 : 0,
             g_loaders.rva_in, g_loaders.match_count_in,
             g_loaders.rva_gen, g_loaders.match_count_gen,
             g_loaders.rva_out, g_loaders.match_count_out,
             g_loaders.rva_ml, g_loaders.match_count_ml);

    if (resolved) {
        ScanAndLoadThirdPartyPlugins(false);
    }

    return GEN_INIT_SUCCESS;
}

void __cdecl LoaderConfig() {
    ShowLoaderConfigDialog(g_plugin.hwndParent);
}

void __cdecl LoaderQuit() {
    TraceLog(L"LoaderQuit()");
    if (g_deferred_ml_armed && g_plugin.hwndParent && IsWindow(g_plugin.hwndParent)) {
        KillTimer(g_plugin.hwndParent, kDeferredMlTimerId);
        g_deferred_ml_armed = false;
    }
    // Do NOT unload plugins here: Winamp.dll owns their module handles and calls Quit()/FreeLibrary()
    // via its native plugin vectors during shutdown.
    std::lock_guard<std::mutex> lock(g_state_mutex);
    g_discovered.clear();
    g_loaded_by_us.clear();
    // Keep g_converted_ext_buffers alive until DLL_PROCESS_DETACH in case Winamp queries
    // an input plugin's FileExtensions during late shutdown.
}

} // namespace

extern "C" {

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
    }
    return TRUE;
}

__declspec(dllexport) WacupGenPluginX64* __cdecl winampGetGeneralPurposePlugin() {
    return &g_plugin;
}

__declspec(dllexport) int __cdecl winampUninstallPlugin(HINSTANCE, HWND, int) {
    return GEN_PLUGIN_UNINSTALL_REBOOT;
}

} // extern "C"
