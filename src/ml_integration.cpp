#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include "ml_integration.h"
#include "album_sync.h"
#include "audio_source.h"
#include "cue_album_art.h"
#include "cue_parser.h"
#include "debug_log.h"
#include "dialogs.h"
#include "playlist_hook.h"
#include "text_encoding.h"

#include "../sdk/Winamp/wa_ipc.h"
#include "../sdk/gen_ml/ml.h"

#include <commctrl.h>
#include <commdlg.h>
#include <algorithm>
#include <atomic>
#include <climits>
#include <cstring>
#include <ctime>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifdef _WIN64
static_assert(sizeof(itemRecordW) == 0xF0, "itemRecordW must be 240 bytes on x64");
#else
static_assert(sizeof(itemRecordW) == 0x80, "itemRecordW must be 128 bytes on x86");
#endif

namespace cuesheet {

namespace {

constexpr UINT WM_APP_ML_CMD = WM_APP + 0x4356;
constexpr UINT WM_APP_ML_RECONCILE = WM_APP + 0x4357;
constexpr UINT WM_APP_ML_TREE_EXPAND_UNLOCK = WM_APP + 0x4358;
constexpr UINT_PTR kTimerMlReconcile = 0x4357;
constexpr UINT_PTR kMlSubclassId = 0x4355454Du;
constexpr UINT kCmdMenuSeparator = 0xE50F;
constexpr int kMlNavTreeCtrlId = 1021;
constexpr int kMlCurrentViewCtrlId = 1337;

std::atomic<HWND> g_hwnd_winamp{nullptr};
HWND g_hwnd_ml = nullptr;
HINSTANCE g_hinst = nullptr;
bool g_ml_subclassed = false;
int g_tree_expand_pending_locks = 0;
int g_in_tvn_expanding = 0;
bool g_tree_unlock_posted = false;
bool g_synthesizing_tree_expanded = false;
HWND g_tree_expand_hwnd = nullptr;
HHOOK g_callwnd_hook = nullptr;
std::atomic<bool> g_cmd_pending{false};
std::atomic<bool> g_reconcile_posted{false};
std::atomic<bool> g_reconcile_followups_requested{false};
bool g_menus_installed = false;
bool g_ml_plugin_registered = false;
bool g_in_ml_update = false;
bool g_startup_reconcile_done = false;
int g_reconcile_ticks_remaining = 0;
std::atomic<bool> g_need_cue_reconcile_followups{false};
std::wstring g_last_played_standalone_norm;
std::wstring g_last_played_standalone_raw;
std::wstring g_pending_sync_for_norm;
std::wstring g_pending_sync_raw_path;
std::wstring g_pending_companion_check_path;
std::wstring g_pending_played_cue_uri;
int g_pending_sync_missing_ticks = 0;
bool g_pending_sync_fallback_added = false;
bool g_known_library_initialized = false;
std::unordered_set<uint64_t> g_known_library_hashes;
std::wstring g_fallback_needs_playcount_norm;
std::wstring g_last_notify_played_norm;
ULONGLONG g_last_notify_played_tick = 0;
ULONGLONG g_last_ml_refresh_tick = 0;

struct MlViewListSignature {
    HWND view = nullptr;
    int cnt[4] = {-1, -1, -1, -1}; // SysListView32 IDs: 1000, 1001, 1002, 1004
    bool valid = false;
};

MlViewListSignature g_pre_play_lv_sig;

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

bool DidMlViewAlreadyRefresh(const MlViewListSignature& before, const MlViewListSignature& after) {
    if (!before.valid || !after.valid) return false;
    if (before.view != after.view) return true; // View was switched/reloaded since playback started
    // Adding a newly played track can only increase a visible ListView's item count; ignore decreases
    // caused by an unrelated earlier dedup/removal refresh finishing after playback began.
    for (int i = 0; i < 4; ++i) {
        if (before.cnt[i] >= 0 && after.cnt[i] > before.cnt[i]) {
            return true;
        }
    }
    return false;
}

uint64_t HashWString64(const std::wstring& s) {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : s) {
        h ^= static_cast<uint64_t>(ch);
        h *= 1099511628211ULL;
    }
    return h;
}

LRESULT g_ipc_lib_get_wnd = 0;
LRESULT g_ipc_lib_get_hmenu = 0;
LRESULT g_ipc_import_cue_ml = 0;

std::vector<HMENU> g_hooked_menus;
std::vector<std::wstring> g_pending_auto_imports;
std::unordered_set<std::wstring> g_healed_cue_meta_norms;
std::unordered_set<std::wstring> g_healed_cue_art_norms;

// Detects classic CP1251-decoded-as-CP1252 mojibake (3+ consecutive Latin-1 accented letters, e.g. "Äåíèñ").
bool LooksLikeLegacyMojibake(const std::wstring& s) {
    int run = 0;
    for (wchar_t c : s) {
        if (wacup_text::detail::IsLatin1AccentedLetter(c)) {
            if (++run >= 3) return true;
        } else {
            run = 0;
        }
    }
    return false;
}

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
    size_t raw_len = std::strlen(s);
    if (raw_len == 0 || raw_len > static_cast<size_t>(INT_MAX)) return L"";
    int slen = static_cast<int>(raw_len);
    int needed = MultiByteToWideChar(CP_ACP, 0, s, slen, nullptr, 0);
    if (needed <= 0) return L"";
    std::wstring out(static_cast<size_t>(needed), L'\0');
    int written = MultiByteToWideChar(CP_ACP, 0, s, slen, &out[0], needed);
    if (written <= 0) return L"";
    out.resize(static_cast<size_t>(written));
    return out;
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

std::wstring TruncatePlaylistName(std::wstring s, size_t max_len) {
    if (max_len > 0 && s.size() > max_len) {
        s.resize(max_len);
        while (!s.empty() && s.back() == L' ') {
            s.pop_back();
        }
    }
    return s;
}

std::wstring BuildPlaylistName(const CueSheet& sheet) {
    std::wstring base;
    if (!sheet.performer.empty() && !sheet.title.empty()) {
        base = sheet.performer + L" - " + sheet.title;
    } else if (!sheet.title.empty()) {
        base = sheet.title;
    } else {
        std::wstring fname = GetFileNameOfPath(sheet.cue_path);
        if (fname.size() > 4 && _wcsicmp(fname.c_str() + fname.size() - 4, L".cue") == 0) {
            fname.resize(fname.size() - 4);
        }
        base = fname.empty() ? L"CUE Playlist" : fname;
    }

    int disc_num = ParsePositiveIntOrNeg1(sheet.discnumber);
    int total_discs = ParsePositiveIntOrNeg1(sheet.totaldiscs);
    if (disc_num > 0 && (total_discs > 1 || disc_num > 1)) {
        std::wstring low = ToLowerUnicodeW(base);
        if (low.find(L"disc ") == std::wstring::npos && low.find(L"(disc") == std::wstring::npos &&
            low.find(L"cd ") == std::wstring::npos && low.find(L"(cd") == std::wstring::npos) {
            wchar_t dbuf[32];
            wsprintfW(dbuf, L" (Disc %d)", disc_num);
            base += dbuf;
        }
    }
    return TruncatePlaylistName(base, 120);
}

std::wstring ResolveManagedPlaylistFilePath(const wchar_t* info_filename) {
    if (!info_filename || !info_filename[0]) return L"";
    std::wstring p(info_filename);
    if (p.size() >= 2 && (p[1] == L':' || (p[0] == L'\\' && p[1] == L'\\'))) {
        return p;
    }
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (hwnd_wa && IsWindow(hwnd_wa)) {
        const wchar_t* ini_dir = reinterpret_cast<const wchar_t*>(
            SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETINIDIRECTORYW));
        if (ini_dir && ini_dir[0]) {
            std::wstring full(ini_dir);
            if (!full.empty() && full.back() != L'\\' && full.back() != L'/') full += L'\\';
            full += L"Plugins\\ml\\playlists\\";
            full += p;
            return full;
        }
    }
    return p;
}

// Reads the first non-comment entry of a managed .m3u8 playlist and returns its source .cue path if it is a CUE playlist.
bool ExtractCuePathFromManagedPlaylist(const std::wstring& m3u8_path, const std::wstring& drive_hint,
                                       std::wstring& out_cue_path, std::wstring& out_cue_norm) {
    out_cue_path.clear();
    out_cue_norm.clear();
    if (m3u8_path.empty()) return false;
    HANDLE h = CreateFileW(m3u8_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    char buf[4096] = {};
    DWORD got = 0;
    BOOL ok = ReadFile(h, buf, sizeof(buf) - 1, &got, nullptr);
    CloseHandle(h);
    if (!ok || got == 0) return false;

    std::string raw(buf, got);
    if (raw.size() >= 3 && static_cast<unsigned char>(raw[0]) == 0xEF &&
        static_cast<unsigned char>(raw[1]) == 0xBB && static_cast<unsigned char>(raw[2]) == 0xBF) {
        raw.erase(0, 3);
    }

    size_t pos = 0;
    while (pos < raw.size()) {
        size_t nl = raw.find('\n', pos);
        std::string line = (nl == std::string::npos) ? raw.substr(pos) : raw.substr(pos, nl - pos);
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (!line.empty() && line[0] != '#') {
            std::wstring wline = wacup_text::DecodeTextSmart(line.data(), line.size(), m3u8_path);
            if (!wline.empty()) {
                if (wline.size() >= 2 && wline[0] == L'\\' && wline[1] != L'\\' && drive_hint.size() >= 2 && drive_hint[1] == L':') {
                    wline = drive_hint.substr(0, 2) + wline;
                }
                std::wstring cue_path;
                int trk = 0;
                bool is_virt = false;
                if (ParseCueUri(wline.c_str(), cue_path, trk, is_virt) && !cue_path.empty()) {
                    out_cue_path = cue_path;
                    out_cue_norm = NormalizePathForCompare(cue_path);
                    return true;
                }
            }
            return false;
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
    return false;
}

struct PlaylistMatchResult {
    std::wstring name;
    std::wstring replace_m3u8_path; // non-empty when an existing managed CUE playlist should be replaced in place
    bool exact_same_cue = false;
};

// Inspects existing Media Library playlists:
// - If a managed CUE playlist already represents the same album slot (either the same .cue or another format
//   of the same album), returns its managed .m3u8 path so the new format replaces the old format in place.
// - Otherwise picks a clean album playlist name (without overwriting unrelated non-CUE playlists).
PlaylistMatchResult ResolveMediaLibraryPlaylistAction(HWND hwnd_ml, const CueSheet& sheet) {
    PlaylistMatchResult res;
    std::wstring base_name = BuildPlaylistName(sheet);
    std::wstring base_key = ToLowerUnicodeW(base_name);
    std::wstring our_cue_norm = NormalizePathForCompare(sheet.cue_path);
    res.name = base_name;

    if (!hwnd_ml || !IsWindow(hwnd_ml)) {
        return res;
    }

    std::unordered_set<std::wstring> existing_names;
    std::wstring fallback_replace_name;
    std::wstring fallback_replace_file;
    bool found_exact_name_replace = false;

    LRESULT cnt = SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_PLAYLIST_COUNT);
    if (cnt > 0) {
        for (size_t i = 0; i < static_cast<size_t>(cnt); ++i) {
            mlPlaylistInfo info = {};
            info.size = sizeof(info);
            info.playlistNum = i;
            if (SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&info), ML_IPC_PLAYLIST_INFO) != 1) {
                continue;
            }
            std::wstring info_name(info.playlistName);
            std::wstring info_key = ToLowerUnicodeW(info_name);
            existing_names.insert(info_key);

            std::wstring pl_file = ResolveManagedPlaylistFilePath(info.filename);
            std::wstring pl_cue_path, pl_cue_norm;
            if (!ExtractCuePathFromManagedPlaylist(pl_file, sheet.cue_path, pl_cue_path, pl_cue_norm)) {
                continue;
            }

            if (pl_cue_norm == our_cue_norm) {
                res.name = info_name;
                res.replace_m3u8_path = pl_file;
                res.exact_same_cue = true;
                return res;
            }

            bool same_album = false;
            if (info_key == base_key) {
                auto old_sheet = GetCachedCueSheet(pl_cue_path);
                same_album = (!old_sheet || AreCueSheetsSameAlbumSlot(*old_sheet, sheet));
            } else if (ToLowerUnicodeW(StripFormatDisambiguationSuffix(info_name)) == base_key) {
                auto old_sheet = GetCachedCueSheet(pl_cue_path);
                same_album = (old_sheet && AreCueSheetsSameAlbumSlot(*old_sheet, sheet));
            } else {
                auto old_sheet = GetCachedCueSheet(pl_cue_path);
                same_album = (old_sheet && AreCueSheetsSameAlbumSlot(*old_sheet, sheet));
            }

            if (same_album) {
                if (info_key == base_key && !found_exact_name_replace) {
                    res.name = info_name;
                    res.replace_m3u8_path = pl_file;
                    found_exact_name_replace = true;
                } else if (fallback_replace_file.empty()) {
                    fallback_replace_name = info_name;
                    fallback_replace_file = pl_file;
                }
            }
        }
    }

    if (found_exact_name_replace) {
        return res;
    }
    if (!fallback_replace_file.empty()) {
        res.name = fallback_replace_name;
        res.replace_m3u8_path = fallback_replace_file;
        return res;
    }

    // No existing CUE playlist for this album; avoid clobbering an unrelated non-CUE playlist of the same name.
    if (existing_names.count(base_key) == 0) {
        res.name = base_name;
        return res;
    }
    for (int v = 2; v < 64; ++v) {
        wchar_t num_buf[32];
        wsprintfW(num_buf, L" (%d)", v);
        std::wstring cand = TruncatePlaylistName(base_name, 120 - wcslen(num_buf)) + num_buf;
        if (existing_names.count(ToLowerUnicodeW(cand)) == 0) {
            res.name = cand;
            return res;
        }
    }
    return res;
}

bool WriteM3u8ToPath(const std::wstring& m3u8_path, const CueSheet& sheet, bool stop_pregap, int& out_total_sec) {
    out_total_sec = 0;
    if (m3u8_path.empty()) return false;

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

    HANDLE h = CreateFileW(m3u8_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    DWORD written = 0;
    BOOL ok = WriteFile(h, content.data(), static_cast<DWORD>(content.size()), &written, nullptr);
    CloseHandle(h);

    if (!ok || written != static_cast<DWORD>(content.size())) {
        return false;
    }

    out_total_sec = static_cast<int>(total_ms / 1000);
    return true;
}

bool WriteTempM3u8ForCue(const CueSheet& sheet, bool stop_pregap,
                         std::wstring& out_m3u8_path, int& out_total_sec) {
    out_m3u8_path.clear();
    out_total_sec = 0;

    DWORD needed = GetTempPathW(0, nullptr);
    if (needed == 0) {
        return false;
    }
    std::wstring temp_dir(static_cast<size_t>(needed) + 1, L'\0');
    DWORD n = GetTempPathW(static_cast<DWORD>(temp_dir.size()), &temp_dir[0]);
    if (n == 0 || n >= temp_dir.size()) {
        return false;
    }
    temp_dir.resize(static_cast<size_t>(n));
    if (!temp_dir.empty() && temp_dir.back() != L'\\' && temp_dir.back() != L'/') {
        temp_dir.push_back(L'\\');
    }

    static std::atomic<uint32_t> s_temp_seq{0};
    uint32_t seq = s_temp_seq.fetch_add(1, std::memory_order_relaxed) + 1u;
    wchar_t suffix[96] = {};
    wsprintfW(suffix, L"wacup_cue_ml_%lu_%lu_%lu.m3u8",
              static_cast<unsigned long>(GetCurrentProcessId()),
              static_cast<unsigned long>(GetTickCount()),
              static_cast<unsigned long>(seq));
    std::wstring temp_file = temp_dir + suffix;

    if (!WriteM3u8ToPath(temp_file, sheet, stop_pregap, out_total_sec)) {
        DeleteFileW(temp_file.c_str());
        return false;
    }

    out_m3u8_path = std::move(temp_file);
    return true;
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

    MENUITEMINFOW sep = {};
    sep.cbSize = sizeof(sep);
    sep.fMask = MIIM_FTYPE | MIIM_ID;
    sep.fType = MFT_SEPARATOR;
    sep.wID = kCmdMenuSeparator;
    InsertMenuItemW(hmenu, static_cast<UINT>(GetMenuItemCount(hmenu)), TRUE, &sep);
    AppendMenuW(hmenu, MF_STRING, kCmdImportCueToMlPlaylist, L"Import CUE Playlist to Media Library...");
    AppendMenuW(hmenu, MF_STRING, kCmdAddCueToLocalLibrary, L"Add CUE Tracks to Local Library...");
    g_hooked_menus.push_back(hmenu);
    DebugLog(L"Hooked menu [%ls] HMENU=0x%p (before=%d: %ls)",
             label ? label : L"?", hmenu, count_before, existing_items.c_str());
}

void RemoveHookedMenus() {
    for (HMENU hmenu : g_hooked_menus) {
        if (hmenu && IsMenu(hmenu)) {
            DeleteMenu(hmenu, kCmdMenuSeparator, MF_BYCOMMAND);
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
                PromptImportCuePlaylistToMediaLibrary(g_hwnd_winamp.load(std::memory_order_acquire),
                                                      param3 == kSendToPlaylistToken,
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

    if (message_type == ML_MSG_PLAYING_FILE && param1) {
        const wchar_t* fn = reinterpret_cast<const wchar_t*>(param1);
        if (fn && fn[0]) {
            if (IsAnyCueInput(fn)) {
                NotifyMediaLibraryCuePlayed(fn);
            } else {
                NotifyMediaLibraryFilePlayed(fn);
            }
        }
        return 0;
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
#ifdef _WIN64
    , {}     // wacup_reserved
#endif
};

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
    // Because QS_POSTMESSAGE runs ahead of QS_INPUT/QS_PAINT/QS_TIMER, this posted check executes
    // immediately after TV_Expand returns and balances any orphaned lock via TVN_ITEMEXPANDEDW.
    if (msg == WM_APP_ML_TREE_EXPAND_UNLOCK) {
        g_tree_unlock_posted = false;
        if (g_in_tvn_expanding > 0) {
            if (PostMessageW(hwnd, WM_APP_ML_TREE_EXPAND_UNLOCK, 0, 0)) {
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
                DebugLog(L"MlSubclassProc: balanced orphaned TVN_ITEMEXPANDINGW redraw lock on hTree=0x%p (style=0x%08lX)",
                         h_tree, static_cast<unsigned long>(GetWindowLongW(h_tree, GWL_STYLE)));
            }
        }
        return 0;
    }

    if (msg == WM_NOTIFY && lParam != 0 && !g_synthesizing_tree_expanded) {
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
                        if (!g_tree_unlock_posted && PostMessageW(hwnd, WM_APP_ML_TREE_EXPAND_UNLOCK, 0, 0)) {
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

    LRESULT ret = DefSubclassProc(hwnd, msg, wParam, lParam);

    if (!g_in_ml_update) {
        if (msg == WM_ML_IPC &&
            (lParam == ML_IPC_DB_ADDORUPDATEFILEW || lParam == ML_IPC_DB_ADDORUPDATEFILE ||
             lParam == ML_IPC_DB_ADDORUPDATEITEMW || lParam == ML_IPC_DB_ADDORUPDATEITEM ||
             lParam == ML_IPC_DB_SYNCDB || lParam == ML_IPC_HANDLEDROP)) {
            ScheduleMediaLibraryReconcile(true);
        } else if (msg == WM_ML_CHILDIPC && lParam == ML_CHILDIPC_DROPITEM) {
            ScheduleMediaLibraryReconcile(true);
        }
    }

    return ret;
}

// Thread-local WH_CALLWNDPROC catches WM_COMMAND sent to child views (e.g. ml_playlists view dialog or Winamp PE)
// that do not forward unknown menu IDs back to Winamp's main window or Media Library parent window.
LRESULT CALLBACK UiThreadCallWndProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode == HC_ACTION && lParam) {
        const auto* cwp = reinterpret_cast<const CWPSTRUCT*>(lParam);
        HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
        if (cwp->message == WM_COMMAND && cwp->hwnd != hwnd_wa && cwp->hwnd != g_hwnd_ml) {
            UINT cmd = LOWORD(cwp->wParam);
            if (cmd == kCmdImportCueToMlPlaylist || cmd == kCmdAddCueToLocalLibrary) {
                if (hwnd_wa && IsWindow(hwnd_wa) && !g_cmd_pending.exchange(true)) {
                    if (!PostMessageW(hwnd_wa, WM_APP_ML_CMD, static_cast<WPARAM>(cmd), 0)) {
                        g_cmd_pending.store(false);
                    }
                }
            }
        }
    }
    return CallNextHookEx(g_callwnd_hook, nCode, wParam, lParam);
}

void TryAttachMediaLibrary() {
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (!hwnd_wa || !IsWindow(hwnd_wa)) return;

    HWND hwnd_ml = GetMediaLibraryHwnd();
    if (!hwnd_ml || !IsWindow(hwnd_ml)) {
        return;
    }

    if (!g_ml_subclassed) {
        if (SetWindowSubclass(hwnd_ml, MlSubclassProc, kMlSubclassId, 0)) {
            g_ml_subclassed = true;
            DebugLog(L"Subclassed Media Library HWND=0x%p", hwnd_ml);
        }
    }

    if (!g_menus_installed) {
        // 1. Media Library "Library" button menu (via LibraryGetHmenu)
        if (g_ipc_lib_get_hmenu > 65536) {
            HMENU hLibMenu = reinterpret_cast<HMENU>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, g_ipc_lib_get_hmenu));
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
        HMENU hMlFile = reinterpret_cast<HMENU>(SendMessageW(hwnd_wa, WM_WA_IPC, 9, IPC_GET_HMENU));
        if (hMlFile && IsMenu(hMlFile)) {
            AppendMenuItemsToMenu(hMlFile, L"IPC_GET_HMENU(9)");
        }
        // 3. Main Winamp File menu (IPC_GET_HMENU param 1)
        HMENU hMainFile = reinterpret_cast<HMENU>(SendMessageW(hwnd_wa, WM_WA_IPC, 1, IPC_GET_HMENU));
        if (hMainFile && IsMenu(hMainFile)) {
            AppendMenuItemsToMenu(hMainFile, L"IPC_GET_HMENU(1)");
        }
        // 4. Playlist Editor File menu (IPC_GET_HMENU param 6)
        HMENU hPeFile = reinterpret_cast<HMENU>(SendMessageW(hwnd_wa, WM_WA_IPC, 6, IPC_GET_HMENU));
        if (hPeFile && IsMenu(hPeFile)) {
            AppendMenuItemsToMenu(hPeFile, L"IPC_GET_HMENU(6)");
        }
        g_menus_installed = true;
    }

    if (!g_ml_plugin_registered) {
        g_ml_plugin.hwndWinampParent = hwnd_wa;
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

    if (!g_startup_reconcile_done) {
        g_startup_reconcile_done = true;
        // Startup reconcile: single pass at 500ms (no lingering periodic polling during later playback).
        ScheduleMediaLibraryReconcile(false);
    }
}

void ArmMlReconcileTimer(bool with_followups) {
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (!hwnd_wa || !IsWindow(hwnd_wa)) return;
    int want_ticks = with_followups ? 6 : 1;
    if (g_reconcile_ticks_remaining < want_ticks) {
        g_reconcile_ticks_remaining = want_ticks;
    }
    // For standalone playback without active CUE follow-ups, fire at 900ms — safely past both ml_ll's
    // 500ms commit window and its 250ms self-refresh timer (0x68/0x69) — so we never race ml_ll's own
    // background filter refresh when the played track belongs to the currently selected album.
    const bool standalone_only = !g_pending_sync_for_norm.empty() &&
                                 g_pending_played_cue_uri.empty() &&
                                 !g_need_cue_reconcile_followups.load(std::memory_order_acquire);
    const UINT initial_delay_ms = standalone_only ? 900u : 400u;
    SetTimer(hwnd_wa, kTimerMlReconcile, initial_delay_ms, nullptr);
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

    // Fallback in case empty query string is rejected by a specific ml_ll build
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
    return NormalizePathForCompare(fn) == target_norm;
}

} // namespace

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

void InitMediaLibraryIntegration(HWND hwnd_winamp, HINSTANCE hinst) {
    g_hwnd_winamp.store(hwnd_winamp, std::memory_order_release);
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
    if (!g_menus_installed || !g_ml_subclassed || !g_ml_plugin_registered) {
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
    HWND hwnd_wa = g_hwnd_winamp.exchange(nullptr, std::memory_order_acq_rel);
    g_pending_auto_imports.clear();
    g_healed_cue_meta_norms.clear();
    g_healed_cue_art_norms.clear();
    if (hwnd_wa && IsWindow(hwnd_wa)) {
        KillTimer(hwnd_wa, kTimerMlReconcile);
    }
    g_reconcile_ticks_remaining = 0;
    g_reconcile_posted.store(false, std::memory_order_release);
    g_reconcile_followups_requested.store(false, std::memory_order_release);
    g_startup_reconcile_done = false;
    g_in_ml_update = false;
    g_need_cue_reconcile_followups.store(false, std::memory_order_release);
    g_last_played_standalone_norm.clear();
    g_last_played_standalone_raw.clear();
    g_pending_sync_for_norm.clear();
    g_pending_sync_raw_path.clear();
    g_pending_companion_check_path.clear();
    g_pending_played_cue_uri.clear();
    g_pending_sync_missing_ticks = 0;
    g_pending_sync_fallback_added = false;
    g_known_library_initialized = false;
    g_known_library_hashes.clear();
    g_fallback_needs_playcount_norm.clear();
    g_last_notify_played_norm.clear();
    g_last_notify_played_tick = 0;
    g_last_ml_refresh_tick = 0;
    g_pre_play_lv_sig = MlViewListSignature{};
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

    if (g_ml_subclassed && g_hwnd_ml && IsWindow(g_hwnd_ml)) {
        RemoveWindowSubclass(g_hwnd_ml, MlSubclassProc, kMlSubclassId);
    }
    g_ml_subclassed = false;
    g_tree_expand_pending_locks = 0;
    g_in_tvn_expanding = 0;
    g_tree_unlock_posted = false;
    g_synthesizing_tree_expanded = false;
    g_tree_expand_hwnd = nullptr;
    g_hwnd_ml = nullptr;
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

    if (msg == WM_APP_ML_RECONCILE) {
        g_reconcile_posted.store(false, std::memory_order_release);
        bool with_followups = (wParam != 0) ||
                              g_reconcile_followups_requested.exchange(false, std::memory_order_acq_rel);
        ArmMlReconcileTimer(with_followups);
        out_result = 0;
        return true;
    }

    if (msg == WM_TIMER && wParam == kTimerMlReconcile) {
        if (g_reconcile_ticks_remaining > 0) {
            --g_reconcile_ticks_remaining;
        }
        if (!g_pending_companion_check_path.empty()) {
            std::wstring check_path;
            check_path.swap(g_pending_companion_check_path);
            if (GetSettings().remove_dup_audio && IsCueForAudioFileInPlaylist(check_path)) {
                auto comp = FindCompanionCueForAudioFile(check_path);
                if (comp != nullptr && comp->files.size() == 1) {
                    DebugLog(L"Deferred companion single-file CUE check matched '%ls' (CUE active in playlist) -> enabling ML follow-ups",
                             check_path.c_str());
                    g_need_cue_reconcile_followups.store(true, std::memory_order_release);
                }
            }
        }
        ReconcileMediaLibraryCueDuplicates();
        if (g_reconcile_ticks_remaining > 0 &&
            (!g_pending_sync_for_norm.empty() || !g_pending_played_cue_uri.empty() ||
             g_need_cue_reconcile_followups.load(std::memory_order_acquire))) {
            // Fast follow-up: 50ms right after fallback add, 350ms while waiting on first missing tick, 1s otherwise.
            UINT delay_ms = 1000;
            if (g_pending_sync_fallback_added && !g_pending_sync_for_norm.empty()) {
                delay_ms = 50;
            } else if (!g_pending_sync_for_norm.empty() && g_pending_sync_missing_ticks == 1) {
                delay_ms = 350;
            }
            SetTimer(hwnd, kTimerMlReconcile, delay_ms, nullptr);
        } else {
            g_reconcile_ticks_remaining = 0;
            g_need_cue_reconcile_followups.store(false, std::memory_order_release);
            g_pending_sync_for_norm.clear();
            g_pending_sync_raw_path.clear();
            g_pending_companion_check_path.clear();
            g_pending_played_cue_uri.clear();
            g_pending_sync_missing_ticks = 0;
            g_pending_sync_fallback_added = false;
            g_fallback_needs_playcount_norm.clear();
            KillTimer(hwnd, kTimerMlReconcile);
        }
        out_result = 0;
        return true;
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

    struct ScopedMlGuard {
        bool prev;
        ScopedMlGuard() : prev(g_in_ml_update) { g_in_ml_update = true; }
        ~ScopedMlGuard() { g_in_ml_update = prev; }
    } ml_guard;

    const bool stop_pregap = GetSettings().stop_at_pregap;
    const bool remove_dup_audio = GetSettings().remove_dup_audio;
    const __time64_t now_ts = static_cast<__time64_t>(std::time(nullptr));
    const __time64_t file_ts = FileTimeToUnixTime64(sheet.file_mtime);
    const int total_tracks = static_cast<int>(sheet.tracks.size());
    const int disc_num = ParsePositiveIntOrNeg1(sheet.discnumber);
    const int total_discs = ParsePositiveIntOrNeg1(sheet.totaldiscs);
    const std::wstring our_cue_norm = NormalizePathForCompare(sheet.cue_path);

    std::unordered_set<std::wstring> our_audio_norm;
    for (const auto& f : sheet.files) {
        our_audio_norm.insert(NormalizePathForCompare(f));
    }

    // Inspect existing Local Library entries once so:
    // 1. Any standalone raw image file (e.g. .mp3/.ogg/.opus/.wv/.ape/.m4a/.wma/.tak/.wav) referenced by this CUE
    //    is removed regardless of its DB 'type' field or tags.
    // 2. Any bare .cue entry (added by ml_ll folder scan / Watch Folders) is removed and replaced by virtual tracks.
    // 3. Any older-format tracks or linked audio images of the SAME album slot are removed and replaced cleanly
    //    under a single clean album name (no [MP3]/[OGG] suffixes).
    // Multi-disc editions (distinct disc numbers or non-overlapping tracks) and unrelated artists are preserved.
    const std::wstring resolved_album = sheet.title;
    const std::wstring our_album_key = ToLowerUnicodeW(resolved_album);
    std::vector<std::wstring> items_to_remove;
    std::unordered_set<std::wstring> remove_keys;
    {
        std::unordered_set<int> our_track_nums;
        std::unordered_set<std::wstring> our_artists;
        std::wstring our_aa = ToLowerUnicodeW(sheet.album_artist.empty() ? sheet.performer : sheet.album_artist);
        if (!our_aa.empty()) our_artists.insert(our_aa);
        for (const auto& tr : sheet.tracks) {
            our_track_nums.insert(tr.number);
            if (!tr.performer.empty()) {
                our_artists.insert(ToLowerUnicodeW(tr.performer));
            }
        }

        mlQueryStructW q = {};
        bool got_q = QueryAllLocalLibraryItems(hwnd_ml, q);
        DebugLog(L"AddCueTracksToLocalLibrary: DB query('%ls') -> ok=%d count=%d",
                 q.query ? q.query : L"", got_q ? 1 : 0, q.results.Size);

        if (got_q) {
            if (q.results.Items && q.results.Size > 0) {
                for (int i = 0; i < q.results.Size; ++i) {
                    const itemRecordW& it = q.results.Items[i];
                    if (!it.filename || !it.filename[0]) continue;

                    std::wstring fn_norm = NormalizePathForCompare(it.filename);
                    bool is_our_raw_audio = (!IsAnyCueInput(it.filename) && our_audio_norm.count(fn_norm) > 0);
                    if (is_our_raw_audio) {
                        if (remove_dup_audio && remove_keys.insert(fn_norm).second) {
                            items_to_remove.push_back(it.filename);
                        }
                        continue;
                    }

                    if (IsAnyCueInput(it.filename)) {
                        std::wstring rec_cue;
                        int rec_trk = 0;
                        bool rec_virt = false;
                        if (ParseCueUri(it.filename, rec_cue, rec_trk, rec_virt)) {
                            if (NormalizePathForCompare(rec_cue) == our_cue_norm) {
                                if (!rec_virt) {
                                    // Always remove bare .cue entries so only virtual #01..#N tracks remain
                                    if (remove_keys.insert(fn_norm).second) {
                                        items_to_remove.push_back(it.filename);
                                    }
                                }
                                continue;
                            }
                            if (!rec_virt) {
                                auto other_sheet = GetCachedCueSheet(rec_cue);
                                if (other_sheet && AreCueSheetsSameAlbumSlot(*other_sheet, sheet)) {
                                    if (remove_keys.insert(fn_norm).second) {
                                        items_to_remove.push_back(it.filename);
                                    }
                                    continue;
                                }
                            }
                        }
                    }

                    if (it.type == 1) continue; // skip genuine unrelated video items

                    // Also catch older-format raw linked single-file album images whose tags may be missing/different
                    // (e.g. untagged WAV/TTA, or single-file FLAC/TAK images carrying a trackno tag),
                    // without removing genuine split individual track files referenced by a multi-file CUE.
                    if (remove_dup_audio && !IsAnyCueInput(it.filename)) {
                        auto comp_sheet = FindCompanionCueForAudioFile(it.filename);
                        if (comp_sheet && comp_sheet->files.size() == 1 && comp_sheet->tracks.size() > 1 &&
                            AreCueSheetsSameAlbumSlot(*comp_sheet, sheet)) {
                            if (remove_keys.insert(fn_norm).second) {
                                items_to_remove.push_back(it.filename);
                            }
                            continue;
                        }
                    }

                    if (our_album_key.empty() || !it.album || !it.album[0]) {
                        continue;
                    }
                    std::wstring rec_alb_key = ToLowerUnicodeW(StripFormatDisambiguationSuffix(it.album));
                    if (rec_alb_key != our_album_key) {
                        continue;
                    }

                    bool same_disc_slot = !(it.disc > 0 && disc_num > 0 && it.disc != disc_num);
                    bool track_overlap = (it.track <= 0 || our_track_nums.count(it.track) > 0);
                    bool artist_compatible = true;
                    if (!our_aa.empty() && it.albumartist && it.albumartist[0]) {
                        std::wstring rec_aa = ToLowerUnicodeW(it.albumartist);
                        if (rec_aa != our_aa) {
                            std::wstring rec_artist = (it.artist && it.artist[0]) ? ToLowerUnicodeW(it.artist) : L"";
                            if (rec_artist.empty() || our_artists.count(rec_artist) == 0) {
                                artist_compatible = false;
                            }
                        }
                    }
                    if (same_disc_slot && track_overlap && artist_compatible) {
                        if (remove_keys.insert(fn_norm).second) {
                            items_to_remove.push_back(it.filename);
                        }
                    }
                }
            }
            SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_FREEQUERYRESULTSW);
        }
    }

    int removed_old = 0;
    for (std::wstring& old_fn : items_to_remove) {
        LRESULT rm = SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(old_fn.c_str()), ML_IPC_DB_REMOVEITEMW);
        if (rm == 1) {
            ++removed_old;
        }
    }
    if (removed_old > 0) {
        DebugLog(L"AddCueTracksToLocalLibrary: removed %d old-format/raw conflicting records for album='%ls'",
                 removed_old, resolved_album.c_str());
    }

#ifdef _WIN64
    const bool has_album_art = HasCueAlbumArt(sheet, GetWacupIniDirectoryForArt(g_hwnd_winamp.load(std::memory_order_acquire)));
    g_healed_cue_art_norms.insert(our_cue_norm);
#endif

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
        std::wstring s_album = resolved_album;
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
#ifdef _WIN64
        rec.samplerate = (has_fmt && fmt.sample_rate > 0) ? static_cast<int>(fmt.sample_rate) : -1;
        rec.wacup_item_id = -1;
        rec.ispodcast = 0;
        {
            std::wstring cl = has_fmt ? ToLowerUnicodeW(fmt.codec_name) : L"";
            rec.lossless = (cl == L"flac" || cl == L"wav" || cl == L"pcm" || cl == L"tta" ||
                            cl == L"tak" || cl == L"wv" || cl == L"wavpack" || cl == L"ape" ||
                            cl == L"alac" || cl == L"shn" || cl == L"aiff" || cl == L"aif" ||
                            cl == L"dsf" || cl == L"dff" || cl.find(L"lossless") != std::wstring::npos)
                               ? 1
                               : 0;
        }
        rec.hasartwork = has_album_art ? 1 : 0;
        rec.dateadded = -1;
        rec.podcastpubdate = -1;
        rec.podcastchannel = nullptr;
        rec.director = nullptr;
        rec.producer = nullptr;
        rec.artworktype = nullptr;
        rec.artworkwidth = 0;
        rec.artworkheight = 0;
        rec.artworkorigin = -1;
#endif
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
    if (added > 0 || removed_old > 0) {
        RefreshMediaLibraryViews(hwnd_ml);
    }
    DebugLog(L"AddCueTracksToLocalLibrary: added/updated %d/%d tracks (removed=%d, album='%ls') for %ls",
             added, total_tracks, removed_old, resolved_album.c_str(), sheet.cue_path.c_str());

    if (added > 0 && remove_dup_audio) {
        // Schedule a short follow-up sweep in case ml_ll inserts the linked raw image asynchronously right after
        g_need_cue_reconcile_followups.store(true, std::memory_order_release);
        ScheduleMediaLibraryReconcile(true);
    }
    return added > 0;
}

void ReconcileMediaLibraryCueDuplicates() {
    if (g_in_ml_update) {
        return;
    }
    HWND hwnd_ml = GetMediaLibraryHwnd();
    if (!hwnd_ml || !IsWindow(hwnd_ml)) {
        return;
    }

    const bool remove_dup_audio = GetSettings().remove_dup_audio;
    const bool expand_bare_cues = GetSettings().auto_expand;
    const bool dedup_album_tracks = GetSettings().dedup_album_tracks;
    const bool sync_album_playlist = GetSettings().sync_album_playlist;

    std::vector<std::wstring> removed_standalone_norms;
    std::wstring sync_playing_norm;
    std::vector<AlbumSyncTrack> sync_album_tracks;
    bool removed_any_dup_in_ml = false;

    {
        struct ScopedMlGuard {
            bool prev;
            ScopedMlGuard() : prev(g_in_ml_update) { g_in_ml_update = true; }
            ~ScopedMlGuard() { g_in_ml_update = prev; }
        } ml_guard;

        mlQueryStructW q = {};
        if (!QueryAllLocalLibraryItems(hwnd_ml, q)) {
            return;
        }

        std::vector<std::wstring> bare_cue_records;
        std::vector<std::wstring> bare_cues_to_expand;
        std::unordered_set<std::wstring> seen_bare_cues;
        std::vector<std::shared_ptr<const CueSheet>> active_cue_sheets;
        std::unordered_set<std::wstring> seen_virtual_cues;
        std::unordered_set<std::wstring> referenced_audio_norm;
        std::vector<std::wstring> non_cue_filenames;
        std::vector<LibraryTrackMeta> all_records;
        bool updated_fallback_playcount = false;

        if (q.results.Items && q.results.Size > 0) {
            all_records.reserve(static_cast<size_t>(q.results.Size));
            for (int i = 0; i < q.results.Size; ++i) {
                const itemRecordW& it = q.results.Items[i];
                if (!it.filename || !it.filename[0]) continue;

                if (it.type == 0) {
                    LibraryTrackMeta meta;
                    meta.filename = it.filename;
                    meta.filename_norm = NormalizePathForCompare(it.filename);
                    if (it.title && it.title[0]) meta.title = it.title;
                    if (it.album && it.album[0]) meta.album = it.album;
                    if (it.artist && it.artist[0]) meta.artist = it.artist;
                    if (it.albumartist && it.albumartist[0]) meta.albumartist = it.albumartist;
                    meta.track = it.track;
                    meta.disc = it.disc;
                    meta.length = it.length;
                    meta.type = it.type;
#ifdef _WIN64
                    meta.hasartwork = it.hasartwork;
#endif
                    meta.lastplay = static_cast<int64_t>(it.lastplay);
                    meta.lastupd = static_cast<int64_t>(it.lastupd);
                    meta.filetime = static_cast<int64_t>(it.filetime);
                    meta.original_index = static_cast<size_t>(i);

                    // If this record was just recovered via ML_IPC_DB_ADDORUPDATEFILEW after Winamp.dll
                    // dropped ml_ll's play notification, populate playcount=1 and lastplay=now on the full
                    // populated itemRecordW so all tags/artwork fields are preserved intact.
                    if (!g_fallback_needs_playcount_norm.empty() &&
                        meta.filename_norm == g_fallback_needs_playcount_norm) {
                        if (it.playcount <= 0) {
                            itemRecordW updated = it;
                            updated.playcount = 1;
                            updated.lastplay = static_cast<__time64_t>(std::time(nullptr));
                            if (SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&updated),
                                             ML_IPC_DB_UPDATEITEMW) == 1) {
                                meta.lastplay = static_cast<int64_t>(updated.lastplay);
                                updated_fallback_playcount = true;
                            }
                        }
                        g_fallback_needs_playcount_norm.clear();
                    }

                    all_records.push_back(std::move(meta));
                }

                if (IsBareCueFile(it.filename)) {
                    bare_cue_records.push_back(it.filename);
                    std::wstring cnorm = NormalizePathForCompare(it.filename);
                    if (seen_bare_cues.insert(cnorm).second) {
                        auto sheet = GetCachedCueSheet(it.filename);
                        if (sheet && !sheet->tracks.empty()) {
                            bare_cues_to_expand.push_back(sheet->cue_path);
                            active_cue_sheets.push_back(sheet);
                            for (const auto& f : sheet->files) {
                                referenced_audio_norm.insert(NormalizePathForCompare(f));
                            }
                        }
                    }
                } else if (IsVirtualCueUri(it.filename)) {
                    std::wstring cue_path;
                    int trk = 0;
                    bool is_virt = false;
                    if (ParseCueUri(it.filename, cue_path, trk, is_virt) && !cue_path.empty()) {
                        std::wstring cnorm = NormalizePathForCompare(cue_path);
                        if (seen_virtual_cues.insert(cnorm).second) {
                            auto sheet = GetCachedCueSheet(cue_path);
                            if (sheet && !sheet->tracks.empty()) {
                                active_cue_sheets.push_back(sheet);
                                for (const auto& f : sheet->files) {
                                    referenced_audio_norm.insert(NormalizePathForCompare(f));
                                }
                            }
                        }
                    }
                } else if (remove_dup_audio) {
                    non_cue_filenames.push_back(it.filename);
                }
            }
        }
        SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_FREEQUERYRESULTSW);

        std::vector<std::wstring> raw_dups_to_remove;
        std::unordered_set<std::wstring> rm_seen;

        // If the user switched back to playing a virtual CUE track (e.g. from a managed playlist or History),
        // ensure all tracks of that CUE sheet are restored in Local Library and any conflicting raw image is removed.
        if (!g_pending_played_cue_uri.empty() && GetSettings().ml_add_to_local_lib) {
            std::wstring played_cue_uri;
            played_cue_uri.swap(g_pending_played_cue_uri);
            std::wstring played_cue_path;
            int played_trk = 0;
            bool played_virt = false;
            if (ParseCueUri(played_cue_uri.c_str(), played_cue_path, played_trk, played_virt) &&
                !played_cue_path.empty()) {
                auto played_sheet = GetCachedCueSheet(played_cue_path);
                if (played_sheet && !played_sheet->tracks.empty()) {
                    const std::wstring played_cue_norm = NormalizePathForCompare(played_sheet->cue_path);
                    std::unordered_set<std::wstring> sheet_audio_norms;
                    for (const auto& f : played_sheet->files) {
                        sheet_audio_norms.insert(NormalizePathForCompare(f));
                    }
                    size_t present_tracks = 0;
                    bool has_raw_conflict = false;
                    bool has_stale_metadata = false;
                    for (const auto& r : all_records) {
                        if (IsVirtualCueUri(r.filename.c_str())) {
                            std::wstring rcue;
                            int rtrk = 0;
                            bool rvirt = false;
                            if (ParseCueUri(r.filename.c_str(), rcue, rtrk, rvirt) &&
                                NormalizePathForCompare(rcue) == played_cue_norm) {
                                ++present_tracks;
                                if (g_healed_cue_meta_norms.count(played_cue_norm) == 0) {
                                    const CueTrack* tr = played_sheet->FindTrack(rtrk);
                                    if (tr &&
                                        ((!played_sheet->title.empty() && r.album != played_sheet->title) ||
                                         (!tr->title.empty() && r.title != tr->title) ||
                                         (!tr->performer.empty() && r.artist != tr->performer))) {
                                        has_stale_metadata = true;
                                    }
                                }
                            }
                        } else if (!IsAnyCueInput(r.filename.c_str()) &&
                                   sheet_audio_norms.count(r.filename_norm) > 0) {
                            has_raw_conflict = true;
                        }
                    }
                    if (present_tracks < played_sheet->tracks.size() || (remove_dup_audio && has_raw_conflict) ||
                        has_stale_metadata) {
                        if (has_stale_metadata) g_healed_cue_meta_norms.insert(played_cue_norm);
                        DebugLog(L"ReconcileMediaLibraryCueDuplicates: restoring/healing played CUE '%ls' in Local Library (tracks=%zu/%zu, raw_conflict=%d, stale_meta=%d)",
                                 played_sheet->cue_path.c_str(), present_tracks, played_sheet->tracks.size(),
                                 has_raw_conflict ? 1 : 0, has_stale_metadata ? 1 : 0);
                        AddCueTracksToLocalLibrary(*played_sheet);
                        g_need_cue_reconcile_followups.store(true, std::memory_order_release);
                        if (g_reconcile_ticks_remaining < 1) g_reconcile_ticks_remaining = 1;
                        ScheduleMediaLibraryReconcile(true);
                        return;
                    }
                    g_need_cue_reconcile_followups.store(false, std::memory_order_release);
                }
            }
        }

        // Automatically heal any previously imported CUE albums in Local Library that contain
        // CP1251-as-CP1252 mojibake metadata (e.g. "Äåíèñ Ìàéäàíîâ") once per session.
        if (GetSettings().ml_add_to_local_lib && !active_cue_sheets.empty()) {
            for (const auto& sheet : active_cue_sheets) {
                std::wstring cnorm = NormalizePathForCompare(sheet->cue_path);
                if (g_healed_cue_meta_norms.count(cnorm) > 0) continue;
                bool needs_heal = false;
                for (const auto& r : all_records) {
                    if (!IsVirtualCueUri(r.filename.c_str())) continue;
                    std::wstring rcue;
                    int rtrk = 0;
                    bool rvirt = false;
                    if (ParseCueUri(r.filename.c_str(), rcue, rtrk, rvirt) &&
                        NormalizePathForCompare(rcue) == cnorm) {
                        if (LooksLikeLegacyMojibake(r.album) ||
                            LooksLikeLegacyMojibake(r.title) ||
                            LooksLikeLegacyMojibake(r.artist)) {
                            const CueTrack* tr = sheet->FindTrack(rtrk);
                            if (tr && (r.album != sheet->title || r.title != tr->title || r.artist != tr->performer)) {
                                needs_heal = true;
                                break;
                            }
                        }
                    }
                }
                if (needs_heal) {
                    g_healed_cue_meta_norms.insert(cnorm);
                    DebugLog(L"ReconcileMediaLibraryCueDuplicates: auto-healing mojibake metadata for '%ls'",
                             sheet->cue_path.c_str());
                    AddCueTracksToLocalLibrary(*sheet);
                    g_need_cue_reconcile_followups.store(true, std::memory_order_release);
                    if (g_reconcile_ticks_remaining < 1) g_reconcile_ticks_remaining = 1;
                    ScheduleMediaLibraryReconcile(true);
                    return;
                }
            }
        }

        // Ensure the Wasabi album art provider is registered (idempotent if already registered in Init()).
        HWND hwnd_wa_art = g_hwnd_winamp.load(std::memory_order_acquire);
        InitCueAlbumArtProvider(hwnd_wa_art, nullptr);

#ifdef _WIN64
        // Backfill hasartwork=1 on existing Local Library CUE records whose artwork is now resolvable.
        if (GetSettings().ml_add_to_local_lib && !active_cue_sheets.empty()) {
            const std::wstring art_ini_dir = GetWacupIniDirectoryForArt(hwnd_wa_art);
            for (const auto& sheet : active_cue_sheets) {
                std::wstring cnorm = NormalizePathForCompare(sheet->cue_path);
                if (g_healed_cue_art_norms.count(cnorm) > 0) continue;
                bool missing_art_flag = false;
                for (const auto& r : all_records) {
                    if (!IsVirtualCueUri(r.filename.c_str())) continue;
                    std::wstring rcue;
                    int rtrk = 0;
                    bool rvirt = false;
                    if (ParseCueUri(r.filename.c_str(), rcue, rtrk, rvirt) &&
                        NormalizePathForCompare(rcue) == cnorm) {
                        if (r.hasartwork <= 0) {
                            missing_art_flag = true;
                            break;
                        }
                    }
                }
                g_healed_cue_art_norms.insert(cnorm);
                if (missing_art_flag && HasCueAlbumArt(*sheet, art_ini_dir)) {
                    DebugLog(L"ReconcileMediaLibraryCueDuplicates: backfilling hasartwork=1 for '%ls'",
                             sheet->cue_path.c_str());
                    AddCueTracksToLocalLibrary(*sheet);
                    g_need_cue_reconcile_followups.store(true, std::memory_order_release);
                    if (g_reconcile_ticks_remaining < 1) g_reconcile_ticks_remaining = 1;
                    ScheduleMediaLibraryReconcile(true);
                    return;
                }
            }
        }
#endif

        // Detect when the user explicitly opened/played a standalone non-CUE file (e.g. .tak / .flac)
        // with NO matching .cue entry in the Playlist Editor. In that case the standalone file must NOT
        // be deleted as a raw CUE duplicate, and once committed to Local Library it supersedes older
        // virtual .cue#NN.cue tracks of the same album slot so switching albums in ML reflects the new choice.
        const std::wstring& active_standalone_path =
            !g_last_played_standalone_raw.empty() ? g_last_played_standalone_raw : g_last_played_standalone_norm;
        const bool explicit_standalone =
            !g_last_played_standalone_norm.empty() &&
            (IsCurrentlyPlayingFileNorm(g_last_played_standalone_norm) ||
             (!g_last_played_standalone_raw.empty() &&
              IsFileInWinampPlaylist(g_last_played_standalone_raw.c_str()))) &&
            !IsCueForAudioFileInPlaylist(active_standalone_path);

        if (remove_dup_audio && !non_cue_filenames.empty() && !active_cue_sheets.empty()) {
            for (const auto& fn : non_cue_filenames) {
                std::wstring fn_norm = NormalizePathForCompare(fn);
                if (explicit_standalone && fn_norm == g_last_played_standalone_norm) {
                    continue;
                }
                bool is_dup = (referenced_audio_norm.count(fn_norm) > 0);
                if (!is_dup) {
                    // Also remove a raw linked single-file album image of an older format if another format of the SAME album
                    // is already present as CUE tracks in Local Library (never remove split individual track files).
                    auto comp = FindCompanionCueForAudioFile(fn);
                    if (comp && comp->files.size() == 1 && comp->tracks.size() > 1) {
                        for (const auto& active_sheet : active_cue_sheets) {
                            if (AreCueSheetsSameAlbumSlot(*comp, *active_sheet)) {
                                is_dup = true;
                                break;
                            }
                        }
                    }
                }
                if (is_dup && rm_seen.insert(fn_norm).second) {
                    raw_dups_to_remove.push_back(fn);
                }
            }
        }

        // If the user explicitly switched from a .cue album back to a standalone file (e.g. .tak image or
        // standalone track of the same album), remove the superseded virtual .cue#NN.cue tracks once the
        // standalone file is live in Local Library.
        std::vector<std::wstring> superseded_cue_tracks_to_remove;
        std::unordered_set<std::wstring> superseded_cue_paths;
        if (explicit_standalone && dedup_album_tracks) {
            const LibraryTrackMeta* active_rec = nullptr;
            for (const auto& r : all_records) {
                if (r.filename_norm == g_last_played_standalone_norm && rm_seen.count(r.filename_norm) == 0) {
                    active_rec = &r;
                    break;
                }
            }
            if (active_rec) {
                auto active_comp = FindCompanionCueForAudioFile(active_rec->filename);
                std::unordered_map<std::wstring, bool> cue_sheet_superseded_cache;
                for (const auto& r : all_records) {
                    if (!IsVirtualCueUri(r.filename.c_str()) || rm_seen.count(r.filename_norm) > 0) {
                        continue;
                    }
                    std::wstring rcue;
                    int rtrk = 0;
                    bool rvirt = false;
                    if (!ParseCueUri(r.filename.c_str(), rcue, rtrk, rvirt) || rcue.empty()) {
                        continue;
                    }
                    std::wstring rcue_norm = NormalizePathForCompare(rcue);
                    bool sheet_matches = false;
                    auto cit = cue_sheet_superseded_cache.find(rcue_norm);
                    if (cit != cue_sheet_superseded_cache.end()) {
                        sheet_matches = cit->second;
                    } else {
                        auto rsheet = GetCachedCueSheet(rcue);
                        if (rsheet && !rsheet->tracks.empty()) {
                            for (const auto& f : rsheet->files) {
                                if (NormalizePathForCompare(f) == active_rec->filename_norm) {
                                    sheet_matches = true;
                                    break;
                                }
                            }
                            if (!sheet_matches && active_comp && active_comp->files.size() == 1 &&
                                active_comp->tracks.size() > 1 &&
                                AreCueSheetsSameAlbumSlot(*active_comp, *rsheet)) {
                                sheet_matches = true;
                            }
                        }
                        cue_sheet_superseded_cache.emplace(rcue_norm, sheet_matches);
                    }
                    bool meta_matches =
                        !sheet_matches && AreSameAlbumGroup(r, *active_rec) &&
                        !(r.disc > 0 && active_rec->disc > 0 && r.disc != active_rec->disc);
                    if (sheet_matches || meta_matches) {
                        if (rm_seen.insert(r.filename_norm).second) {
                            superseded_cue_tracks_to_remove.push_back(r.filename);
                            removed_standalone_norms.push_back(r.filename_norm);
                            superseded_cue_paths.insert(rcue_norm);
                        }
                    }
                }
            }
        }

        // Cross-format deduplication of standalone tracks in the same album.
        StandaloneDedupResult standalone_dedup;
        if (dedup_album_tracks && all_records.size() >= 2) {
            std::vector<LibraryTrackMeta> dedup_input;
            dedup_input.reserve(all_records.size());
            for (const auto& r : all_records) {
                if (rm_seen.count(r.filename_norm) == 0) {
                    dedup_input.push_back(r);
                }
            }
            standalone_dedup = FindDuplicateStandaloneTracksToRemove(dedup_input, g_last_played_standalone_norm);
        }

        int removed_count = 0;
        if (expand_bare_cues) {
            for (const auto& bare_fn : bare_cue_records) {
                if (SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(bare_fn.c_str()), ML_IPC_DB_REMOVEITEMW) == 1) {
                    ++removed_count;
                }
            }
        }
        for (const auto& raw_fn : raw_dups_to_remove) {
            if (SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(raw_fn.c_str()), ML_IPC_DB_REMOVEITEMW) == 1) {
                ++removed_count;
            }
        }
        for (const auto& cue_fn : superseded_cue_tracks_to_remove) {
            if (SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(cue_fn.c_str()), ML_IPC_DB_REMOVEITEMW) == 1) {
                ++removed_count;
                removed_any_dup_in_ml = true;
            }
        }
        for (size_t i = 0; i < standalone_dedup.filenames_to_remove.size(); ++i) {
            const auto& dup_fn = standalone_dedup.filenames_to_remove[i];
            if (SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(dup_fn.c_str()), ML_IPC_DB_REMOVEITEMW) == 1) {
                ++removed_count;
                removed_any_dup_in_ml = true;
                removed_standalone_norms.push_back(standalone_dedup.norms_to_remove[i]);
                rm_seen.insert(standalone_dedup.norms_to_remove[i]);
            }
        }

        int expanded_bare = 0;
        if (expand_bare_cues && !bare_cues_to_expand.empty()) {
            for (const auto& cpath : bare_cues_to_expand) {
                if (explicit_standalone && superseded_cue_paths.count(NormalizePathForCompare(cpath)) > 0) {
                    continue;
                }
                auto sheet = GetCachedCueSheet(cpath);
                if (sheet && AddCueTracksToLocalLibrary(*sheet)) {
                    ++expanded_bare;
                }
            }
        }

        bool view_refreshed_this_pass = false;
        if ((removed_count > 0 && expanded_bare == 0) || updated_fallback_playcount) {
            SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_DB_SYNCDB);
            RefreshMediaLibraryViews(hwnd_ml);
            view_refreshed_this_pass = true;
        } else if (expanded_bare > 0) {
            view_refreshed_this_pass = true;
        }
        if (removed_count > 0 || expanded_bare > 0) {
            DebugLog(L"ReconcileMediaLibraryCueDuplicates: removed=%d (bare=%zu, raw_dups=%zu, superseded_cue=%zu, standalone_dups=%zu), expanded_bare=%d",
                     removed_count, bare_cue_records.size(), raw_dups_to_remove.size(),
                     superseded_cue_tracks_to_remove.size(), standalone_dedup.filenames_to_remove.size(),
                     expanded_bare);
        }

        // Detect brand-new Local Library records added since the previous scan.
        // Stock ml_ll only refreshes the active Local Library view when the newly added file matches the
        // currently selected album/artist sub-filter; if a different album is selected, ml_ll skips refresh
        // completely and the new album/track stays invisible in the UI until a manual view switch or restart.
        bool any_new_record_in_db = false;
        if (g_known_library_initialized) {
            for (const auto& r : all_records) {
                if (rm_seen.count(r.filename_norm) == 0 &&
                    g_known_library_hashes.count(HashWString64(r.filename_norm)) == 0) {
                    any_new_record_in_db = true;
                    break;
                }
            }
        }

        // If a standalone track playback is awaiting commit/album sync, check whether ml_ll has committed it.
        if (!g_pending_sync_for_norm.empty()) {
            const LibraryTrackMeta* found_anchor = nullptr;
            for (const auto& r : all_records) {
                if (r.filename_norm == g_pending_sync_for_norm && rm_seen.count(r.filename_norm) == 0) {
                    found_anchor = &r;
                    break;
                }
            }
            if (found_anchor) {
                const __time64_t now_ts = static_cast<__time64_t>(std::time(nullptr));
                const bool newly_added_at_startup =
                    !g_known_library_initialized &&
                    (g_pending_sync_missing_ticks > 0 ||
                     (found_anchor->lastupd > 0 && now_ts >= found_anchor->lastupd &&
                      (now_ts - found_anchor->lastupd) <= 15));
                const MlViewListSignature cur_lv_sig = CaptureMlViewListSignature(hwnd_ml);
                const bool ml_already_refreshed = DidMlViewAlreadyRefresh(g_pre_play_lv_sig, cur_lv_sig);
                if ((any_new_record_in_db || newly_added_at_startup) && !view_refreshed_this_pass &&
                    !ml_already_refreshed) {
                    RefreshMediaLibraryViews(hwnd_ml);
                    view_refreshed_this_pass = true;
                    DebugLog(L"ReconcileMediaLibraryCueDuplicates: refreshed ML view for newly added track '%ls'",
                             found_anchor->filename.c_str());
                } else if (ml_already_refreshed) {
                    // ml_ll already updated the visible ListView(s) for this track; suppress fallback refresh below.
                    view_refreshed_this_pass = true;
                }

                sync_playing_norm = g_pending_sync_for_norm;
                g_pending_sync_for_norm.clear();
                g_pending_sync_raw_path.clear();
                g_pending_sync_missing_ticks = 0;
                g_pending_sync_fallback_added = false;
                g_pre_play_lv_sig = MlViewListSignature{};
                if (sync_album_playlist) {
                    auto sorted = CollectSortedAlbumTracks(all_records, *found_anchor, rm_seen);
                    sync_album_tracks.reserve(sorted.size());
                    for (const auto& tr : sorted) {
                        AlbumSyncTrack item;
                        item.filename = tr.filename;
                        item.filename_norm = tr.filename_norm;
                        item.display_title = FormatLibraryTrackDisplayTitle(tr);
                        item.length_sec = tr.length;
                        sync_album_tracks.push_back(std::move(item));
                    }
                }
            } else if (!IsMlAutoAddPlaysEnabled()) {
                // Auto-add on play is disabled by user: do not wait or fallback-add.
                g_pending_sync_for_norm.clear();
                g_pending_sync_raw_path.clear();
                g_pending_sync_missing_ticks = 0;
                g_pending_sync_fallback_added = false;
                g_pre_play_lv_sig = MlViewListSignature{};
            } else {
                // Recover from Winamp.dll's native track-switch race (where ML_MSG_PLAYING_FILE is dropped
                // when switching tracks without stop): if ml_ll still hasn't added the actively playing file
                // by tick 2 (~1.25s) and autoaddplays is enabled (and it's not a CUE-paired raw image),
                // invoke ML_IPC_DB_ADDORUPDATEFILEW once with the canonical Unicode long path.
                ++g_pending_sync_missing_ticks;
                if (g_pending_sync_missing_ticks >= 2 && !g_pending_sync_fallback_added &&
                    !g_need_cue_reconcile_followups.load(std::memory_order_acquire) &&
                    !g_pending_sync_raw_path.empty() &&
                    IsCurrentlyPlayingFileNorm(g_pending_sync_for_norm)) {
                    std::wstring add_path = CanonicalizePathIfShortW(g_pending_sync_raw_path);
                    if (FileExistsW(add_path)) {
                        g_pending_sync_fallback_added = true;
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
                            g_fallback_needs_playcount_norm = g_pending_sync_for_norm;
                            SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_DB_SYNCDB);
                            view_refreshed_this_pass = true;
                            if (g_reconcile_ticks_remaining < 2) {
                                g_reconcile_ticks_remaining = 2;
                            }
                            DebugLog(L"ReconcileMediaLibraryCueDuplicates: recovered dropped ml_ll play-add via ML_IPC_DB_ADDORUPDATEFILEW for '%ls'",
                                     add_path.c_str());
                        }
                    }
                }
            }
        }

        if (any_new_record_in_db && !view_refreshed_this_pass) {
            RefreshMediaLibraryViews(hwnd_ml);
            view_refreshed_this_pass = true;
            DebugLog(L"ReconcileMediaLibraryCueDuplicates: refreshed ML view after detecting new Local Library record(s)");
        }

        // Update session snapshot of known Local Library tracks so future newly-added tracks are detected
        // accurately and deleted-then-replayed tracks still trigger an immediate UI refresh.
        std::unordered_set<uint64_t> next_known;
        next_known.reserve(all_records.size() + 16);
        for (const auto& r : all_records) {
            if (rm_seen.count(r.filename_norm) == 0) {
                next_known.insert(HashWString64(r.filename_norm));
            }
        }
        g_known_library_hashes.swap(next_known);
        g_known_library_initialized = true;
    }

    if (!removed_standalone_norms.empty() || (!sync_playing_norm.empty() && sync_album_playlist)) {
        SyncPlaylistEditorWithAlbum(removed_standalone_norms,
                                    sync_playing_norm,
                                    sync_album_tracks,
                                    sync_album_playlist && !sync_playing_norm.empty(),
                                    removed_any_dup_in_ml);
    }
}

void ScheduleMediaLibraryReconcile(bool delayed_followups) {
    HWND hwnd = g_hwnd_winamp.load(std::memory_order_acquire);
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    if (delayed_followups) {
        g_reconcile_followups_requested.store(true, std::memory_order_release);
    }
    if (!g_reconcile_posted.exchange(true, std::memory_order_acq_rel)) {
        if (!PostMessageW(hwnd, WM_APP_ML_RECONCILE, delayed_followups ? 1 : 0, 0)) {
            g_reconcile_posted.store(false, std::memory_order_release);
        }
    }
}

void ClearPendingStandaloneAlbumSync() {
    g_pending_sync_for_norm.clear();
    g_pending_sync_raw_path.clear();
    g_last_played_standalone_norm.clear();
    g_last_played_standalone_raw.clear();
    g_pending_companion_check_path.clear();
    g_pending_sync_missing_ticks = 0;
    g_pending_sync_fallback_added = false;
    g_fallback_needs_playcount_norm.clear();
    g_last_notify_played_norm.clear();
    g_last_notify_played_tick = 0;
    g_pre_play_lv_sig = MlViewListSignature{};
}

void NotifyMediaLibraryCuePlayed(const wchar_t* cue_uri) {
    ClearPendingStandaloneAlbumSync();
    if (!cue_uri || !cue_uri[0]) {
        return;
    }
    if (IsVirtualCueUri(cue_uri) && GetSettings().ml_add_to_local_lib) {
        g_pending_played_cue_uri = cue_uri;
        g_need_cue_reconcile_followups.store(true, std::memory_order_release);
        ScheduleMediaLibraryReconcile(true);
    }
}

void NotifyMediaLibraryFilePlayed(const wchar_t* fn) {
    if (!fn || !fn[0] || IsAnyCueInput(fn)) {
        return;
    }
    g_pending_played_cue_uri.clear();
    if (wcsstr(fn, L"://") != nullptr) {
        ClearPendingStandaloneAlbumSync();
        return;
    }

    // Keep IPC_PLAYING_FILEW completely free of filesystem I/O for normal long paths so we never
    // contend with WACUP's background title-reader / ml_history / ml_local track-switch window.
    std::wstring canonical_fn = CanonicalizePathIfShortW(fn);
    std::wstring norm = NormalizePathForCompare(canonical_fn);
    const ULONGLONG now_tick = GetTickCount64();
    if (!norm.empty() && norm == g_last_notify_played_norm &&
        (now_tick - g_last_notify_played_tick) < 250ULL) {
        // Ignore back-to-back duplicate notifications (IPC_PLAYING_FILEW + ML_MSG_PLAYING_FILE + IPC_PLAYING_FILE)
        // for the same playback event, upgrading any stored 8.3 short path to the canonical long path.
        if (canonical_fn.find(L'~') == std::wstring::npos) {
            if (g_last_played_standalone_raw.find(L'~') != std::wstring::npos) {
                g_last_played_standalone_raw = canonical_fn;
            }
            if (g_pending_sync_raw_path.find(L'~') != std::wstring::npos) {
                g_pending_sync_raw_path = canonical_fn;
            }
        }
        return;
    }
    g_last_notify_played_norm = norm;
    g_last_notify_played_tick = now_tick;

    g_need_cue_reconcile_followups.store(false, std::memory_order_release);
    g_pending_sync_missing_ticks = 0;
    g_pending_sync_fallback_added = false;
    g_last_played_standalone_norm = norm;
    g_last_played_standalone_raw = canonical_fn;
    if (GetSettings().remove_dup_audio) {
        g_pending_companion_check_path = canonical_fn;
    } else {
        g_pending_companion_check_path.clear();
    }
    // Always track standalone playback so we recover dropped ml_ll play-adds and refresh Local Library UI
    // immediately when a new track enters the database (gated inside timer by IsMlAutoAddPlaysEnabled()).
    g_pending_sync_for_norm = norm;
    g_pending_sync_raw_path = canonical_fn;
    g_pre_play_lv_sig = CaptureMlViewListSignature(GetMediaLibraryHwnd());

    ScheduleMediaLibraryReconcile(true);
}

void NotifyMediaLibraryBareCueQueried(const wchar_t* cue_path) {
    if (!cue_path || !cue_path[0] || !IsBareCueFile(cue_path)) {
        return;
    }
    if (GetSettings().auto_expand || GetSettings().remove_dup_audio) {
        g_need_cue_reconcile_followups.store(true, std::memory_order_release);
        ScheduleMediaLibraryReconcile(true);
    }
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

    PlaylistMatchResult match = ResolveMediaLibraryPlaylistAction(hwnd_ml, *sheet);
    if (!match.replace_m3u8_path.empty()) {
        bool pl_ok = false;
        if (match.exact_same_cue && skip_if_duplicate && !LooksLikeLegacyMojibake(match.name)) {
            DebugLog(L"ImportCuePlaylistToMediaLibrary: playlist '%ls' for this .cue already exists, skipping",
                     match.name.c_str());
            pl_ok = true;
        } else {
            int total_sec = 0;
            if (WriteM3u8ToPath(match.replace_m3u8_path, *sheet, GetSettings().stop_at_pregap, total_sec)) {
                pl_ok = true;
                DebugLog(L"ImportCuePlaylistToMediaLibrary: replaced playlist '%ls' (%ls) in place (tracks=%zu, sec=%d)",
                         match.name.c_str(), match.replace_m3u8_path.c_str(), sheet->tracks.size(), total_sec);
                RefreshMediaLibraryViews(hwnd_ml);
            } else {
                DebugLog(L"ImportCuePlaylistToMediaLibrary: failed to overwrite managed playlist '%ls'",
                         match.replace_m3u8_path.c_str());
            }
        }
        bool db_ok = false;
        if (also_add_to_local_library) {
            db_ok = AddCueTracksToLocalLibrary(*sheet);
        }
        if ((pl_ok || db_ok) && show_and_switch) {
            SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_ENSURE_VISIBLE);
        }
        return pl_ok || db_ok;
    }

    std::wstring temp_m3u8;
    int total_sec = 0;
    if (!WriteTempM3u8ForCue(*sheet, GetSettings().stop_at_pregap, temp_m3u8, total_sec)) {
        DebugLog(L"ImportCuePlaylistToMediaLibrary: failed to write temp m3u8");
        return false;
    }

    mlAddPlaylist ap = {};
    ap.size = sizeof(ap);
    ap.playlistName = match.name.c_str();
    ap.filename = temp_m3u8.c_str();
    ap.flags = PL_FLAGS_IMPORT | (show_and_switch ? (PL_FLAG_SHOW | PL_FLAG_SWITCH) : 0);
    ap.numItems = static_cast<int>(sheet->tracks.size());
    ap.length = total_sec;

    LRESULT res = SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&ap), ML_IPC_PLAYLIST_ADD);
    DebugLog(L"ML_IPC_PLAYLIST_ADD('%ls', tracks=%d, sec=%d) -> %ld",
             match.name.c_str(), ap.numItems, ap.length, static_cast<long>(res));

    // Delete temporary import file (ml_playlists made a managed copy due to PL_FLAGS_IMPORT)
    DeleteFileW(temp_m3u8.c_str());

    const bool pl_ok = (res > 0);
    bool db_ok = false;
    if (also_add_to_local_library) {
        db_ok = AddCueTracksToLocalLibrary(*sheet);
    }

    if ((pl_ok || db_ok) && show_and_switch) {
        SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_ENSURE_VISIBLE);
    }

    return pl_ok || db_ok;
}

void PromptImportCuePlaylistToMediaLibrary(HWND hwnd_parent, bool import_playlist, bool db_only,
                                           int add_to_local_lib_override) {
    std::vector<wchar_t> buf(32768, 0);
    HWND hwnd_owner = hwnd_parent ? hwnd_parent : g_hwnd_winamp.load(std::memory_order_acquire);

    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = hwnd_owner;
    ofn.lpstrFilter = L"CUE Sheet Files (*.cue)\0*.cue\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf.data();
    ofn.nMaxFile = static_cast<DWORD>(buf.size());
    ofn.lpstrTitle = db_only ? L"Add CUE Sheet Tracks to Local Library"
                             : L"Import CUE Sheet Playlist to Media Library";
    ofn.Flags = OFN_EXPLORER | OFN_FILEMUSTEXIST | OFN_ALLOWMULTISELECT | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;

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

    const bool also_add_to_db =
        (add_to_local_lib_override >= 0) ? (add_to_local_lib_override != 0) : GetSettings().ml_add_to_local_lib;

    int ok_count = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        bool is_last = (i + 1 == files.size());
        if (db_only) {
            auto sheet = GetCachedCueSheet(files[i]);
            if (sheet && AddCueTracksToLocalLibrary(*sheet)) {
                ++ok_count;
            }
        } else if (import_playlist) {
            if (ImportCuePlaylistToMediaLibrary(files[i], also_add_to_db, is_last, false)) {
                ++ok_count;
            }
        }
    }

    if (ok_count == 0) {
        MessageBoxW(hwnd_owner,
                    L"Could not import the selected CUE file(s) into Media Library.\r\n"
                    L"Make sure Media Library (ml_playlists / ml_ll) is loaded and the CUE file is valid.",
                    L"CUE Sheet Import", MB_OK | MB_ICONWARNING);
    }
}

} // namespace cuesheet
