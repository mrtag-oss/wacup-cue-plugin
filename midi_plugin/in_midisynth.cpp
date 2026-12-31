#define UNICODE_INPUT_PLUGIN

#include "../sdk/Winamp/in2.h"
#include "../sdk/Winamp/wa_ipc.h"
#include "../sdk/gen_ml/ml.h"

#include "dls_loader.h"
#include "midi_dialogs.h"
#include "midi_parser.h"
#include "midi_settings.h"
#include "synth_engine.h"
#include "winmm_midi.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace midisynth {

namespace {

HINSTANCE g_hinst = nullptr;

// Optional file logging controlled strictly by WACUP_MIDI_LOG environment variable.
void MidiLog(const wchar_t* fmt, ...) {
    static std::once_flag s_once;
    static std::wstring s_log_path;
    static std::mutex s_log_mtx;
    std::call_once(s_once, []() {
        wchar_t buf[MAX_PATH * 2] = {};
        DWORD n = GetEnvironmentVariableW(L"WACUP_MIDI_LOG", buf, _countof(buf));
        if (n > 0 && n < _countof(buf)) s_log_path = buf;
    });
    if (s_log_path.empty()) return;

    wchar_t msg[1024] = {};
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(msg, _countof(msg), _TRUNCATE, fmt, ap);
    va_end(ap);

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t line[1200] = {};
    _snwprintf_s(line, _countof(line), _TRUNCATE, L"[%02u:%02u:%02u.%03u] %ls\r\n",
                 st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, msg);

    std::lock_guard<std::mutex> lock(s_log_mtx);
    HANDLE h = CreateFileW(s_log_path.c_str(), FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        int u8len = WideCharToMultiByte(CP_UTF8, 0, line, -1, nullptr, 0, nullptr, nullptr);
        if (u8len > 1) {
            std::string u8(static_cast<size_t>(u8len - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, line, -1, &u8[0], u8len, nullptr, nullptr);
            DWORD wr = 0;
            WriteFile(h, u8.data(), static_cast<DWORD>(u8.size()), &wr, nullptr);
        }
        CloseHandle(h);
    }
}

void CopyWideSafe(wchar_t* dest, size_t destlen, const std::wstring& src) {
    if (!dest || destlen == 0) return;
    size_t n = std::min(src.size(), destlen - 1);
    if (n > 0) std::wmemcpy(dest, src.data(), n);
    dest[n] = L'\0';
}

std::wstring GetDllDirectory() {
    wchar_t path[MAX_PATH * 2] = {};
    if (g_hinst && GetModuleFileNameW(g_hinst, path, _countof(path)) > 0) {
        std::wstring s(path);
        auto pos = s.find_last_of(L"\\/");
        if (pos != std::wstring::npos) return s.substr(0, pos);
    }
    return L".";
}

// Forward declaration of g_mod
extern In_Module g_mod;

// ---- Settings persistence ----

std::mutex g_settings_mtx;
PluginSettings g_settings;
bool g_settings_loaded = false;

std::wstring ComputeIniPath() {
    if (g_mod.hMainWindow && IsWindow(g_mod.hMainWindow)) {
        const wchar_t* ini_dir = reinterpret_cast<const wchar_t*>(
            SendMessageW(g_mod.hMainWindow, WM_WA_IPC, 0, IPC_GETINIDIRECTORYW));
        if (ini_dir && ini_dir[0]) {
            std::wstring p(ini_dir);
            if (!p.empty() && p.back() != L'\\' && p.back() != L'/') p += L'\\';
            p += L"Plugins";
            CreateDirectoryW(p.c_str(), nullptr);
            p += L"\\in_midisynth.ini";
            return p;
        }
    }
    return GetDllDirectory() + L"\\in_midisynth.ini";
}

void LoadSettingsLocked() {
    std::wstring ini = ComputeIniPath();
    const wchar_t* sec = L"in_midisynth";

    int backend = GetPrivateProfileIntW(sec, L"output_mode", 0, ini.c_str());
    g_settings.backend = (backend == 1) ? OutputBackend::SystemWinMm : OutputBackend::SoftwarePcm;

    wchar_t buf[MAX_PATH * 2] = {};
    GetPrivateProfileStringW(sec, L"soundbank_path", L"", buf, _countof(buf), ini.c_str());
    g_settings.soundbank_path = buf;

    int sr = GetPrivateProfileIntW(sec, L"sample_rate", 44100, ini.c_str());
    g_settings.sample_rate = (sr == 48000 || sr == 96000) ? sr : 44100;

    int poly = GetPrivateProfileIntW(sec, L"max_polyphony", 256, ini.c_str());
    g_settings.max_polyphony = std::max(64, std::min(512, poly));

    int gain = GetPrivateProfileIntW(sec, L"gain_tenths_db", 0, ini.c_str());
    g_settings.gain_tenths_db = std::max(-120, std::min(120, gain));

    g_settings.reverb_enabled = (GetPrivateProfileIntW(sec, L"reverb_enabled", 1, ini.c_str()) != 0);
    int rev = GetPrivateProfileIntW(sec, L"reverb_wet_pct", 22, ini.c_str());
    g_settings.reverb_wet_pct = std::max(0, std::min(60, rev));

    g_settings.loop_playback = (GetPrivateProfileIntW(sec, L"loop_playback", 0, ini.c_str()) != 0);
    g_settings.auto_add_playlist_to_ml = (GetPrivateProfileIntW(sec, L"auto_add_playlist_to_ml", 1, ini.c_str()) != 0);

    int dev = GetPrivateProfileIntW(sec, L"winmm_device_id", -1, ini.c_str());
    g_settings.winmm_device_id = (dev < 0) ? MIDI_MAPPER : static_cast<UINT>(dev);

    buf[0] = L'\0';
    GetPrivateProfileStringW(sec, L"winmm_device_name", L"", buf, _countof(buf), ini.c_str());
    g_settings.winmm_device_name = buf;

    g_settings_loaded = true;
}

void SaveSettingsLocked() {
    std::wstring ini = ComputeIniPath();
    // Create new INI with UTF-16LE BOM so Unicode SoundFont paths round-trip losslessly.
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        HANDLE h = CreateFileW(ini.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) {
            const uint8_t bom[2] = {0xFF, 0xFE};
            DWORD wr = 0;
            WriteFile(h, bom, 2, &wr, nullptr);
            CloseHandle(h);
        }
    }
    const wchar_t* sec = L"in_midisynth";
    auto write_int = [&](const wchar_t* key, int val) {
        wchar_t b[32];
        wsprintfW(b, L"%d", val);
        WritePrivateProfileStringW(sec, key, b, ini.c_str());
    };

    write_int(L"output_mode", static_cast<int>(g_settings.backend));
    WritePrivateProfileStringW(sec, L"soundbank_path", g_settings.soundbank_path.c_str(), ini.c_str());
    write_int(L"sample_rate", g_settings.sample_rate);
    write_int(L"max_polyphony", g_settings.max_polyphony);
    write_int(L"gain_tenths_db", g_settings.gain_tenths_db);
    write_int(L"reverb_enabled", g_settings.reverb_enabled ? 1 : 0);
    write_int(L"reverb_wet_pct", g_settings.reverb_wet_pct);
    write_int(L"loop_playback", g_settings.loop_playback ? 1 : 0);
    write_int(L"auto_add_playlist_to_ml", g_settings.auto_add_playlist_to_ml ? 1 : 0);
    int dev = (g_settings.winmm_device_id == MIDI_MAPPER) ? -1 : static_cast<int>(g_settings.winmm_device_id);
    write_int(L"winmm_device_id", dev);
    WritePrivateProfileStringW(sec, L"winmm_device_name", g_settings.winmm_device_name.c_str(), ini.c_str());
}

// ---- Small LRU metadata cache (avoids repeated disk reads during playlist/ML queries) ----

struct CachedInfo {
    std::wstring path;
    uint64_t mtime = 0;
    uint64_t size = 0;
    MidiSongInfo info;
};

std::mutex g_info_cache_mtx;
std::deque<CachedInfo> g_info_cache;
constexpr size_t kMaxInfoCache = 24;

bool GetMidiFileInfoCached(const std::wstring& path, MidiSongInfo& out_info) {
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    uint64_t mt = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                  fad.ftLastWriteTime.dwLowDateTime;
    uint64_t sz = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
                  fad.nFileSizeLow;

    {
        std::lock_guard<std::mutex> lock(g_info_cache_mtx);
        for (const auto& entry : g_info_cache) {
            if (entry.path == path && entry.mtime == mt && entry.size == sz) {
                out_info = entry.info;
                return true;
            }
        }
    }

    MidiSongInfo parsed;
    if (!ParseMidiFileInfo(path, parsed)) {
        return false;
    }
    out_info = parsed;

    {
        std::lock_guard<std::mutex> lock(g_info_cache_mtx);
        if (g_info_cache.size() >= kMaxInfoCache) g_info_cache.pop_front();
        g_info_cache.push_back({path, mt, sz, std::move(parsed)});
    }
    return true;
}

void ClearInfoCache() {
    std::lock_guard<std::mutex> lock(g_info_cache_mtx);
    g_info_cache.clear();
}

// ---- Active playback state ----

struct PlaybackState {
    std::wstring current_file;
    std::wstring current_title;
    std::atomic<int> duration_ms{0};
    int sample_rate = 44100;
    bool using_winmm = false;
    bool out_opened = false;
    bool savsa_inited = false;

    std::atomic<bool> paused{false};
    std::atomic<bool> kill_thread{false};
    std::atomic<bool> loop_playback{false};
    std::atomic<uint32_t> live_settings_gen{0};
    std::atomic<int> seek_needed{-1};
    std::atomic<int> decode_pos_ms{0};
    std::atomic<int> last_volume{255};
    std::atomic<int> last_pan{0};

    std::unique_ptr<MidiSoftwareSynth> pcm_synth;
    WinMmMidiPlayer winmm_player;
    std::thread decode_thread;
};

PlaybackState g_play;
std::mutex g_meta_mtx;

// ---- Deferred Media Library auto-add & track-number backfill for MIDI tracks ----

constexpr UINT WM_APP_SYNC_MIDI_ML = WM_APP + 0x51;
constexpr UINT_PTR kTimerMlSync = 0x4D494449;
constexpr UINT_PTR kTimerMlBackfill = 0x4D49444A;
constexpr wchar_t kMlHelperClass[] = L"WacupMidiMlHelperWnd";

HWND g_ml_helper_hwnd = nullptr;
ATOM g_ml_helper_atom = 0;
LRESULT g_ipc_lib_get_wnd = 0;
int g_ml_sync_retries = 0;
int g_ml_backfill_retries = 0;

std::wstring NormalizeLocalPathKey(const std::wstring& p) {
    if (p.empty()) return L"";
    wchar_t buf[4096];
    DWORD n = GetFullPathNameW(p.c_str(), 4096, buf, nullptr);
    std::wstring out = (n > 0 && n < 4096) ? std::wstring(buf, n) : p;
    if (out.find(L'~') != std::wstring::npos) {
        DWORD ln = GetLongPathNameW(out.c_str(), buf, 4096);
        if (ln > 0 && ln < 4096) {
            out.assign(buf, ln);
        }
    }
    for (wchar_t& ch : out) {
        if (ch == L'/') ch = L'\\';
    }
    if (!out.empty()) {
        CharLowerBuffW(&out[0], static_cast<DWORD>(out.size()));
    }
    return out;
}

std::wstring GetParentFolderDisplayName(const wchar_t* path) {
    if (!path || !path[0]) return L"";
    std::wstring s(path);
    for (wchar_t& ch : s) {
        if (ch == L'/') ch = L'\\';
    }
    auto sl = s.find_last_of(L'\\');
    if (sl == std::wstring::npos || sl == 0) return L"";
    std::wstring dir = s.substr(0, sl);
    while (dir.size() > 1 && dir.back() == L'\\') dir.pop_back();
    if (dir.size() == 2 && dir[1] == L':') return L""; // drive root like C:
    auto prev = dir.find_last_of(L'\\');
    std::wstring leaf = (prev == std::wstring::npos) ? dir : dir.substr(prev + 1);
    if (leaf.empty() || (leaf.size() == 2 && leaf[1] == L':')) return L"";
    return leaf;
}

std::wstring ParentDirKey(const std::wstring& p) {
    std::wstring key = NormalizeLocalPathKey(p);
    auto sl = key.find_last_of(L'\\');
    if (sl != std::wstring::npos) key.resize(sl);
    return key;
}

std::wstring TrimLowerW(const wchar_t* s) {
    if (!s || !s[0]) return L"";
    std::wstring out(s);
    size_t a = 0;
    while (a < out.size() && (out[a] == L' ' || out[a] == L'\t')) ++a;
    size_t b = out.size();
    while (b > a && (out[b - 1] == L' ' || out[b - 1] == L'\t')) --b;
    out = out.substr(a, b - a);
    if (!out.empty()) {
        CharLowerBuffW(&out[0], static_cast<DWORD>(out.size()));
    }
    return out;
}

HWND GetMediaLibraryHwnd() {
    HWND hw = g_mod.hMainWindow;
    if (!hw || !IsWindow(hw)) return nullptr;

    if (g_ipc_lib_get_wnd <= 65536) {
        g_ipc_lib_get_wnd = SendMessageW(hw, WM_WA_IPC,
                                         reinterpret_cast<WPARAM>("LibraryGetWnd"),
                                         IPC_REGISTER_WINAMP_IPCMESSAGE);
    }
    if (g_ipc_lib_get_wnd > 65536) {
        HWND h = reinterpret_cast<HWND>(SendMessageW(hw, WM_WA_IPC, 0, g_ipc_lib_get_wnd));
        if (h && IsWindow(h)) return h;
    }
    // WACUP x64 integrates Media Library directly into Winamp.dll (IPC_GETWND wParam=4).
    HWND h_wacup = reinterpret_cast<HWND>(SendMessageW(hw, WM_WA_IPC, 4, IPC_GETWND));
    if (h_wacup && IsWindow(h_wacup)) return h_wacup;
    return nullptr;
}

void RefreshMediaLibraryViews(HWND hwnd_ml) {
    if (!hwnd_ml || !IsWindow(hwnd_ml)) return;
    HWND cur_view = reinterpret_cast<HWND>(SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_GETCURRENTVIEW));
    if (!cur_view || !IsWindow(cur_view)) {
        cur_view = GetDlgItem(hwnd_ml, 1337);
    }
    if (cur_view && IsWindow(cur_view)) {
        PostMessageW(cur_view, WM_ML_CHILDIPC, 0, ML_CHILDIPC_REFRESH_SEARCH);
    }
}

std::wstring EscapeNdeQueryValue(const std::wstring& s) {
    std::wstring out;
    out.reserve(s.size() + 8);
    for (wchar_t ch : s) {
        switch (ch) {
        case L'%': out += L"%25"; break;
        case L'"': out += L"%22"; break;
        case L'\'': out += L"%27"; break;
        case L'[': out += L"%5B"; break;
        case L']': out += L"%5D"; break;
        default: out.push_back(ch); break;
        }
    }
    return out;
}

// Checks whether a file exists in Local Library (and optionally whether its track number is missing).
// Uses ML_IPC_DB_RUNQUERYW rather than ML_IPC_DB_RUNQUERY_FILENAMEW to avoid WACUP x64 ml_ll.dll's
// playing-item cache bug where allocRecordList resets results.Size to 0 for the currently playing file.
bool IsFileInLocalLibrary(HWND hwnd_ml, const std::wstring& path, bool* out_missing_track = nullptr) {
    if (out_missing_track) *out_missing_track = false;
    if (!hwnd_ml || path.empty()) return false;

    {
        std::wstring qstr = L"filename=\"" + EscapeNdeQueryValue(path) + L"\"";
        mlQueryStructW q = {};
        q.query = &qstr[0];
        q.max_results = 1;
        SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_RUNQUERYW);
        bool found = (q.results.Items != nullptr && q.results.Size > 0);
        if (found && out_missing_track) {
            *out_missing_track = (q.results.Items[0].track <= 0);
        }
        if (q.results.Items) {
            SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_FREEQUERYRESULTSW);
        }
        return found;
    }
}

// Backfills missing trackno values for Local Library MIDI entries so ml_ll.dll's unstable
// shortsort/qsort_s never swaps or scrambles tracks on album switch or double-click.
bool BackfillMissingMidiTrackNumbers(HWND hwnd_ml) {
    if (!hwnd_ml || !IsWindow(hwnd_ml)) return false;

    wchar_t qstr[] =
        L"(trackno ISEMPTY)&((filename ENDS \".mid\")|(filename ENDS \".midi\")|"
        L"(filename ENDS \".rmi\")|(filename ENDS \".rmid\")|"
        L"(filename ENDS \".kar\")|(filename ENDS \".smf\"))";
    mlQueryStructW q = {};
    q.query = qstr;
    q.max_results = 0;
    SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_RUNQUERYW);
    if (!q.results.Items || q.results.Size <= 0) {
        if (q.results.Items) {
            SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_FREEQUERYRESULTSW);
        }
        return true;
    }

    // Group trackless MIDI items by album (or parent folder if album is empty)
    std::unordered_map<std::wstring, std::vector<int>> groups;
    for (int i = 0; i < q.results.Size; ++i) {
        const itemRecordW& rec = q.results.Items[i];
        if (!rec.filename || !rec.filename[0] || !IsMidiExtension(rec.filename)) continue;
        if (rec.track > 0) continue;
        std::wstring gkey = TrimLowerW(rec.album);
        if (gkey.empty()) gkey = ParentDirKey(rec.filename);
        groups[gkey].push_back(i);
    }

    int updated = 0;
    for (auto& kv : groups) {
        auto& idxs = kv.second;
        std::unordered_map<int, int> assigned;
        std::unordered_set<int> used_nums;
        std::vector<int> unnumbered;

        // Pass 1: Infer track number directly from filename (e.g. level1.mid -> 1, 02 - Boss.mid -> 2)
        for (int idx : idxs) {
            const itemRecordW& rec = q.results.Items[idx];
            int inferred = InferTrackNumberFromFilename(rec.filename);
            if (inferred > 0) {
                assigned[idx] = inferred;
                used_nums.insert(inferred);
            } else {
                unnumbered.push_back(idx);
            }
        }

        // Pass 2: For multi-track albums with non-numbered MIDI filenames (e.g. alpha.mid, beta.mid),
        // assign deterministic sequential track numbers in natural filename order so ml_ll never swaps them.
        if (!unnumbered.empty() && idxs.size() >= 2) {
            std::sort(unnumbered.begin(), unnumbered.end(), [&](int a, int b) {
                const wchar_t* fa = q.results.Items[a].filename;
                const wchar_t* fb = q.results.Items[b].filename;
                return NaturalCompareNoCaseW(fa ? fa : L"", fb ? fb : L"") < 0;
            });
            int next_num = 1;
            for (int idx : unnumbered) {
                while (used_nums.count(next_num) > 0) ++next_num;
                assigned[idx] = next_num;
                used_nums.insert(next_num);
                ++next_num;
            }
        }

        for (int idx : idxs) {
            auto it = assigned.find(idx);
            if (it == assigned.end() || it->second <= 0) continue;
            itemRecordW& rec = q.results.Items[idx];
            rec.track = it->second;
            LRESULT res = SendMessageW(hwnd_ml, WM_ML_IPC,
                                       reinterpret_cast<WPARAM>(&rec),
                                       ML_IPC_DB_UPDATEITEMW);
            if (res == 1) {
                ++updated;
            }
        }
    }

    SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_FREEQUERYRESULTSW);

    if (updated > 0) {
        SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_DB_SYNCDB);
        RefreshMediaLibraryViews(hwnd_ml);
        MidiLog(L"BackfillMissingMidiTrackNumbers: set trackno for %d MIDI tracks in Local Library", updated);
    }
    return true;
}

bool RunAutoAddPlaylistMidisToMediaLibrary() {
    if (!GetPluginSettings().auto_add_playlist_to_ml) return true;
    HWND hw = g_mod.hMainWindow;
    if (!hw || !IsWindow(hw)) return true;

    HWND hwnd_ml = GetMediaLibraryHwnd();
    if (!hwnd_ml) return false;  // ML not ready yet; caller may retry

    std::vector<std::wstring> midi_files;
    std::unordered_set<std::wstring> seen;
    constexpr size_t kMaxBatch = 500;
    bool has_non_midi_in_pe = false;
    bool single_midi_folder = true;
    std::wstring same_dir_key;

    auto consider = [&](const wchar_t* fn, bool from_playlist) {
        if (!fn || !fn[0]) return;
        if (wcsstr(fn, L"://") != nullptr) {
            if (from_playlist) has_non_midi_in_pe = true;
            return;
        }
        std::wstring s(fn);
        if (!IsMidiExtension(s)) {
            if (from_playlist) has_non_midi_in_pe = true;
            return;
        }
        if (midi_files.size() >= kMaxBatch) {
            single_midi_folder = false;
            return;
        }
        std::wstring key = NormalizeLocalPathKey(s);
        if (!seen.insert(key).second) return;
        DWORD attrs = GetFileAttributesW(s.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) return;
        std::wstring dir_key = ParentDirKey(s);
        if (same_dir_key.empty()) {
            same_dir_key = dir_key;
        } else if (dir_key != same_dir_key) {
            single_midi_folder = false;
        }
        midi_files.push_back(std::move(s));
    };

    int total = static_cast<int>(SendMessageW(hw, WM_WA_IPC, 0, IPC_GETLISTLENGTH));
    for (int i = 0; i < total && midi_files.size() < kMaxBatch; ++i) {
        const wchar_t* fn = reinterpret_cast<const wchar_t*>(
            SendMessageW(hw, WM_WA_IPC, static_cast<WPARAM>(i), IPC_GETPLAYLISTFILEW));
        consider(fn, true);
    }
    if (total >= static_cast<int>(kMaxBatch)) {
        single_midi_folder = false;
    }
    {
        std::lock_guard<std::mutex> lock(g_meta_mtx);
        if (!g_play.current_file.empty()) consider(g_play.current_file.c_str(), false);
    }

    if (midi_files.empty()) return true;

    int added = 0;
    int ensured_in_ml = 0;
    bool need_backfill = false;
    for (const auto& f : midi_files) {
        bool missing_trk = false;
        if (IsFileInLocalLibrary(hwnd_ml, f, &missing_trk)) {
            ++ensured_in_ml;
            if (missing_trk) need_backfill = true;
            continue;
        }
        std::wstring mutable_path = f;
        LMDB_FILE_ADD_INFOW add_info = {};
        add_info.fileName = &mutable_path[0];
        add_info.meta_mode = -1;
        add_info.gues_mode = -1;
        LRESULT res = SendMessageW(hwnd_ml, WM_ML_IPC,
                                   reinterpret_cast<WPARAM>(&add_info),
                                   ML_IPC_DB_ADDORUPDATEFILEW);
        if (res == 1) {
            ++added;
            ++ensured_in_ml;
            if (InferTrackNumberFromFilename(f) <= 0) {
                need_backfill = true;
            }
        }
    }

    // When the Playlist Editor exclusively holds MIDI track(s) from a single folder (e.g. switching
    // from an entire MIDI folder to a single track or subset), prune other MIDI tracks from that same
    // folder in Local Library so switching albums and double-clicking opens the exact active subset.
    int removed = 0;
    if (total > 0 && !has_non_midi_in_pe && single_midi_folder && !same_dir_key.empty() && ensured_in_ml > 0) {
        wchar_t qstr[] =
            L"(filename ENDS \".mid\")|(filename ENDS \".midi\")|"
            L"(filename ENDS \".rmi\")|(filename ENDS \".rmid\")|"
            L"(filename ENDS \".kar\")|(filename ENDS \".smf\")";
        mlQueryStructW q = {};
        q.query = qstr;
        q.max_results = 0;
        SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_RUNQUERYW);
        std::vector<std::wstring> to_remove;
        if (q.results.Items && q.results.Size > 0) {
            for (int i = 0; i < q.results.Size; ++i) {
                const wchar_t* rfn = q.results.Items[i].filename;
                if (!rfn || !rfn[0] || !IsMidiExtension(rfn)) continue;
                std::wstring rs(rfn);
                if (ParentDirKey(rs) != same_dir_key) continue;
                if (seen.count(NormalizeLocalPathKey(rs)) == 0) {
                    to_remove.push_back(std::move(rs));
                }
            }
        }
        if (q.results.Items) {
            SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(&q), ML_IPC_DB_FREEQUERYRESULTSW);
        }
        for (const auto& rm_path : to_remove) {
            if (SendMessageW(hwnd_ml, WM_ML_IPC, reinterpret_cast<WPARAM>(rm_path.c_str()),
                             ML_IPC_DB_REMOVEITEMW) == 1) {
                ++removed;
            }
        }
    }

    if (added > 0 || removed > 0) {
        SendMessageW(hwnd_ml, WM_ML_IPC, 0, ML_IPC_DB_SYNCDB);
        RefreshMediaLibraryViews(hwnd_ml);
        MidiLog(L"AutoAddPlaylistMidisToMediaLibrary: added=%d removed=%d (active=%zu MIDI tracks)",
                added, removed, midi_files.size());
    }
    if (need_backfill) {
        BackfillMissingMidiTrackNumbers(hwnd_ml);
    }
    return true;
}

LRESULT CALLBACK MlHelperWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_APP_SYNC_MIDI_ML) {
        g_ml_sync_retries = 0;
        SetTimer(hwnd, kTimerMlSync, 300, nullptr);
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerMlSync) {
        KillTimer(hwnd, kTimerMlSync);
        if (!RunAutoAddPlaylistMidisToMediaLibrary() && g_ml_sync_retries < 6) {
            ++g_ml_sync_retries;
            SetTimer(hwnd, kTimerMlSync, 600, nullptr);
        }
        return 0;
    }
    if (msg == WM_TIMER && wParam == kTimerMlBackfill) {
        KillTimer(hwnd, kTimerMlBackfill);
        HWND hwnd_ml = GetMediaLibraryHwnd();
        if (hwnd_ml) {
            BackfillMissingMidiTrackNumbers(hwnd_ml);
        } else if (g_ml_backfill_retries < 12) {
            ++g_ml_backfill_retries;
            SetTimer(hwnd, kTimerMlBackfill, 500, nullptr);
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void InitMlHelperWindow() {
    if (g_ml_helper_hwnd && IsWindow(g_ml_helper_hwnd)) return;
    HINSTANCE hi = g_hinst ? g_hinst : GetModuleHandleW(nullptr);
    WNDCLASSW wc = {};
    wc.lpfnWndProc = MlHelperWndProc;
    wc.hInstance = hi;
    wc.lpszClassName = kMlHelperClass;
    g_ml_helper_atom = RegisterClassW(&wc);
    g_ml_helper_hwnd = CreateWindowExW(0, kMlHelperClass, L"", 0, 0, 0, 0, 0,
                                       HWND_MESSAGE, nullptr, hi, nullptr);
    if (g_ml_helper_hwnd) {
        g_ml_backfill_retries = 0;
        SetTimer(g_ml_helper_hwnd, kTimerMlBackfill, 500, nullptr);
    }
}

void ShutdownMlHelperWindow() {
    if (g_ml_helper_hwnd && IsWindow(g_ml_helper_hwnd)) {
        KillTimer(g_ml_helper_hwnd, kTimerMlSync);
        KillTimer(g_ml_helper_hwnd, kTimerMlBackfill);
        DestroyWindow(g_ml_helper_hwnd);
    }
    g_ml_helper_hwnd = nullptr;
    if (g_ml_helper_atom) {
        HINSTANCE hi = g_hinst ? g_hinst : GetModuleHandleW(nullptr);
        UnregisterClassW(kMlHelperClass, hi);
        g_ml_helper_atom = 0;
    }
    g_ipc_lib_get_wnd = 0;
}

void ScheduleAutoAddPlaylistMidis() {
    if (g_ml_helper_hwnd && IsWindow(g_ml_helper_hwnd)) {
        PostMessageW(g_ml_helper_hwnd, WM_APP_SYNC_MIDI_ML, 0, 0);
    }
}

// Plugin description & file extensions
// Note: Under UNICODE_INPUT_PLUGIN (IN_VER_U), In_Module::description is UTF-16LE on BOTH x86 and x64,
// while FileExtensions is UTF-16LE on WACUP x64 and ANSI on classic x86.
#ifdef _WIN64
wchar_t g_plugin_desc_init[] = L"wacup(in_midisynth.dll) MIDI Synthesizer Plug-in v1.0";
wchar_t g_plugin_desc[] = L"MIDI Synthesizer Plug-in v1.0 (x64)";
wchar_t g_file_exts[] =
    L"MID;MIDI;RMI;RMID;KAR;SMF\0MIDI Audio Files (*.MID;*.MIDI;*.RMI;*.RMID;*.KAR;*.SMF)\0";
#else
wchar_t g_plugin_desc[] = L"MIDI Synthesizer Plug-in v1.0 (x86)";
char g_file_exts[] =
    "MID;MIDI;RMI;RMID;KAR;SMF\0MIDI Audio Files (*.MID;*.MIDI;*.RMI;*.RMID;*.KAR;*.SMF)\0";
#endif

// Forward declarations of In_Module callbacks
void __cdecl Config(HWND hwndParent);
void __cdecl About(HWND hwndParent);
int __cdecl Init();
void __cdecl Quit();
void __cdecl GetFileInfo(const in_char* file, in_char* title, int* length_in_ms);
int __cdecl InfoBox(const in_char* file, HWND hwndParent);
int __cdecl IsOurFile(const in_char* fn);
int __cdecl Play(const in_char* fn);
void __cdecl Pause();
void __cdecl UnPause();
#ifdef _WIN64
void __cdecl PauseX64(int paused);
#endif
int __cdecl IsPaused();
void __cdecl Stop();
int __cdecl GetLength();
int __cdecl GetOutputTime();
void __cdecl SetOutputTime(int time_in_ms);
void __cdecl SetVolume(int volume);
void __cdecl SetPan(int pan);
#ifndef _WIN64
void __cdecl EQSet(int on, char data[10], int preamp);
#endif

#ifdef _WIN64
In_Module g_mod = {
    static_cast<int>(IN_VER_RET),
    IN_MODULE_WACUP_FLAG_GET_EXTENDED_FILE_INFO |
        IN_MODULE_WACUP_FLAG_EXTENDED_READ |
        IN_MODULE_WACUP_FLAG_EXTENDED_READ_FLOAT,
    reinterpret_cast<char*>(g_plugin_desc_init),
    nullptr,
    nullptr,
    reinterpret_cast<char*>(g_file_exts),
    1,
    IN_MODULE_FLAG_USES_OUTPUT_PLUGIN,
    Config,
    About,
    Init,
    Quit,
    GetFileInfo,
    InfoBox,
    IsOurFile,
    Play,
    PauseX64,
    IsPaused,
    Stop,
    GetLength,
    GetOutputTime,
    SetOutputTime,
    SetVolume,
    SetPan,
    nullptr,  // SAVSAInit
    nullptr,  // SAVSADeInit
    nullptr,  // SAAddPCMData
    nullptr,  // dsp_isactive
    nullptr,  // dsp_dosamples
    nullptr,  // SetInfo
    nullptr,  // outMod
    nullptr,  // service
    nullptr,  // PreUpdateExts
    nullptr,  // wacup_reserved1
    nullptr,  // wacup_reserved2
    nullptr,  // wacup_reserved3
    {nullptr, nullptr, nullptr, nullptr}
};
#else
In_Module g_mod = {
    static_cast<int>(IN_VER_RET),
    reinterpret_cast<char*>(g_plugin_desc),
    nullptr,
    nullptr,
    g_file_exts,
    1,
    IN_MODULE_FLAG_USES_OUTPUT_PLUGIN,
    Config,
    About,
    Init,
    Quit,
    GetFileInfo,
    InfoBox,
    IsOurFile,
    Play,
    Pause,
    UnPause,
    IsPaused,
    Stop,
    GetLength,
    GetOutputTime,
    SetOutputTime,
    SetVolume,
    SetPan,
    nullptr,  // SAVSAInit
    nullptr,  // SAVSADeInit
    nullptr,  // SAAddPCMData
    nullptr,  // SAGetMode
    nullptr,  // SAAdd
    nullptr,  // VSAAddPCMData
    nullptr,  // VSAGetMode
    nullptr,  // VSAAdd
    nullptr,  // VSASetInfo
    nullptr,  // dsp_isactive
    nullptr,  // dsp_dosamples
    EQSet,
    nullptr,  // SetInfo
    nullptr,  // outMod
    nullptr   // service
};
#endif

UINT ResolveWinMmDeviceId(const PluginSettings& s) {
    if (!s.winmm_device_name.empty()) {
        auto devs = EnumerateMidiOutDevices();
        for (const auto& d : devs) {
            if (d.name == s.winmm_device_name) return d.id;
        }
        // Saved named MIDI port is no longer present (e.g. unplugged USB synth); use MIDI Mapper safely.
        return MIDI_MAPPER;
    }
    return s.winmm_device_id;
}

void PcmDecodeThreadMain() {
    constexpr int kChunkFrames = 576;
    const int nch = 2;
    const int bps = 16;
    const int srate = g_play.sample_rate;
    const int bytes_per_frame = nch * (bps / 8);

    // Double-sized buffer for DSP plugins (e.g. tempo/pitch shifters)
    std::vector<int16_t> pcm_buf(static_cast<size_t>(kChunkFrames) * nch * 2);
    double decode_pos_sec = 0.0;
    uint32_t applied_gen = g_play.live_settings_gen.load(std::memory_order_acquire);

    while (!g_play.kill_thread.load(std::memory_order_acquire)) {
        uint32_t cur_gen = g_play.live_settings_gen.load(std::memory_order_acquire);
        if (cur_gen != applied_gen) {
            applied_gen = cur_gen;
            if (g_play.pcm_synth) {
                PluginSettings ls = GetPluginSettings();
                g_play.pcm_synth->SetLiveParams(
                    ls.max_polyphony,
                    static_cast<float>(ls.gain_tenths_db) * 0.1f,
                    ls.reverb_enabled,
                    static_cast<float>(ls.reverb_wet_pct) * 0.01f,
                    ls.loop_playback);
                g_play.loop_playback.store(ls.loop_playback, std::memory_order_release);
            }
        }

        int seek_ms = g_play.seek_needed.exchange(-1, std::memory_order_acq_rel);
        if (seek_ms >= 0) {
            if (g_play.pcm_synth) {
                g_play.pcm_synth->SeekMs(static_cast<uint32_t>(seek_ms));
            }
            decode_pos_sec = static_cast<double>(seek_ms) / 1000.0;
            g_play.decode_pos_ms.store(seek_ms, std::memory_order_release);
            if (g_mod.outMod && g_play.out_opened) {
                g_mod.outMod->Flush(seek_ms);
            }
        }

        if (g_play.paused.load(std::memory_order_acquire)) {
            Sleep(10);
            continue;
        }

        if (!g_play.pcm_synth || g_play.pcm_synth->IsFinished()) {
            // Drain output buffer cleanly before posting EOF
            if (g_mod.outMod && g_play.out_opened) {
                g_mod.outMod->CanWrite();
                if (!g_mod.outMod->IsPlaying()) {
                    if (g_mod.hMainWindow) {
                        PostMessageW(g_mod.hMainWindow, WM_WA_MPEG_EOF, 0, 0);
                    }
                    break;
                }
                Sleep(10);
                continue;
            }
            if (g_mod.hMainWindow) {
                PostMessageW(g_mod.hMainWindow, WM_WA_MPEG_EOF, 0, 0);
            }
            break;
        }

        const int need_bytes = kChunkFrames * bytes_per_frame *
                               ((g_mod.dsp_isactive && g_mod.dsp_isactive()) ? 2 : 1);
        if (g_mod.outMod && g_play.out_opened && g_mod.outMod->CanWrite() < need_bytes) {
            Sleep(5);
            continue;
        }

        int frames = g_play.pcm_synth->RenderInt16(pcm_buf.data(), kChunkFrames);
        if (frames <= 0) {
            continue;
        }

        int pos_ms = static_cast<int>(std::llround(decode_pos_sec * 1000.0));
        if (g_mod.SAAddPCMData) {
            g_mod.SAAddPCMData(reinterpret_cast<char*>(pcm_buf.data()), nch, bps, pos_ms);
        }
#ifndef _WIN64
        if (g_mod.VSAAddPCMData) {
            g_mod.VSAAddPCMData(reinterpret_cast<char*>(pcm_buf.data()), nch, bps, pos_ms);
        }
#endif

        int out_frames = frames;
        if (g_mod.dsp_isactive && g_mod.dsp_isactive() && g_mod.dsp_dosamples) {
            out_frames = g_mod.dsp_dosamples(pcm_buf.data(), frames, bps, nch, srate);
        }

        if (out_frames > 0 && g_mod.outMod && g_play.out_opened) {
            g_mod.outMod->Write(reinterpret_cast<char*>(pcm_buf.data()), out_frames * bytes_per_frame);
        }

        decode_pos_sec += static_cast<double>(frames) / static_cast<double>(srate);
        g_play.decode_pos_ms.store(static_cast<int>(std::llround(decode_pos_sec * 1000.0)),
                                   std::memory_order_release);
    }
}

void __cdecl Config(HWND hwndParent) {
    ShowConfigDialog(hwndParent, g_hinst);
}

void __cdecl About(HWND hwndParent) {
    ShowAboutDialog(hwndParent);
}

int __cdecl Init() {
#ifdef _WIN64
    g_mod.description = reinterpret_cast<char*>(g_plugin_desc);
#endif
    MidiLog(L"Init() hMainWindow=0x%p hDllInstance=0x%p", g_mod.hMainWindow, g_mod.hDllInstance);
    {
        std::lock_guard<std::mutex> lock(g_settings_mtx);
        LoadSettingsLocked();
    }
    InitMlHelperWindow();
    return IN_INIT_SUCCESS;
}

void __cdecl Quit() {
    MidiLog(L"Quit()");
    ShutdownMlHelperWindow();
    Stop();
    ClearInfoCache();
    SoundBankCache::Instance().Clear();
}

void __cdecl GetFileInfo(const in_char* file, in_char* title, int* length_in_ms) {
    if (!file || !file[0]) {
        std::lock_guard<std::mutex> lock(g_meta_mtx);
        if (title) CopyWideSafe(title, GETFILEINFO_TITLE_LENGTH, g_play.current_title);
        if (length_in_ms) *length_in_ms = g_play.duration_ms.load(std::memory_order_acquire);
        return;
    }

    std::wstring path(file);
    MidiSongInfo info;
    if (GetMidiFileInfoCached(path, info)) {
        if (length_in_ms) *length_in_ms = static_cast<int>(info.duration_ms);
        if (title) {
            if (!info.title.empty()) {
                CopyWideSafe(title, GETFILEINFO_TITLE_LENGTH, info.title);
            } else {
                // Stem fallback
                auto sl = path.find_last_of(L"\\/");
                std::wstring stem = (sl == std::wstring::npos) ? path : path.substr(sl + 1);
                auto dot = stem.find_last_of(L'.');
                if (dot != std::wstring::npos) stem.resize(dot);
                CopyWideSafe(title, GETFILEINFO_TITLE_LENGTH, stem);
            }
        }
    } else {
        if (length_in_ms) *length_in_ms = -1000;
        if (title) title[0] = L'\0';
    }
}

int __cdecl InfoBox(const in_char* file, HWND hwndParent) {
    std::wstring path;
    if (file && file[0]) {
        path = file;
    } else {
        std::lock_guard<std::mutex> lock(g_meta_mtx);
        path = g_play.current_file;
    }
    if (path.empty()) return 1;

    MidiSongInfo info;
    if (!GetMidiFileInfoCached(path, info)) {
        MessageBoxW(hwndParent, L"Unable to read MIDI file information.",
                    L"MIDI File Information", MB_OK | MB_ICONWARNING);
        return 1;
    }
    return ShowTrackInfoDialog(hwndParent, g_hinst, path, info);
}

int __cdecl IsOurFile(const in_char* fn) {
    if (!fn || !fn[0]) return 0;
    // Do not intercept URLs; match local files by extension via FileExtensions.
    if (wcsstr(fn, L"://") != nullptr) return 0;
    return IsMidiExtension(fn) ? 1 : 0;
}

int __cdecl Play(const in_char* fn) {
    if (!fn || !fn[0]) return 1;
    MidiLog(L"Play(%ls)", fn);
    Stop();

    std::wstring path(fn);
    MidiSong song;
    std::string err;
    if (!ParseMidiFile(path, song, &err)) {
        MidiLog(L"ParseMidiFile failed for %ls", fn);
        return 1;
    }

    PluginSettings settings = GetPluginSettings();
    {
        std::lock_guard<std::mutex> lock(g_meta_mtx);
        g_play.current_file = path;
        if (!song.info.title.empty()) {
            g_play.current_title = song.info.title;
        } else {
            auto sl = path.find_last_of(L"\\/");
            std::wstring stem = (sl == std::wstring::npos) ? path : path.substr(sl + 1);
            auto dot = stem.find_last_of(L'.');
            if (dot != std::wstring::npos) stem.resize(dot);
            g_play.current_title = stem;
        }
    }

    g_play.duration_ms.store(static_cast<int>(song.info.duration_ms), std::memory_order_release);
    g_play.paused.store(false, std::memory_order_release);
    g_play.kill_thread.store(false, std::memory_order_release);
    g_play.loop_playback.store(settings.loop_playback, std::memory_order_release);
    g_play.seek_needed.store(-1, std::memory_order_release);
    g_play.decode_pos_ms.store(0, std::memory_order_release);

    // Try System Windows MIDI Out if configured
    if (settings.backend == OutputBackend::SystemWinMm) {
        UINT dev_id = ResolveWinMmDeviceId(settings);
        if (g_play.winmm_player.Start(song, dev_id, settings.loop_playback,
                                      g_play.last_volume.load(std::memory_order_acquire),
                                      g_mod.hMainWindow, WM_WA_MPEG_EOF)) {
            g_play.using_winmm = true;
            g_play.out_opened = false;
            g_play.sample_rate = 44100;
            if (g_mod.SetInfo) {
                g_mod.SetInfo(0, 44, 2, 1);
            }
            MidiLog(L"Started WinMM playback dev=%u dur=%dms", dev_id,
                    g_play.duration_ms.load(std::memory_order_acquire));
            if (settings.auto_add_playlist_to_ml) {
                ScheduleAutoAddPlaylistMidis();
            }
            return 0;
        }
        MidiLog(L"WinMM open failed, falling back to Software PCM Synth");
    }

    // Software PCM Synthesizer (TinySoundFont + .sf2 / Windows gm.dls)
    auto synth = std::make_unique<MidiSoftwareSynth>();
    SynthConfig sc = settings.ToSynthConfig();
    BankStatus bs;
    if (!synth->Open(song, sc, &bs)) {
        MidiLog(L"MidiSoftwareSynth::Open failed");
        return 1;
    }

    if (!g_mod.outMod) {
        MidiLog(L"g_mod.outMod is null");
        return 1;
    }

    const int srate = synth->SampleRate();
    int maxlatency = g_mod.outMod->Open(srate, 2, 16, -1, -1);
    if (maxlatency < 0) {
        MidiLog(L"outMod->Open failed (%d)", maxlatency);
        return 1;
    }

    g_play.using_winmm = false;
    g_play.out_opened = true;
    g_play.sample_rate = srate;
    g_play.pcm_synth = std::move(synth);

    g_mod.outMod->SetVolume(g_play.last_volume.load(std::memory_order_acquire));
    g_mod.outMod->SetPan(g_play.last_pan.load(std::memory_order_acquire));

    if (g_mod.SetInfo) {
        int kbps = (srate * 2 * 16) / 1000;
        g_mod.SetInfo(kbps, srate / 1000, 2, 1);
    }
    if (g_mod.SAVSAInit) {
        g_mod.SAVSAInit(maxlatency, srate);
        g_play.savsa_inited = true;
    }
#ifndef _WIN64
    if (g_mod.VSASetInfo) {
        g_mod.VSASetInfo(srate, 2);
    }
#endif

    MidiLog(L"Started Software PCM Synth srate=%d presets=%d dur=%dms",
            srate, bs.preset_count, g_play.duration_ms.load(std::memory_order_acquire));

    g_play.decode_thread = std::thread(PcmDecodeThreadMain);
    if (settings.auto_add_playlist_to_ml) {
        ScheduleAutoAddPlaylistMidis();
    }
    return 0;
}

void __cdecl Pause() {
    g_play.paused.store(true, std::memory_order_release);
    if (g_play.using_winmm) {
        g_play.winmm_player.SetPaused(true);
    } else if (g_mod.outMod && g_play.out_opened) {
        g_mod.outMod->Pause(1);
    }
}

void __cdecl UnPause() {
    g_play.paused.store(false, std::memory_order_release);
    if (g_play.using_winmm) {
        g_play.winmm_player.SetPaused(false);
    } else if (g_mod.outMod && g_play.out_opened) {
        g_mod.outMod->Pause(0);
    }
}

#ifdef _WIN64
void __cdecl PauseX64(int paused) {
    if (paused) Pause();
    else UnPause();
}
#endif

int __cdecl IsPaused() {
    return g_play.paused.load(std::memory_order_acquire) ? 1 : 0;
}

void __cdecl Stop() {
    g_play.kill_thread.store(true, std::memory_order_release);
    g_play.paused.store(false, std::memory_order_release);

    if (g_play.decode_thread.joinable()) {
        g_play.decode_thread.join();
    }
    if (g_play.using_winmm) {
        g_play.winmm_player.Stop();
        g_play.using_winmm = false;
    }
    if (g_mod.outMod && g_play.out_opened) {
        g_mod.outMod->Close();
        g_play.out_opened = false;
    }
    if (g_play.savsa_inited) {
        if (g_mod.SAVSADeInit) {
            g_mod.SAVSADeInit();
        }
        g_play.savsa_inited = false;
    }
    g_play.pcm_synth.reset();
    g_play.seek_needed.store(-1, std::memory_order_release);
}

int __cdecl GetLength() {
    return g_play.duration_ms.load(std::memory_order_acquire);
}

int __cdecl GetOutputTime() {
    if (g_play.using_winmm) {
        return static_cast<int>(g_play.winmm_player.PositionMs());
    }
    int pending = g_play.seek_needed.load(std::memory_order_acquire);
    if (pending >= 0) return pending;
    if (g_mod.outMod && g_play.out_opened) {
        int t = g_mod.outMod->GetOutputTime();
        if (t < 0) t = 0;
        int dur = g_play.duration_ms.load(std::memory_order_acquire);
        if (dur > 0) {
            if (g_play.loop_playback.load(std::memory_order_acquire)) {
                t %= dur;
            } else if (t > dur) {
                t = dur;
            }
        }
        return t;
    }
    return g_play.decode_pos_ms.load(std::memory_order_acquire);
}

void __cdecl SetOutputTime(int time_in_ms) {
    if (time_in_ms < 0) time_in_ms = 0;
    int dur = g_play.duration_ms.load(std::memory_order_acquire);
    if (dur > 0 && time_in_ms > dur) {
        time_in_ms = dur;
    }
    if (g_play.using_winmm) {
        g_play.winmm_player.SeekMs(static_cast<uint32_t>(time_in_ms));
    } else {
        g_play.seek_needed.store(time_in_ms, std::memory_order_release);
    }
}

void __cdecl SetVolume(int volume) {
    if (volume < 0) volume = 0;
    if (volume > 255) volume = 255;
    g_play.last_volume.store(volume, std::memory_order_release);
    if (g_play.using_winmm) {
        g_play.winmm_player.SetVolume(volume);
    } else if (g_mod.outMod) {
        g_mod.outMod->SetVolume(volume);
    }
}

void __cdecl SetPan(int pan) {
    g_play.last_pan.store(pan, std::memory_order_release);
    if (!g_play.using_winmm && g_mod.outMod) {
        g_mod.outMod->SetPan(pan);
    }
}

#ifndef _WIN64
void __cdecl EQSet(int, char[10], int) {
    // WACUP applies its native EQ because IN_MODULE_FLAG_EQ is not set.
}
#endif

// ---- ExtendedRead (Format Converter / Waveform Seeker / ReplayGain) ----

struct ExtendedReadContext {
    MidiSoftwareSynth synth;
    bool as_float = false;
};

intptr_t OpenExtendedReadInternal(const wchar_t* fn, intptr_t* size, int* bps, int* nch, int* srate, bool as_float) {
    if (!fn || !fn[0] || !IsMidiExtension(fn)) return 0;

    MidiSong song;
    if (!ParseMidiFile(fn, song)) return 0;

    PluginSettings settings = GetPluginSettings();
    SynthConfig sc = settings.ToSynthConfig();
    sc.loop_playback = false;  // Never loop during offline transcoding / waveform scan!

    auto* ctx = new ExtendedReadContext();
    ctx->as_float = as_float;
    if (!ctx->synth.Open(song, sc)) {
        delete ctx;
        return 0;
    }

    const int out_bps = as_float ? 32 : 16;
    const int out_nch = 2;
    const int out_sr = ctx->synth.SampleRate();
    if (bps) *bps = out_bps;
    if (nch) *nch = out_nch;
    if (srate) *srate = out_sr;
    if (size) {
        int64_t est_frames = (static_cast<int64_t>(song.info.duration_ms) * out_sr) / 1000;
        int64_t total_bytes = est_frames * out_nch * (out_bps / 8);
        if (total_bytes <= 0) *size = -1;
        else if (total_bytes > static_cast<int64_t>(INTPTR_MAX)) *size = INTPTR_MAX;
        else *size = static_cast<intptr_t>(total_bytes);
    }
    return reinterpret_cast<intptr_t>(ctx);
}

}  // namespace

PluginSettings GetPluginSettings() {
    std::lock_guard<std::mutex> lock(g_settings_mtx);
    if (!g_settings_loaded) LoadSettingsLocked();
    return g_settings;
}

void SetPluginSettings(const PluginSettings& s) {
    bool enabled_ml_auto = false;
    {
        std::lock_guard<std::mutex> lock(g_settings_mtx);
        enabled_ml_auto = (!g_settings.auto_add_playlist_to_ml && s.auto_add_playlist_to_ml);
        g_settings = s;
        g_settings_loaded = true;
        SaveSettingsLocked();
    }
    g_play.loop_playback.store(s.loop_playback, std::memory_order_release);
    g_play.winmm_player.SetLoop(s.loop_playback);
    g_play.live_settings_gen.fetch_add(1, std::memory_order_acq_rel);
    if (enabled_ml_auto) {
        ScheduleAutoAddPlaylistMidis();
    }
}

std::wstring GetSettingsIniPath() {
    return ComputeIniPath();
}

}  // namespace midisynth

extern "C" {

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
        midisynth::g_hinst = hinstDLL;
    }
    return TRUE;
}

__declspec(dllexport) In_Module* __cdecl winampGetInModule2() {
    return &midisynth::g_mod;
}

__declspec(dllexport) int __cdecl winampUninstallPlugin(HINSTANCE, HWND, int) {
    return IN_PLUGIN_UNINSTALL_NOW;
}

__declspec(dllexport) int __cdecl winampGetExtendedFileInfoW(
    const wchar_t* fn, const char* data, wchar_t* dest, size_t destlen) {
    if (!data || !dest || destlen == 0) return 0;
    dest[0] = L'\0';

    if (_stricmp(data, "resetcache") == 0 || _stricmp(data, "reset") == 0) {
        midisynth::ClearInfoCache();
        return 1;
    }

    if (!fn || !fn[0] || !midisynth::IsMidiExtension(fn)) {
        return 0;
    }

    if (_stricmp(data, "type") == 0 || _stricmp(data, "streamtype") == 0 ||
        _stricmp(data, "streammetadata") == 0) {
        midisynth::CopyWideSafe(dest, destlen, L"0");
        return 1;
    }
    if (_stricmp(data, "family") == 0) {
        midisynth::CopyWideSafe(dest, destlen, L"MIDI Audio File");
        return 1;
    }

    midisynth::MidiSongInfo info;
    if (!midisynth::GetMidiFileInfoCached(fn, info)) {
        return 0;
    }

    auto set_nonempty = [&](const std::wstring& v) -> int {
        if (v.empty()) return 0;
        midisynth::CopyWideSafe(dest, destlen, v);
        return 1;
    };

    if (_stricmp(data, "title") == 0) return set_nonempty(info.title);
    if (_stricmp(data, "artist") == 0) return set_nonempty(info.artist);
    if (_stricmp(data, "album") == 0) {
        if (!info.album.empty()) return set_nonempty(info.album);
        // When an SMF file carries an embedded Track Name, ml_ll skips folder-based album guessing;
        // provide the parent folder name so titled MIDI folders still group into their own album tile.
        if (!info.title.empty()) {
            return set_nonempty(midisynth::GetParentFolderDisplayName(fn));
        }
        return 0;
    }
    if (_stricmp(data, "comment") == 0) return set_nonempty(info.comment);
    if (_stricmp(data, "genre") == 0) return set_nonempty(info.genre);
    if (_stricmp(data, "year") == 0) return set_nonempty(info.year);

    if (_stricmp(data, "track") == 0 || _stricmp(data, "tracknumber") == 0) {
        int trk = midisynth::InferTrackNumberFromFilename(fn);
        if (trk > 0) {
            wchar_t tbuf[32];
            wsprintfW(tbuf, L"%d", trk);
            midisynth::CopyWideSafe(dest, destlen, tbuf);
            return 1;
        }
        return 0;
    }

    if (_stricmp(data, "length") == 0) {
        wchar_t buf[32];
        wsprintfW(buf, L"%u", info.duration_ms);
        midisynth::CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "length_seconds") == 0) {
        wchar_t buf[32];
        wsprintfW(buf, L"%u", (info.duration_ms + 500u) / 1000u);
        midisynth::CopyWideSafe(dest, destlen, buf);
        return 1;
    }

    midisynth::PluginSettings s = midisynth::GetPluginSettings();
    wchar_t buf[256] = {};
    if (_stricmp(data, "srate") == 0 || _stricmp(data, "samplerate") == 0) {
        wsprintfW(buf, L"%d", s.sample_rate);
        midisynth::CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "nch") == 0 || _stricmp(data, "channels") == 0) {
        midisynth::CopyWideSafe(dest, destlen, L"2");
        return 1;
    }
    if (_stricmp(data, "bps") == 0 || _stricmp(data, "bitdepth") == 0 ||
        _stricmp(data, "bitspersample") == 0) {
        midisynth::CopyWideSafe(dest, destlen, L"16");
        return 1;
    }
    if (_stricmp(data, "bitrate") == 0) {
        int kbps = (s.sample_rate * 2 * 16) / 1000;
        wsprintfW(buf, L"%d", kbps);
        midisynth::CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "formatinformation") == 0) {
        const wchar_t* kind = (info.container == midisynth::MidiFileContainer::Riff) ? L"RIFF MIDI" : L"SMF";
        if (s.backend == midisynth::OutputBackend::SystemWinMm) {
            _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                         L"%ls Type %u, %u tracks, %.1f BPM (Windows MIDI Out)",
                         kind, info.format, info.num_tracks, info.initial_bpm);
        } else {
            _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                         L"%ls Type %u, %u tracks, %.1f BPM (%d Hz PCM Synth)",
                         kind, info.format, info.num_tracks, info.initial_bpm, s.sample_rate);
        }
        midisynth::CopyWideSafe(dest, destlen, buf);
        return 1;
    }

    return 0;
}

__declspec(dllexport) intptr_t __cdecl winampGetExtendedRead_openW(
    const wchar_t* fn, intptr_t* size, int* bps, int* nch, int* srate) {
    return midisynth::OpenExtendedReadInternal(fn, size, bps, nch, srate, false);
}

__declspec(dllexport) intptr_t __cdecl winampGetExtendedRead_openW_float(
    const wchar_t* fn, intptr_t* size, int* bps, int* nch, int* srate) {
    return midisynth::OpenExtendedReadInternal(fn, size, bps, nch, srate, true);
}

__declspec(dllexport) intptr_t __cdecl winampGetExtendedRead_getData(
    intptr_t handle, char* dest, size_t len, int* killswitch) {
    auto* ctx = reinterpret_cast<midisynth::ExtendedReadContext*>(handle);
    if (!ctx || !dest || len == 0) return 0;
    if (killswitch && *killswitch) return 0;

    if (ctx->as_float) {
        size_t max_frames = len / (2 * sizeof(float));
        if (max_frames == 0) return 0;
        int got = ctx->synth.RenderFloat(reinterpret_cast<float*>(dest), static_cast<int>(max_frames));
        return static_cast<intptr_t>(got) * 2 * static_cast<intptr_t>(sizeof(float));
    } else {
        size_t max_frames = len / (2 * sizeof(int16_t));
        if (max_frames == 0) return 0;
        int got = ctx->synth.RenderInt16(reinterpret_cast<int16_t*>(dest), static_cast<int>(max_frames));
        return static_cast<intptr_t>(got) * 2 * static_cast<intptr_t>(sizeof(int16_t));
    }
}

__declspec(dllexport) int __cdecl winampGetExtendedRead_setTime(
    intptr_t handle, int millisecs) {
    auto* ctx = reinterpret_cast<midisynth::ExtendedReadContext*>(handle);
    if (!ctx) return 0;
    if (millisecs < 0) millisecs = 0;
    ctx->synth.SeekMs(static_cast<uint32_t>(millisecs));
    return 1;
}

__declspec(dllexport) void __cdecl winampGetExtendedRead_close(intptr_t handle) {
    auto* ctx = reinterpret_cast<midisynth::ExtendedReadContext*>(handle);
    delete ctx;
}

}  // extern "C"
