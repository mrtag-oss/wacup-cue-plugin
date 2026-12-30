#include "dialogs.h"
#include "audio_source.h"
#include "cue_parser.h"
#include "ml_integration.h"

#include "../sdk/Winamp/wa_ipc.h"

#include <mutex>
#include <sstream>
#include <vector>

namespace cuesheet {

namespace {

std::mutex g_settings_mtx;
PluginSettings g_settings;
std::wstring g_ini_path;

constexpr int kCtrlAutoExpand = 1001;
constexpr int kCtrlRemoveDup = 1002;
constexpr int kCtrlStopPregap = 1003;
constexpr int kCtrlMlAutoAdd = 1004;
constexpr int kCtrlMlAddLocalLib = 1005;
constexpr int kCtrlImportNow = 1006;
constexpr int kCtrlDedupAlbumTracks = 1007;
constexpr int kCtrlSyncAlbumPlaylist = 1008;
constexpr int kCtrlCueCodepage = 1009;
constexpr int kCtrlInfoEdit = 2001;

struct CodepageChoice {
    uint32_t cp;
    const wchar_t* label;
};

constexpr CodepageChoice kCodepageChoices[] = {
    {0,     L"Auto-detect (UTF-8 / CP1251 / ANSI)"},
    {1251,  L"Windows-1251 (Cyrillic)"},
    {1252,  L"Windows-1252 (Western European)"},
    {866,   L"CP866 (DOS Cyrillic)"},
    {20866, L"KOI8-R (Cyrillic)"},
    {932,   L"Shift-JIS (Japanese)"},
    {936,   L"GBK (Simplified Chinese)"},
    {1,     L"System ANSI (CP_ACP)"},
};

std::wstring GetIniPath(HWND hwnd_winamp) {
    {
        std::lock_guard<std::mutex> lock(g_settings_mtx);
        if (!g_ini_path.empty()) return g_ini_path;
    }
    if (hwnd_winamp && IsWindow(hwnd_winamp)) {
        const wchar_t* p = reinterpret_cast<const wchar_t*>(
            SendMessageW(hwnd_winamp, WM_WA_IPC, 0, IPC_GETINIFILEW));
        if (p && p[0]) {
            std::wstring path(p);
            std::lock_guard<std::mutex> lock(g_settings_mtx);
            g_ini_path = path;
            return g_ini_path;
        }
    }
    return L"";
}

void WriteSettingsToIni(const std::wstring& ini, const PluginSettings& s) {
    if (ini.empty()) return;
    WritePrivateProfileStringW(L"in_cuesheet", L"auto_expand", s.auto_expand ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"in_cuesheet", L"remove_dup_audio", s.remove_dup_audio ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"in_cuesheet", L"stop_at_pregap", s.stop_at_pregap ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"in_cuesheet", L"ml_auto_add_playlist", s.ml_auto_add_playlist ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"in_cuesheet", L"ml_add_to_local_lib", s.ml_add_to_local_lib ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"in_cuesheet", L"dedup_album_tracks", s.dedup_album_tracks ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"in_cuesheet", L"sync_album_playlist", s.sync_album_playlist ? L"1" : L"0", ini.c_str());
    wchar_t cp_buf[16];
    wsprintfW(cp_buf, L"%u", static_cast<unsigned>(s.cue_codepage));
    WritePrivateProfileStringW(L"in_cuesheet", L"cue_codepage", cp_buf, ini.c_str());
}

// Helper to build a simple Win32 DLGTEMPLATE in memory (no .rc compiler required).
class MemoryDialogBuilder {
public:
    void Begin(const wchar_t* title, short x, short y, short cx, short cy, DWORD style) {
        buf_.clear();
        // DLGTEMPLATE header
        PushDword(style | DS_SETFONT | DS_MODALFRAME | DS_CENTER | WS_POPUP | WS_CAPTION | WS_SYSMENU);
        PushDword(0); // exStyle
        item_count_offset_ = buf_.size();
        PushWord(0); // cdit (patched later)
        PushWord(static_cast<WORD>(x));
        PushWord(static_cast<WORD>(y));
        PushWord(static_cast<WORD>(cx));
        PushWord(static_cast<WORD>(cy));
        PushWord(0); // menu
        PushWord(0); // class
        PushString(title);
        PushWord(9); // font size
        PushString(L"Segoe UI");
    }

    void AddControl(WORD atom_class, WORD id, const wchar_t* text,
                    short x, short y, short cx, short cy, DWORD style, DWORD ex_style = 0) {
        Align4();
        PushDword(style | WS_CHILD | WS_VISIBLE);
        PushDword(ex_style);
        PushWord(static_cast<WORD>(x));
        PushWord(static_cast<WORD>(y));
        PushWord(static_cast<WORD>(cx));
        PushWord(static_cast<WORD>(cy));
        PushWord(id);
        PushWord(0xFFFF);
        PushWord(atom_class); // 0x0080=Button, 0x0081=Edit, 0x0082=Static
        PushString(text);
        PushWord(0); // creation data

        // Increment cdit
        WORD cur = static_cast<WORD>(buf_[item_count_offset_] | (buf_[item_count_offset_ + 1] << 8));
        ++cur;
        buf_[item_count_offset_] = static_cast<uint8_t>(cur & 0xFF);
        buf_[item_count_offset_ + 1] = static_cast<uint8_t>((cur >> 8) & 0xFF);
    }

    const DLGTEMPLATE* Data() const {
        return reinterpret_cast<const DLGTEMPLATE*>(buf_.data());
    }

private:
    std::vector<uint8_t> buf_;
    size_t item_count_offset_ = 0;

    void Align4() {
        while (buf_.size() % 4 != 0) buf_.push_back(0);
    }
    void PushWord(WORD w) {
        buf_.push_back(static_cast<uint8_t>(w & 0xFF));
        buf_.push_back(static_cast<uint8_t>((w >> 8) & 0xFF));
    }
    void PushDword(DWORD d) {
        PushWord(static_cast<WORD>(d & 0xFFFF));
        PushWord(static_cast<WORD>((d >> 16) & 0xFFFF));
    }
    void PushString(const wchar_t* s) {
        if (!s) {
            PushWord(0);
            return;
        }
        while (*s) {
            PushWord(static_cast<WORD>(*s++));
        }
        PushWord(0);
    }
};

struct ConfigDlgCtx {
    HWND hwnd_winamp = nullptr;
};

INT_PTR CALLBACK ConfigDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_INITDIALOG: {
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, lParam);
            const PluginSettings s = GetSettings();
            CheckDlgButton(hwnd, kCtrlAutoExpand, s.auto_expand ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, kCtrlRemoveDup, s.remove_dup_audio ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, kCtrlStopPregap, s.stop_at_pregap ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, kCtrlMlAutoAdd, s.ml_auto_add_playlist ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, kCtrlMlAddLocalLib, s.ml_add_to_local_lib ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, kCtrlDedupAlbumTracks, s.dedup_album_tracks ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, kCtrlSyncAlbumPlaylist, s.sync_album_playlist ? BST_CHECKED : BST_UNCHECKED);

            HWND hCp = GetDlgItem(hwnd, kCtrlCueCodepage);
            int cp_sel = 0;
            for (int i = 0; i < static_cast<int>(_countof(kCodepageChoices)); ++i) {
                SendMessageW(hCp, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(kCodepageChoices[i].label));
                if (kCodepageChoices[i].cp == s.cue_codepage) cp_sel = i;
            }
            SendMessageW(hCp, CB_SETCURSEL, cp_sel, 0);
            return TRUE;
        }
        case WM_COMMAND: {
            WORD id = LOWORD(wParam);
            if (id == kCtrlImportNow) {
                const bool add_to_local_lib = (IsDlgButtonChecked(hwnd, kCtrlMlAddLocalLib) == BST_CHECKED);
                PromptImportCuePlaylistToMediaLibrary(hwnd, true, false, add_to_local_lib ? 1 : 0);
                return TRUE;
            }
            if (id == IDOK) {
                PluginSettings updated;
                updated.auto_expand = (IsDlgButtonChecked(hwnd, kCtrlAutoExpand) == BST_CHECKED);
                updated.remove_dup_audio = (IsDlgButtonChecked(hwnd, kCtrlRemoveDup) == BST_CHECKED);
                updated.stop_at_pregap = (IsDlgButtonChecked(hwnd, kCtrlStopPregap) == BST_CHECKED);
                updated.ml_auto_add_playlist = (IsDlgButtonChecked(hwnd, kCtrlMlAutoAdd) == BST_CHECKED);
                updated.ml_add_to_local_lib = (IsDlgButtonChecked(hwnd, kCtrlMlAddLocalLib) == BST_CHECKED);
                updated.dedup_album_tracks = (IsDlgButtonChecked(hwnd, kCtrlDedupAlbumTracks) == BST_CHECKED);
                updated.sync_album_playlist = (IsDlgButtonChecked(hwnd, kCtrlSyncAlbumPlaylist) == BST_CHECKED);
                int cp_i = static_cast<int>(SendDlgItemMessageW(hwnd, kCtrlCueCodepage, CB_GETCURSEL, 0, 0));
                if (cp_i >= 0 && cp_i < static_cast<int>(_countof(kCodepageChoices))) {
                    updated.cue_codepage = kCodepageChoices[cp_i].cp;
                } else {
                    updated.cue_codepage = 0;
                }
                {
                    std::lock_guard<std::mutex> lock(g_settings_mtx);
                    g_settings = updated;
                }
                SetPreferredCueCodepage(updated.cue_codepage);
                auto* ctx = reinterpret_cast<ConfigDlgCtx*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                if (ctx) {
                    SaveSettings(ctx->hwnd_winamp);
                }
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            if (id == IDCANCEL) {
                EndDialog(hwnd, IDCANCEL);
                return TRUE;
            }
            break;
        }
        case WM_CLOSE:
            EndDialog(hwnd, IDCANCEL);
            return TRUE;
    }
    return FALSE;
}

INT_PTR CALLBACK InfoDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_INITDIALOG: {
            const wchar_t* text = reinterpret_cast<const wchar_t*>(lParam);
            if (text) {
                SetDlgItemTextW(hwnd, kCtrlInfoEdit, text);
            }
            return TRUE;
        }
        case WM_COMMAND: {
            WORD id = LOWORD(wParam);
            if (id == IDOK || id == IDCANCEL) {
                EndDialog(hwnd, id);
                return TRUE;
            }
            break;
        }
        case WM_CLOSE:
            EndDialog(hwnd, IDCANCEL);
            return TRUE;
    }
    return FALSE;
}

std::wstring FormatMsTime(int64_t ms) {
    if (ms < 0) return L"Unknown";
    int64_t total_sec = (ms + 500) / 1000;
    int64_t mm = total_sec / 60;
    int64_t ss = total_sec % 60;
    wchar_t buf[32];
    wsprintfW(buf, L"%02d:%02d", static_cast<int>(mm), static_cast<int>(ss));
    return buf;
}

std::wstring FormatCueFrames(int64_t frames) {
    if (frames < 0) return L"End of file";
    int64_t ff = frames % kCueFramesPerSecond;
    int64_t total_sec = frames / kCueFramesPerSecond;
    int64_t ss = total_sec % 60;
    int64_t mm = total_sec / 60;
    wchar_t buf[32];
    wsprintfW(buf, L"%02d:%02d.%02d", static_cast<int>(mm), static_cast<int>(ss), static_cast<int>(ff));
    return buf;
}

} // namespace

PluginSettings GetSettings() {
    std::lock_guard<std::mutex> lock(g_settings_mtx);
    return g_settings;
}

void LoadSettings(HWND hwnd_winamp) {
    std::wstring ini = GetIniPath(hwnd_winamp);
    if (ini.empty()) return;
    PluginSettings loaded;
    loaded.auto_expand = GetPrivateProfileIntW(L"in_cuesheet", L"auto_expand", 1, ini.c_str()) != 0;
    loaded.remove_dup_audio = GetPrivateProfileIntW(L"in_cuesheet", L"remove_dup_audio", 1, ini.c_str()) != 0;
    loaded.stop_at_pregap = GetPrivateProfileIntW(L"in_cuesheet", L"stop_at_pregap", 0, ini.c_str()) != 0;
    loaded.ml_auto_add_playlist = GetPrivateProfileIntW(L"in_cuesheet", L"ml_auto_add_playlist", 1, ini.c_str()) != 0;
    loaded.ml_add_to_local_lib = GetPrivateProfileIntW(L"in_cuesheet", L"ml_add_to_local_lib", 1, ini.c_str()) != 0;
    loaded.dedup_album_tracks = GetPrivateProfileIntW(L"in_cuesheet", L"dedup_album_tracks", 1, ini.c_str()) != 0;
    loaded.sync_album_playlist = GetPrivateProfileIntW(L"in_cuesheet", L"sync_album_playlist", 1, ini.c_str()) != 0;
    loaded.cue_codepage = static_cast<uint32_t>(GetPrivateProfileIntW(L"in_cuesheet", L"cue_codepage", 0, ini.c_str()));
    {
        std::lock_guard<std::mutex> lock(g_settings_mtx);
        g_settings = loaded;
    }
    SetPreferredCueCodepage(loaded.cue_codepage);
}

void SaveSettings(HWND hwnd_winamp) {
    std::wstring ini = GetIniPath(hwnd_winamp);
    if (ini.empty()) return;
    PluginSettings snapshot = GetSettings();
    WriteSettingsToIni(ini, snapshot);
}

void ShowConfigDialog(HWND hwnd_parent, HWND hwnd_winamp) {
    MemoryDialogBuilder dlg;
    dlg.Begin(L"CUE Sheet Input Plug-in Settings", 0, 0, 286, 228, 0);
    dlg.AddControl(0x0080, kCtrlAutoExpand,
                   L"Automatically expand .cue files into playlist tracks",
                   10, 10, 266, 14, BS_AUTOCHECKBOX | WS_TABSTOP);
    dlg.AddControl(0x0080, kCtrlRemoveDup,
                   L"Remove duplicate source audio image when expanding .cue",
                   10, 28, 266, 14, BS_AUTOCHECKBOX | WS_TABSTOP);
    dlg.AddControl(0x0080, kCtrlStopPregap,
                   L"Stop tracks at next track's INDEX 00 (exclude pregap)",
                   10, 46, 266, 14, BS_AUTOCHECKBOX | WS_TABSTOP);
    dlg.AddControl(0x0080, kCtrlMlAutoAdd,
                   L"Automatically add opened .cue to Media Library Playlists",
                   10, 68, 266, 14, BS_AUTOCHECKBOX | WS_TABSTOP);
    dlg.AddControl(0x0080, kCtrlMlAddLocalLib,
                   L"Also add CUE tracks to Local Library when importing playlist",
                   10, 86, 266, 14, BS_AUTOCHECKBOX | WS_TABSTOP);
    dlg.AddControl(0x0080, kCtrlDedupAlbumTracks,
                   L"Replace older-format duplicate tracks in the same album",
                   10, 104, 266, 14, BS_AUTOCHECKBOX | WS_TABSTOP);
    dlg.AddControl(0x0080, kCtrlSyncAlbumPlaylist,
                   L"Auto-sync Playlist Editor with album tracks from Media Library",
                   10, 122, 266, 14, BS_AUTOCHECKBOX | WS_TABSTOP);
    dlg.AddControl(0x0082, 0, L"Legacy .cue encoding:", 10, 145, 80, 10, SS_LEFT);
    dlg.AddControl(0x0085, kCtrlCueCodepage, L"", 94, 143, 182, 110, CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP);
    dlg.AddControl(0x0080, kCtrlImportNow,
                   L"Import CUE Playlist to Media Library...",
                   10, 166, 160, 18, BS_PUSHBUTTON | WS_TABSTOP);
    dlg.AddControl(0x0082, 0,
                   L"Native FLAC/MP3/OGG/Opus/WAV/TTA/TAK + WACUP in_*.dll decoders.",
                   10, 190, 266, 12, SS_LEFT);
    dlg.AddControl(0x0080, IDOK, L"OK", 166, 206, 52, 16, BS_DEFPUSHBUTTON | WS_TABSTOP);
    dlg.AddControl(0x0080, IDCANCEL, L"Cancel", 224, 206, 52, 16, BS_PUSHBUTTON | WS_TABSTOP);

    ConfigDlgCtx ctx{hwnd_winamp};
    DialogBoxIndirectParamW(GetModuleHandleW(nullptr), dlg.Data(), hwnd_parent, ConfigDlgProc,
                            reinterpret_cast<LPARAM>(&ctx));
}

void ShowAboutDialog(HWND hwnd_parent) {
    MessageBoxW(
        hwnd_parent,
#ifdef _WIN64
        L"CUE Sheet Input Plug-in for WACUP (in_cuesheet.dll, x64) v1.0\r\n\r\n"
#else
        L"CUE Sheet Input Plug-in for WACUP (in_cuesheet.dll, x86) v1.0\r\n\r\n"
#endif
        L"Features:\r\n"
        L" - Native .cue sheet parsing (UTF-8 / UTF-16 / ANSI)\r\n"
        L" - Automatic playlist expansion & Media Library integration\r\n"
        L" - Sample-accurate native decoders: FLAC, WavPack, WAV, TTA, TAK, WMA, MP3/MP2/MP1, OGG Vorbis, Opus\r\n"
        L" - Universal audio format support (APE, M4A AAC/ALAC, MPC, SHN, DSD, etc.)\r\n"
        L"   via WACUP input plug-ins (winampGetExtendedRead_*)\r\n"
        L" - Full ExtendedFileInfoW metadata & ExtendedRead support\r\n",
        L"About CUE Sheet Input Plug-in",
        MB_OK | MB_ICONINFORMATION);
}

void ShowTrackInfoDialog(HWND hwnd_parent, const wchar_t* filename) {
    std::wstring cue_path;
    int track_num = 0;
    bool is_virtual = false;
    if (!ParseCueUri(filename, cue_path, track_num, is_virtual)) {
        return;
    }

    auto sheet = GetCachedCueSheet(cue_path);
    if (!sheet || sheet->tracks.empty()) {
        MessageBoxW(hwnd_parent, L"Could not parse CUE sheet file.", L"CUE Sheet Info", MB_OK | MB_ICONWARNING);
        return;
    }

    const CueTrack* track = (track_num > 0) ? sheet->FindTrack(track_num) : &sheet->tracks.front();
    if (!track) track = &sheet->tracks.front();

    AudioFormatInfo fmt;
    bool has_fmt = ProbeAudioFile(track->audio_file, fmt);
    int64_t dur_ms = ComputeTrackDurationMs(*sheet, *track, GetSettings().stop_at_pregap);

    std::wostringstream ss;
    ss << L"Track:         " << track->number << L" / " << sheet->tracks.size() << L"\r\n";
    ss << L"Title:         " << track->title << L"\r\n";
    ss << L"Performer:     " << track->performer << L"\r\n";
    ss << L"Album:         " << sheet->title << L"\r\n";
    if (!sheet->album_artist.empty()) ss << L"Album Artist:  " << sheet->album_artist << L"\r\n";
    if (!track->date.empty()) ss << L"Year/Date:     " << track->date << L"\r\n";
    if (!track->genre.empty()) ss << L"Genre:         " << track->genre << L"\r\n";
    if (!sheet->discid.empty()) ss << L"Disc ID:       " << sheet->discid << L"\r\n";
    if (!track->comment.empty()) ss << L"Comment:       " << track->comment << L"\r\n";
    ss << L"\r\n";
    ss << L"Start (IDX 01):" << L" " << FormatCueFrames(track->index01_frames) << L"\r\n";
    if (track->index00_frames >= 0) {
        ss << L"Pregap (IDX00):" << L" " << FormatCueFrames(track->index00_frames) << L"\r\n";
    }
    int64_t eff_end = GetSettings().stop_at_pregap ? track->end_frames_excl_pregap : track->end_frames;
    ss << L"End:           " << FormatCueFrames(eff_end) << L"\r\n";
    ss << L"Duration:      " << FormatMsTime(dur_ms) << L"\r\n";
    if (has_fmt) {
        ss << L"Audio Format:  " << fmt.codec_name << L", " << fmt.sample_rate << L" Hz, "
           << fmt.bits_per_sample << L"-bit, " << fmt.channels << L" ch";
        if (fmt.bitrate_kbps > 0) ss << L", ~" << fmt.bitrate_kbps << L" kbps";
        ss << L"\r\n";
    }
    ss << L"\r\n";
    ss << L"CUE File:      " << sheet->cue_path << L"\r\n";
    ss << L"Source Audio:  " << track->audio_file << L"\r\n";
    ss << L"\r\n--- All Tracks in CUE Sheet ---\r\n";
    for (const auto& t : sheet->tracks) {
        int64_t t_ms = ComputeTrackDurationMs(*sheet, t, GetSettings().stop_at_pregap);
        wchar_t num[16];
        wsprintfW(num, L"%02d", t.number);
        ss << (t.number == track->number ? L"> " : L"  ")
           << num << L". " << FormatTrackDisplayTitle(*sheet, t)
           << L"  [" << FormatMsTime(t_ms) << L"]\r\n";
    }

    std::wstring info_text = ss.str();

    MemoryDialogBuilder dlg;
    dlg.Begin(L"CUE Track Information", 0, 0, 320, 230, 0);
    dlg.AddControl(0x0081, kCtrlInfoEdit, L"", 8, 8, 304, 196,
                   ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | ES_AUTOHSCROLL | WS_VSCROLL | WS_HSCROLL | WS_BORDER,
                   WS_EX_CLIENTEDGE);
    dlg.AddControl(0x0080, IDOK, L"Close", 256, 208, 56, 16, BS_DEFPUSHBUTTON | WS_TABSTOP);

    DialogBoxIndirectParamW(GetModuleHandleW(nullptr), dlg.Data(), hwnd_parent, InfoDlgProc,
                            reinterpret_cast<LPARAM>(info_text.c_str()));
}

} // namespace cuesheet
