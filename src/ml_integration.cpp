#include "ml_integration.h"
#include "audio_source.h"
#include "cue_parser.h"
#include "debug_log.h"
#include "dialogs.h"

#include "../sdk/Winamp/wa_ipc.h"
#include "../sdk/gen_ml/ml.h"

#include <commdlg.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#ifndef _WIN64
static_assert(sizeof(itemRecordW) == 128, "itemRecordW must be 128 bytes on x86");
#endif

namespace cuesheet {

namespace {

constexpr UINT WM_APP_ML_CMD = WM_APP + 0x4356;

HWND g_hwnd_winamp = nullptr;
HWND g_hwnd_ml = nullptr;
HINSTANCE g_hinst = nullptr;
WNDPROC g_orig_ml_wndproc = nullptr;
HHOOK g_callwnd_hook = nullptr;
std::atomic<bool> g_cmd_pending{false};
bool g_menus_installed = false;
bool g_ml_plugin_registered = false;

LRESULT g_ipc_lib_get_wnd = 0;
LRESULT g_ipc_lib_get_hmenu = 0;
LRESULT g_ipc_import_cue_ml = 0;

std::vector<HMENU> g_hooked_menus;
std::vector<std::wstring> g_pending_auto_imports;

// Unique user32 tokens for ML Send-To items
constexpr intptr_t kSendToPlaylistToken = 0x43554501;
constexpr intptr_t kSendToLocalLibToken = 0x43554502;

std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return "";
    int needed = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return "";
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), &out[0], needed, nullptr, nullptr);
    return out;
}

std::wstring AnsiToWide(const char* s) {
    if (!s || !s[0]) return L"";
    int needed = MultiByteToWideChar(CP_ACP, 0, s, -1, nullptr, 0);
    if (needed <= 1) return L"";
    std::wstring out(static_cast<size_t>(needed - 1), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s, -1, &out[0], needed - 1);
    return out;
}

std::wstring BuildPlaylistName(const CueSheet& sheet) {
    if (!sheet.performer.empty() && !sheet.title.empty()) {
        return sheet.performer + L" - " + sheet.title;
    }
    if (!sheet.title.empty()) {
        return sheet.title;
    }
    std::wstring fname = GetFileNameOfPath(sheet.cue_path);
    if (fname.size() > 4 && _wcsicmp(fname.c_str() + fname.size() - 4, L".cue") == 0) {
        fname.resize(fname.size() - 4);
    }
    return fname.empty() ? L"CUE Playlist" : fname;
}

bool WriteTempM3u8ForCue(const CueSheet& sheet, bool stop_pregap,
                         std::wstring& out_m3u8_path, int& out_total_sec) {
    out_m3u8_path.clear();
    out_total_sec = 0;

    wchar_t temp_dir[MAX_PATH] = {};
    DWORD n = GetTempPathW(MAX_PATH, temp_dir);
    if (n == 0 || n >= MAX_PATH) {
        return false;
    }

    wchar_t temp_file[MAX_PATH] = {};
    wsprintfW(temp_file, L"%lswacup_cue_ml_%lu_%lu.m3u8",
              temp_dir, GetCurrentProcessId(), GetTickCount());

    std::string content;
    content.reserve(sheet.tracks.size() * 256);
    // UTF-8 BOM + EXTM3U header (ensures Unicode filenames/titles parse cleanly)
    content.append("\xEF\xBB\xBF#EXTM3U\r\n");

    int64_t total_ms = 0;
    for (const auto& tr : sheet.tracks) {
        int64_t ms = ComputeTrackDurationMs(sheet, tr, stop_pregap);
        int sec = (ms > 0) ? static_cast<int>(ms / 1000) : -1;
        if (ms > 0) total_ms += ms;

        std::wstring disp = FormatTrackDisplayTitle(sheet, tr);
        std::wstring uri = MakeCueTrackUri(sheet.cue_path, tr.number);

        char hdr[64];
        wsprintfA(hdr, "#EXTINF:%d,", sec);
        content.append(hdr);
        content.append(WideToUtf8(disp));
        content.append("\r\n");
        content.append(WideToUtf8(uri));
        content.append("\r\n");
    }

    HANDLE h = CreateFileW(temp_file, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD written = 0;
    BOOL ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(h);

    if (!ok || written != static_cast<DWORD>(content.size())) {
        DeleteFileW(temp_file);
        return false;
    }

    out_m3u8_path = temp_file;
    out_total_sec = static_cast<int>(total_ms / 1000);
    return true;
}

bool PlaylistExistsInMediaLibrary(HWND hwnd_ml, const std::wstring& playlist_name) {
    if (!hwnd_ml || !IsWindow(hwnd_ml)) return false;
    LRESULT cnt = SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_PLAYLIST_COUNT);
    if (cnt <= 0) return false;

    for (size_t i = 0; i < static_cast<size_t>(cnt); ++i) {
        mlPlaylistInfo info = {};
        info.size = sizeof(info);
        info.playlistNum = i;
        if (SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&info), ML_IPC_PLAYLIST_INFO) == 1) {
            if (_wcsicmp(info.playlistName, playlist_name.c_str()) == 0) {
                return true;
            }
        }
    }
    return false;
}

int ParseYearInt(const std::wstring& s) {
    if (s.empty()) return -1;
    int y = _wtoi(s.c_str());
    return (y > 0 && y < 10000) ? y : -1;
}

int ParsePositiveIntOrNeg1(const std::wstring& s) {
    if (s.empty()) return -1;
    int v = _wtoi(s.c_str());
    return (v > 0) ? v : -1;
}

__time64_t FileTimeToUnixTime64(uint64_t ft100ns) {
    // 11644473600 seconds between 1601-01-01 and 1970-01-01
    constexpr uint64_t kEpochDiff = 116444736000000000ULL;
    if (ft100ns <= kEpochDiff) return -1;
    return static_cast<__time64_t>((ft100ns - kEpochDiff) / 10000000ULL);
}

void AppendMenuItemsToMenu(HMENU hmenu, const wchar_t* label) {
    if (!hmenu || !IsMenu(hmenu)) return;
    for (HMENU existing : g_hooked_menus) {
        if (existing == hmenu) return;
    }

    // Avoid duplicating if already present
    MENUITEMINFOW check = {};
    check.cbSize = sizeof(check);
    check.fMask = MIIM_ID;
    if (GetMenuItemInfoW(hmenu, kCmdImportCueToMlPlaylist, FALSE, &check)) {
        g_hooked_menus.push_back(hmenu);
        return;
    }

    int count_before = GetMenuItemCount(hmenu);
    std::wstring existing_items;
    for (int i = 0; i < count_before && i < 6; ++i) {
        wchar_t text[128] = {};
        if (GetMenuStringW(hmenu, static_cast<UINT>(i), text, 128, MF_BYPOSITION) > 0) {
            if (!existing_items.empty()) existing_items += L" | ";
            existing_items += text;
        }
    }

    AppendMenuW(hmenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hmenu, MF_STRING, kCmdImportCueToMlPlaylist, L"Import CUE Playlist to Media Library...");
    AppendMenuW(hmenu, MF_STRING, kCmdAddCueToLocalLibrary, L"Add CUE Tracks to Local Library...");
    g_hooked_menus.push_back(hmenu);
    DebugLog(L"Hooked menu [%ls] HMENU=0x%p (before=%d: %ls)",
             label ? label : L"?", hmenu, count_before, existing_items.c_str());
}

void RemoveHookedMenus() {
    for (HMENU hmenu : g_hooked_menus) {
        if (hmenu && IsMenu(hmenu)) {
            DeleteMenu(hmenu, kCmdImportCueToMlPlaylist, MF_BYCOMMAND);
            DeleteMenu(hmenu, kCmdAddCueToLocalLibrary, MF_BYCOMMAND);
        }
    }
    g_hooked_menus.clear();
    g_menus_installed = false;
}

void CollectUniqueCuePathsFromFilename(const wchar_t* fn, std::vector<std::wstring>& out_cues,
                                       std::unordered_set<std::wstring>& seen) {
    if (!fn || !fn[0] || !IsAnyCueInput(fn)) return;
    std::wstring cue_path;
    int trk = 0;
    bool is_virt = false;
    if (!ParseCueUri(fn, cue_path, trk, is_virt) || cue_path.empty()) return;
    std::wstring key = NormalizePathForCompare(cue_path);
    if (seen.insert(key).second) {
        out_cues.push_back(cue_path);
    }
}

void ExtractCuePathsFromSendTo(intptr_t data_type, intptr_t data_ptr, std::vector<std::wstring>& out_cues) {
    out_cues.clear();
    if (!data_ptr) return;
    std::unordered_set<std::wstring> seen;

    if (data_type == ML_TYPE_FILENAMESW || data_type == ML_TYPE_STREAMNAMESW) {
        const wchar_t* p = reinterpret_cast<const wchar_t*>(data_ptr);
        while (*p) {
            CollectUniqueCuePathsFromFilename(p, out_cues, seen);
            p += wcslen(p) + 1;
        }
    } else if (data_type == ML_TYPE_FILENAMES || data_type == ML_TYPE_STREAMNAMES) {
        const char* p = reinterpret_cast<const char*>(data_ptr);
        while (*p) {
            std::wstring ws = AnsiToWide(p);
            CollectUniqueCuePathsFromFilename(ws.c_str(), out_cues, seen);
            p += std::strlen(p) + 1;
        }
    } else if (data_type == ML_TYPE_ITEMRECORDLISTW) {
        const auto* list = reinterpret_cast<const itemRecordListW*>(data_ptr);
        if (list->Items && list->Size > 0) {
            for (int i = 0; i < list->Size; ++i) {
                CollectUniqueCuePathsFromFilename(list->Items[i].filename, out_cues, seen);
            }
        }
    } else if (data_type == ML_TYPE_ITEMRECORDLIST) {
        const auto* list = reinterpret_cast<const itemRecordList*>(data_ptr);
        if (list->Items && list->Size > 0) {
            for (int i = 0; i < list->Size; ++i) {
                if (list->Items[i].filename) {
                    std::wstring ws = AnsiToWide(list->Items[i].filename);
                    CollectUniqueCuePathsFromFilename(ws.c_str(), out_cues, seen);
                }
            }
        }
    }
}

// Media Library plugin callback registered via ML_IPC_ADD_PLUGIN (for Send-To menu integration)
INT_PTR __cdecl CueMlPluginMessageProc(int message_type, INT_PTR param1, INT_PTR param2, INT_PTR param3) {
    if (message_type == ML_MSG_ONSENDTOBUILD) {
        if (param1 == ML_TYPE_FILENAMESW || param1 == ML_TYPE_FILENAMES ||
            param1 == ML_TYPE_STREAMNAMESW || param1 == ML_TYPE_STREAMNAMES ||
            param1 == ML_TYPE_ITEMRECORDLISTW || param1 == ML_TYPE_ITEMRECORDLIST) {
            HWND hwnd_ml = GetMediaLibraryHwnd();
            if (hwnd_ml) {
                static wchar_t s_pl_desc[] = L"Add CUE Playlist to Media Library";
                mlAddToSendToStructW s1 = {};
                s1.desc = s_pl_desc;
                s1.context = param2;
                s1.user32 = kSendToPlaylistToken;
                SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&s1), ML_IPC_ADDTOSENDTOW);

                static wchar_t s_db_desc[] = L"Add CUE Tracks to Local Library";
                mlAddToSendToStructW s2 = {};
                s2.desc = s_db_desc;
                s2.context = param2;
                s2.user32 = kSendToLocalLibToken;
                SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&s2), ML_IPC_ADDTOSENDTOW);
            }
        }
        return 0;
    }

    if (message_type == ML_MSG_ONSENDTOSELECT) {
        if (param3 == kSendToPlaylistToken || param3 == kSendToLocalLibToken) {
            std::vector<std::wstring> cues;
            ExtractCuePathsFromSendTo(param1, param2, cues);
            if (cues.empty()) {
                PromptImportCuePlaylistToMediaLibrary(g_hwnd_winamp, param3 == kSendToPlaylistToken,
                                                      param3 == kSendToLocalLibToken);
                return 1;
            }
            for (size_t i = 0; i < cues.size(); ++i) {
                bool is_last = (i + 1 == cues.size());
                if (param3 == kSendToPlaylistToken) {
                    ImportCuePlaylistToMediaLibrary(cues[i], GetSettings().ml_add_to_local_lib, is_last, false);
                } else {
                    auto sheet = GetCachedCueSheet(cues[i]);
                    if (sheet) {
                        AddCueTracksToLocalLibrary(*sheet);
                    }
                }
            }
            return 1;
        }
    }

    return 0;
}

static wchar_t g_ml_desc[] = L"CUE Sheet Media Library Helper";
winampMediaLibraryPlugin g_ml_plugin = {
    MLHDR_VER,
    reinterpret_cast<char*>(g_ml_desc),
    nullptr, // init (not called by ML_IPC_ADD_PLUGIN)
    nullptr, // quit (not called by ML_IPC_REMOVE_PLUGIN)
    CueMlPluginMessageProc,
    nullptr, // hwndWinampParent
    nullptr, // hwndLibraryParent
    nullptr, // hDllInstance
    nullptr  // service
};

LRESULT CALLBACK MlSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_COMMAND) {
        UINT cmd = LOWORD(wParam);
        if (cmd == kCmdImportCueToMlPlaylist) {
            g_cmd_pending.store(false);
            PromptImportCuePlaylistToMediaLibrary(hwnd, true, false);
            return 0;
        }
        if (cmd == kCmdAddCueToLocalLibrary) {
            g_cmd_pending.store(false);
            PromptImportCuePlaylistToMediaLibrary(hwnd, false, true);
            return 0;
        }
    }
    return CallWindowProcW(g_orig_ml_wndproc, hwnd, msg, wParam, lParam);
}

// Thread-local WH_CALLWNDPROC catches WM_COMMAND sent to child views (e.g. ml_playlists view dialog or Winamp PE)
// that do not forward unknown menu IDs back to Winamp's main window or Media Library parent window.
LRESULT CALLBACK UiThreadCallWndProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam) {
        const auto* cwp = reinterpret_cast<const CWPSTRUCT*>(lParam);
        if (cwp->message == WM_COMMAND && cwp->hwnd != g_hwnd_winamp && cwp->hwnd != g_hwnd_ml) {
            UINT cmd = LOWORD(cwp->wParam);
            if (cmd == kCmdImportCueToMlPlaylist || cmd == kCmdAddCueToLocalLibrary) {
                if (g_hwnd_winamp && IsWindow(g_hwnd_winamp) && !g_cmd_pending.exchange(true)) {
                    PostMessageW(g_hwnd_winamp, WM_APP_ML_CMD, static_cast<WPARAM>(cmd), 0);
                }
            }
        }
    }
    return CallNextHookEx(g_callwnd_hook, nCode, wParam, lParam);
}

void TryAttachMediaLibrary() {
    if (!g_hwnd_winamp || !IsWindow(g_hwnd_winamp)) return;

    HWND hwnd_ml = GetMediaLibraryHwnd();
    if (!hwnd_ml || !IsWindow(hwnd_ml)) {
        return;
    }

    if (!g_orig_ml_wndproc) {
        g_orig_ml_wndproc = reinterpret_cast<WNDPROC>(
            SetWindowLongPtrW(hwnd_ml, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(MlSubclassProc)));
        DebugLog(L"Subclassed Media Library HWND=0x%p", hwnd_ml);
    }

    if (!g_menus_installed) {
        // 1. Media Library "Library" button menu (via LibraryGetHmenu)
        if (g_ipc_lib_get_hmenu > 65536) {
            HMENU hLibMenu = reinterpret_cast<HMENU>(SendMessageW(g_hwnd_winamp, WM_WA_IPC, 0, g_ipc_lib_get_hmenu));
            if (hLibMenu && IsMenu(hLibMenu)) {
                HMENU hSub = (GetMenuItemCount(hLibMenu) == 1) ? GetSubMenu(hLibMenu, 0) : nullptr;
                if (hSub && IsMenu(hSub)) {
                    AppendMenuItemsToMenu(hSub, L"LibraryGetHmenu[0]");
                } else {
                    AppendMenuItemsToMenu(hLibMenu, L"LibraryGetHmenu");
                }
            }
        }
        // 2. Media Library File menubar (IPC_GET_HMENU param 9)
        HMENU hMlFile = reinterpret_cast<HMENU>(SendMessageW(g_hwnd_winamp, WM_WA_IPC, 9, IPC_GET_HMENU));
        if (hMlFile && IsMenu(hMlFile)) {
            AppendMenuItemsToMenu(hMlFile, L"IPC_GET_HMENU(9)");
        }
        // 3. Main Winamp File menu (IPC_GET_HMENU param 1)
        HMENU hMainFile = reinterpret_cast<HMENU>(SendMessageW(g_hwnd_winamp, WM_WA_IPC, 1, IPC_GET_HMENU));
        if (hMainFile && IsMenu(hMainFile)) {
            AppendMenuItemsToMenu(hMainFile, L"IPC_GET_HMENU(1)");
        }
        // 4. Playlist Editor File menu (IPC_GET_HMENU param 6)
        HMENU hPeFile = reinterpret_cast<HMENU>(SendMessageW(g_hwnd_winamp, WM_WA_IPC, 6, IPC_GET_HMENU));
        if (hPeFile && IsMenu(hPeFile)) {
            AppendMenuItemsToMenu(hPeFile, L"IPC_GET_HMENU(6)");
        }
        g_menus_installed = true;
    }

    if (!g_ml_plugin_registered) {
        g_ml_plugin.hwndWinampParent = g_hwnd_winamp;
        g_ml_plugin.hwndLibraryParent = hwnd_ml;
        g_ml_plugin.hDllInstance = g_hinst;
        LRESULT res = SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&g_ml_plugin), ML_IPC_ADD_PLUGIN);
        if (res == -1) {
            // Fallback per ml.h comment: retry with hDllInstance = NULL
            g_ml_plugin.hDllInstance = nullptr;
            res = SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&g_ml_plugin), ML_IPC_ADD_PLUGIN);
        }
        g_ml_plugin_registered = (res == 1);
        DebugLog(L"ML_IPC_ADD_PLUGIN result=%ld", static_cast<long>(res));
    }
}

} // namespace

HWND GetMediaLibraryHwnd() {
    if (g_hwnd_ml && IsWindow(g_hwnd_ml)) {
        return g_hwnd_ml;
    }
    if (!g_hwnd_winamp || !IsWindow(g_hwnd_winamp)) {
        return nullptr;
    }
    if (g_ipc_lib_get_wnd <= 65536) {
        g_ipc_lib_get_wnd = SendMessageW(g_hwnd_winamp, WM_WA_IPC,
                                         reinterpret_cast<WPARAM>("LibraryGetWnd"),
                                         IPC_REGISTER_WINAMP_IPCMESSAGE);
    }
    if (g_ipc_lib_get_wnd > 65536) {
        HWND h = reinterpret_cast<HWND>(SendMessageW(g_hwnd_winamp, WM_WA_IPC, 0, g_ipc_lib_get_wnd));
        if (h && IsWindow(h)) {
            g_hwnd_ml = h;
            return g_hwnd_ml;
        }
    }
    return nullptr;
}

void InitMediaLibraryIntegration(HWND hwnd_winamp, HINSTANCE hinst) {
    g_hwnd_winamp = hwnd_winamp;
    g_hinst = hinst;
    if (!hwnd_winamp || !IsWindow(hwnd_winamp)) return;

    g_ipc_lib_get_wnd = SendMessageW(hwnd_winamp, WM_WA_IPC,
                                     reinterpret_cast<WPARAM>("LibraryGetWnd"),
                                     IPC_REGISTER_WINAMP_IPCMESSAGE);
    g_ipc_lib_get_hmenu = SendMessageW(hwnd_winamp, WM_WA_IPC,
                                       reinterpret_cast<WPARAM>("LibraryGetHmenu"),
                                       IPC_REGISTER_WINAMP_IPCMESSAGE);
    g_ipc_import_cue_ml = SendMessageW(hwnd_winamp, WM_WA_IPC,
                                       reinterpret_cast<WPARAM>("in_cuesheet_import_ml_playlist"),
                                       IPC_REGISTER_WINAMP_IPCMESSAGE);
    DebugLog(L"InitMediaLibraryIntegration: LibraryGetWnd=%ld LibraryGetHmenu=%ld ImportIpc=%ld",
             static_cast<long>(g_ipc_lib_get_wnd), static_cast<long>(g_ipc_lib_get_hmenu),
             static_cast<long>(g_ipc_import_cue_ml));

    if (!g_callwnd_hook) {
        DWORD ui_tid = GetWindowThreadProcessId(hwnd_winamp, nullptr);
        if (ui_tid != 0) {
            g_callwnd_hook = SetWindowsHookExW(WH_CALLWNDPROC, UiThreadCallWndProc, nullptr, ui_tid);
        }
    }

    TryAttachMediaLibrary();
}

void FlushPendingAutoImports() {
    if (g_pending_auto_imports.empty()) return;
    if (!GetMediaLibraryHwnd()) return;
    std::vector<std::wstring> pending;
    pending.swap(g_pending_auto_imports);
    const bool also_db = GetSettings().ml_add_to_local_lib;
    for (const auto& cue_path : pending) {
        ImportCuePlaylistToMediaLibrary(cue_path, also_db, false, true);
    }
}

void PollMediaLibraryReady() {
    if (!g_menus_installed || !g_orig_ml_wndproc || !g_ml_plugin_registered) {
        TryAttachMediaLibrary();
    }
    FlushPendingAutoImports();
}

void QueueAutoImportCueToMediaLibrary(const std::wstring& cue_path) {
    if (cue_path.empty()) return;
    if (GetMediaLibraryHwnd() != nullptr) {
        ImportCuePlaylistToMediaLibrary(cue_path, GetSettings().ml_add_to_local_lib, false, true);
        return;
    }
    std::wstring key = NormalizePathForCompare(cue_path);
    for (const auto& existing : g_pending_auto_imports) {
        if (NormalizePathForCompare(existing) == key) {
            return;
        }
    }
    g_pending_auto_imports.push_back(cue_path);
    DebugLog(L"Queued auto-import for Media Library (waiting for ML init): %ls", cue_path.c_str());
}

void ShutdownMediaLibraryIntegration() {
    g_pending_auto_imports.clear();
    if (g_callwnd_hook) {
        UnhookWindowsHookEx(g_callwnd_hook);
        g_callwnd_hook = nullptr;
    }
    g_cmd_pending.store(false);

    if (g_ml_plugin_registered && g_hwnd_ml && IsWindow(g_hwnd_ml)) {
        SendMessageW(g_hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&g_ml_plugin), ML_IPC_REMOVE_PLUGIN);
    }
    g_ml_plugin_registered = false;

    RemoveHookedMenus();

    if (g_hwnd_ml && g_orig_ml_wndproc && IsWindow(g_hwnd_ml)) {
        SetWindowLongPtrW(g_hwnd_ml, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_orig_ml_wndproc));
    }
    g_orig_ml_wndproc = nullptr;
    g_hwnd_ml = nullptr;
    g_hwnd_winamp = nullptr;
}

bool HandleMediaLibraryWindowMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT& out_result) {
    if (msg == WM_COMMAND) {
        UINT cmd = LOWORD(wParam);
        if (cmd == kCmdImportCueToMlPlaylist) {
            g_cmd_pending.store(false);
            PromptImportCuePlaylistToMediaLibrary(hwnd, true, false);
            out_result = 0;
            return true;
        }
        if (cmd == kCmdAddCueToLocalLibrary) {
            g_cmd_pending.store(false);
            PromptImportCuePlaylistToMediaLibrary(hwnd, false, true);
            out_result = 0;
            return true;
        }
    }

    if (msg == WM_APP_ML_CMD) {
        if (g_cmd_pending.exchange(false)) {
            UINT cmd = static_cast<UINT>(wParam);
            if (cmd == kCmdImportCueToMlPlaylist) {
                PromptImportCuePlaylistToMediaLibrary(hwnd, true, false);
            } else if (cmd == kCmdAddCueToLocalLibrary) {
                PromptImportCuePlaylistToMediaLibrary(hwnd, false, true);
            }
        }
        out_result = 0;
        return true;
    }

    // Programmatic cross-process / in-process import via WM_COPYDATA
    if (msg == WM_COPYDATA) {
        const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
        bool match_id = cds && ((cds->dwData == kCopyDataImportCueToMl) ||
                                (g_ipc_import_cue_ml > 65536 && static_cast<LRESULT>(cds->dwData) == g_ipc_import_cue_ml));
        if (match_id && cds->lpData && cds->cbData >= sizeof(wchar_t)) {
            size_t wchars = cds->cbData / sizeof(wchar_t);
            std::wstring cue_path(reinterpret_cast<const wchar_t*>(cds->lpData), wchars);
            while (!cue_path.empty() && cue_path.back() == 0) cue_path.pop_back();
            bool ok = ImportCuePlaylistToMediaLibrary(cue_path, GetSettings().ml_add_to_local_lib, true, false);
            out_result = ok ? 1 : 0;
            return true;
        }
    }

    // In-process IPC call: SendMessage(hMain, WM_WA_IPC, (WPARAM)L"path.cue", ipc_id)
    if (msg == WM_WA_IPC && g_ipc_import_cue_ml > 65536 && lParam == g_ipc_import_cue_ml) {
        const wchar_t* cue_path = reinterpret_cast<const wchar_t*>(wParam);
        if (cue_path && cue_path[0]) {
            bool ok = ImportCuePlaylistToMediaLibrary(cue_path, GetSettings().ml_add_to_local_lib, true, false);
            out_result = ok ? 1 : 0;
            return true;
        }
    }

    return false;
}

bool AddCueTracksToLocalLibrary(const CueSheet& sheet) {
    HWND hwnd_ml = GetMediaLibraryHwnd();
    if (!hwnd_ml || !IsWindow(hwnd_ml) || sheet.tracks.empty()) {
        return false;
    }

    const bool stop_pregap = GetSettings().stop_at_pregap;
    const __time64_t now_ts = static_cast<__time64_t>(std::time(nullptr));
    const __time64_t file_ts = FileTimeToUnixTime64(sheet.file_mtime);
    const int total_tracks = static_cast<int>(sheet.tracks.size());
    const int disc_num = ParsePositiveIntOrNeg1(sheet.discnumber);
    const int total_discs = ParsePositiveIntOrNeg1(sheet.totaldiscs);

    int added = 0;
    for (const auto& tr : sheet.tracks) {
        std::wstring uri = MakeCueTrackUri(sheet.cue_path, tr.number);
        int64_t ms = ComputeTrackDurationMs(sheet, tr, stop_pregap);
        int sec = (ms > 0) ? static_cast<int>(ms / 1000) : -1;

        AudioFormatInfo fmt;
        bool has_fmt = ProbeAudioFile(tr.audio_file, fmt);
        int bitrate = has_fmt && fmt.bitrate_kbps > 0 ? fmt.bitrate_kbps : -1;
        int filesize_kb = -1;
        if (has_fmt && fmt.file_size > 0 && fmt.duration_ms > 0 && ms > 0) {
            uint64_t approx_bytes = (fmt.file_size * static_cast<uint64_t>(ms)) / static_cast<uint64_t>(fmt.duration_ms);
            filesize_kb = static_cast<int>(approx_bytes / 1024ULL);
        }

        // itemRecordW requires mutable wchar_t* pointers; copy into local buffers
        std::wstring s_fn = uri;
        std::wstring s_title = tr.title;
        std::wstring s_album = sheet.title;
        std::wstring s_artist = tr.performer;
        std::wstring s_comment = tr.comment;
        std::wstring s_genre = tr.genre;
        std::wstring s_albumartist = sheet.album_artist;
        std::wstring s_rg_alb = sheet.replaygain_album_gain;
        std::wstring s_rg_trk = tr.replaygain_track_gain;
        std::wstring s_composer = tr.songwriter;

        itemRecordW rec = {};
        rec.filename = &s_fn[0];
        rec.title = s_title.empty() ? nullptr : &s_title[0];
        rec.album = s_album.empty() ? nullptr : &s_album[0];
        rec.artist = s_artist.empty() ? nullptr : &s_artist[0];
        rec.comment = s_comment.empty() ? nullptr : &s_comment[0];
        rec.genre = s_genre.empty() ? nullptr : &s_genre[0];
        rec.albumartist = s_albumartist.empty() ? nullptr : &s_albumartist[0];
        rec.replaygain_album_gain = s_rg_alb.empty() ? nullptr : &s_rg_alb[0];
        rec.replaygain_track_gain = s_rg_trk.empty() ? nullptr : &s_rg_trk[0];
        rec.publisher = nullptr;
        rec.composer = s_composer.empty() ? nullptr : &s_composer[0];
        rec.year = ParseYearInt(tr.date);
        rec.track = tr.number;
        rec.tracks = total_tracks;
        rec.length = sec;
        rec.rating = -1;
        rec.playcount = -1;
        rec.lastplay = -1;
        rec.lastupd = now_ts;
        rec.filetime = file_ts;
        rec.filesize = filesize_kb;
        rec.bitrate = bitrate;
        rec.type = 0; // 0 = Audio
        rec.disc = disc_num;
        rec.discs = total_discs;
        rec.bpm = -1;
        rec.extended_info = nullptr;
        rec.category = nullptr;

        LRESULT r = SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&rec), ML_IPC_DB_ADDORUPDATEITEMW);
        if (r == 1) {
            ++added;
        } else if (added == 0) {
            DebugLog(L"ML_IPC_DB_ADDORUPDATEITEMW('%ls') failed: ret=%ld", uri.c_str(), static_cast<long>(r));
        }
    }

    SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_DB_SYNCDB);
    if (added > 0) {
        // Refresh the active Media Library view (e.g. Local Library -> Audio) if currently open
        HWND cur_view = GetWindow(hwnd_ml, GW_CHILD);
        while (cur_view) {
            PostMessageW(cur_view, WM_ML_CHILDIPC, 0, ML_CHILDIPC_REFRESH_SEARCH);
            cur_view = GetWindow(cur_view, GW_HWNDNEXT);
        }
    }
    DebugLog(L"AddCueTracksToLocalLibrary: added/updated %d/%d tracks for %ls",
             added, total_tracks, sheet.cue_path.c_str());
    return added > 0;
}

bool ImportCuePlaylistToMediaLibrary(const std::wstring& cue_path,
                                     bool also_add_to_local_library,
                                     bool show_and_switch,
                                     bool skip_if_duplicate) {
    if (cue_path.empty()) return false;

    PollMediaLibraryReady();
    HWND hwnd_ml = GetMediaLibraryHwnd();
    if (!hwnd_ml || !IsWindow(hwnd_ml)) {
        DebugLog(L"ImportCuePlaylistToMediaLibrary: Media Library window not available");
        return false;
    }

    auto sheet = GetCachedCueSheet(cue_path);
    if (!sheet || sheet->tracks.empty()) {
        DebugLog(L"ImportCuePlaylistToMediaLibrary: failed to parse %ls", cue_path.c_str());
        return false;
    }

    std::wstring pl_name = BuildPlaylistName(*sheet);
    if (skip_if_duplicate && PlaylistExistsInMediaLibrary(hwnd_ml, pl_name)) {
        DebugLog(L"ImportCuePlaylistToMediaLibrary: playlist '%ls' already exists, skipping", pl_name.c_str());
        if (also_add_to_local_library) {
            AddCueTracksToLocalLibrary(*sheet);
        }
        return true;
    }

    std::wstring temp_m3u8;
    int total_sec = 0;
    if (!WriteTempM3u8ForCue(*sheet, GetSettings().stop_at_pregap, temp_m3u8, total_sec)) {
        DebugLog(L"ImportCuePlaylistToMediaLibrary: failed to write temp m3u8");
        return false;
    }

    mlAddPlaylist ap = {};
    ap.size = sizeof(ap);
    ap.playlistName = pl_name.c_str();
    ap.filename = temp_m3u8.c_str();
    ap.flags = PL_FLAGS_IMPORT | (show_and_switch ? (PL_FLAG_SHOW | PL_FLAG_SWITCH) : 0);
    ap.numItems = static_cast<int>(sheet->tracks.size());
    ap.length = total_sec;

    LRESULT res = SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&ap), ML_IPC_PLAYLIST_ADD);
    DebugLog(L"ML_IPC_PLAYLIST_ADD('%ls', tracks=%d, sec=%d) -> %ld",
             pl_name.c_str(), ap.numItems, ap.length, static_cast<long>(res));

    // Delete temporary import file (ml_playlists made a managed copy due to PL_FLAGS_IMPORT)
    DeleteFileW(temp_m3u8.c_str());

    if (also_add_to_local_library) {
        AddCueTracksToLocalLibrary(*sheet);
    }

    if (show_and_switch) {
        SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_ENSURE_VISIBLE);
    }

    return true;
}

void PromptImportCuePlaylistToMediaLibrary(HWND hwnd_parent, bool import_playlist, bool db_only) {
    std::vector<wchar_t> buf(32768, 0);

    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_parent ? hwnd_parent : g_hwnd_winamp;
    ofn.lpstrFilter = L"CUE Sheet Files (*.cue)\0*.cue\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.lpstrTitle = db_only ? L"Add CUE Sheet Tracks to Local Library"
                             : L"Import CUE Sheet Playlist to Media Library";
    ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_ALLOWMULTISELECT | OFN_HIDEREADONLY;

    if (!GetOpenFileNameW(&ofn)) {
        return;
    }

    std::vector<std::wstring> files;
    const wchar_t* p = buf.data();
    std::wstring first(p);
    p += first.size() + 1;

    if (*p == 0) {
        // Single file selected
        files.push_back(first);
    } else {
        // Multiple files: first is directory, subsequent strings are filenames
        while (*p) {
            std::wstring name(p);
            std::wstring full = first;
            if (!full.empty() && full.back() != L'\\') full += L'\\';
            full += name;
            files.push_back(full);
            p += name.size() + 1;
        }
    }

    int ok_count = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        bool is_last = (i + 1 == files.size());
        if (db_only) {
            auto sheet = GetCachedCueSheet(files[i]);
            if (sheet && AddCueTracksToLocalLibrary(*sheet)) {
                ++ok_count;
            }
        } else if (import_playlist) {
            if (ImportCuePlaylistToMediaLibrary(files[i], GetSettings().ml_add_to_local_lib, is_last, false)) {
                ++ok_count;
            }
        }
    }

    if (ok_count == 0) {
        MessageBoxW(hwnd_parent ? hwnd_parent : g_hwnd_winamp,
                    L"Could not import the selected CUE file(s) into Media Library.\r\n"
                    L"Make sure Media Library (ml_playlists / ml_ll) is loaded and the CUE file is valid.",
                    L"CUE Sheet Import", MB_OK | MB_ICONWARNING);
    }
}

} // namespace cuesheet
