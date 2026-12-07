#include "tak_dialogs.h"
#include "apev2_tag.h"
#include "tak_api.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace takplugin {

namespace {

class DlgTemplateBuilder {
public:
    void Begin(const wchar_t* title, short x, short y, short cx, short cy, DWORD style) {
        buf_.clear();
        PushWord(1);       // dlgVer
        PushWord(0xFFFF);  // signature (DLGTEMPLATEEX)
        PushDword(0);      // helpID
        PushDword(0);      // exStyle
        PushDword(style | DS_SETFONT);
        item_count_offset_ = buf_.size();
        PushWord(0);  // cDlgItems
        PushWord(static_cast<uint16_t>(x));
        PushWord(static_cast<uint16_t>(y));
        PushWord(static_cast<uint16_t>(cx));
        PushWord(static_cast<uint16_t>(cy));
        PushWord(0);  // menu
        PushWord(0);  // windowClass
        PushWStr(title);
        PushWord(9);    // pointsize
        PushWord(400);  // weight
        PushByte(0);    // italic
        PushByte(1);    // DEFAULT_CHARSET
        PushWStr(L"Segoe UI");
    }

    void AddControlAtom(uint16_t class_atom, uint16_t id, const wchar_t* text,
                        short x, short y, short cx, short cy, DWORD style, DWORD ex_style = 0) {
        Align4();
        PushDword(0);  // helpID
        PushDword(ex_style);
        PushDword(style | WS_CHILD | WS_VISIBLE);
        PushWord(static_cast<uint16_t>(x));
        PushWord(static_cast<uint16_t>(y));
        PushWord(static_cast<uint16_t>(cx));
        PushWord(static_cast<uint16_t>(cy));
        PushDword(id);
        PushWord(0xFFFF);
        PushWord(class_atom);
        PushWStr(text ? text : L"");
        PushWord(0);  // extraCount
        IncrementCount();
    }

    const DLGTEMPLATE* Data() const {
        return reinterpret_cast<const DLGTEMPLATE*>(buf_.data());
    }

private:
    void Align4() {
        while ((buf_.size() & 3u) != 0) buf_.push_back(0);
    }
    void PushByte(uint8_t v) { buf_.push_back(v); }
    void PushWord(uint16_t v) {
        buf_.push_back(static_cast<uint8_t>(v & 0xFF));
        buf_.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    }
    void PushDword(uint32_t v) {
        PushWord(static_cast<uint16_t>(v & 0xFFFF));
        PushWord(static_cast<uint16_t>((v >> 16) & 0xFFFF));
    }
    void PushWStr(const wchar_t* s) {
        if (!s) {
            PushWord(0);
            return;
        }
        while (*s) PushWord(static_cast<uint16_t>(*s++));
        PushWord(0);
    }
    void IncrementCount() {
        uint16_t cur = static_cast<uint16_t>(buf_[item_count_offset_] |
                                             (buf_[item_count_offset_ + 1] << 8));
        ++cur;
        buf_[item_count_offset_] = static_cast<uint8_t>(cur & 0xFF);
        buf_[item_count_offset_ + 1] = static_cast<uint8_t>((cur >> 8) & 0xFF);
    }

    std::vector<uint8_t> buf_;
    size_t item_count_offset_ = 0;
};

constexpr uint16_t kClsButton = 0x0080;
constexpr uint16_t kClsEdit = 0x0081;
constexpr uint16_t kClsStatic = 0x0082;
constexpr uint16_t kClsCombo = 0x0085;

// Configure dialog IDs
constexpr int kIdComboBps = 1001;
constexpr int kIdChkBuffer = 1002;
constexpr int kIdChkLiveBitrate = 1003;
constexpr int kIdChkSkipDamaged = 1004;
constexpr int kIdChkCpuOpt = 1005;
constexpr int kIdLibStatus = 1006;

std::wstring GetTakLibStatusText() {
    if (!EnsureTakLibraryLoaded()) {
        return L"tak_deco_lib.dll: NOT FOUND (place matching architecture DLL in Plugins\\)";
    }
    const auto& api = GetTakApi();
    int32_t ver = 0, compat = 0;
    std::wstring ver_str = L"unknown";
    if (api.get_library_version && api.get_library_version(&ver, &compat) == kTakResOk) {
        ver_str = FormatTakVersion(ver);
    }
    return L"tak_deco_lib.dll v" + ver_str + L" (" + api.dll_path + L")";
}

INT_PTR CALLBACK ConfigDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG: {
            TakPluginSettings s = GetPluginSettings();
            HWND cb = GetDlgItem(hwnd, kIdComboBps);
            SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Auto (match WACUP 16/24-bit setting)"));
            SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Force 16-bit PCM"));
            SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Prefer 24-bit PCM (fallback to 16-bit)"));
            int sel = static_cast<int>(s.output_bps);
            if (sel < 0 || sel > 2) sel = 0;
            SendMessageW(cb, CB_SETCURSEL, static_cast<WPARAM>(sel), 0);

            CheckDlgButton(hwnd, kIdChkBuffer, s.buffer_input ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, kIdChkLiveBitrate, s.live_frame_bitrate ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, kIdChkSkipDamaged, s.skip_damaged_frames ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hwnd, kIdChkCpuOpt, s.use_cpu_optimizations ? BST_CHECKED : BST_UNCHECKED);
            SetDlgItemTextW(hwnd, kIdLibStatus, GetTakLibStatusText().c_str());
            return TRUE;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == IDOK) {
                TakPluginSettings s = GetPluginSettings();
                int sel = static_cast<int>(SendDlgItemMessageW(hwnd, kIdComboBps, CB_GETCURSEL, 0, 0));
                if (sel < 0 || sel > 2) sel = 0;
                s.output_bps = static_cast<OutputBpsMode>(sel);
                s.buffer_input = (IsDlgButtonChecked(hwnd, kIdChkBuffer) == BST_CHECKED);
                s.live_frame_bitrate = (IsDlgButtonChecked(hwnd, kIdChkLiveBitrate) == BST_CHECKED);
                s.skip_damaged_frames = (IsDlgButtonChecked(hwnd, kIdChkSkipDamaged) == BST_CHECKED);
                s.use_cpu_optimizations = (IsDlgButtonChecked(hwnd, kIdChkCpuOpt) == BST_CHECKED);
                SetPluginSettings(s);
                EndDialog(hwnd, IDOK);
                return TRUE;
            }
            if (id == IDCANCEL) {
                EndDialog(hwnd, IDCANCEL);
                return TRUE;
            }
            break;
        }
    }
    return FALSE;
}

// Track Info / Tag Editor dialog IDs
constexpr int kIdInfoTech = 2001;
constexpr int kIdEditTitle = 2010;
constexpr int kIdEditArtist = 2011;
constexpr int kIdEditAlbum = 2012;
constexpr int kIdEditAlbumArtist = 2013;
constexpr int kIdEditTrack = 2014;
constexpr int kIdEditDisc = 2015;
constexpr int kIdEditYear = 2016;
constexpr int kIdEditGenre = 2017;
constexpr int kIdEditComment = 2018;
constexpr int kIdBtnSave = 2020;

struct InfoDlgState {
    std::wstring path;
    TakFileInfo info;
    bool saved = false;
};

std::wstring GetEditText(HWND hwnd, int id) {
    HWND ctrl = GetDlgItem(hwnd, id);
    if (!ctrl) return {};
    int len = GetWindowTextLengthW(ctrl);
    if (len <= 0) return {};
    std::wstring s(static_cast<size_t>(len), L'\0');
    GetWindowTextW(ctrl, &s[0], len + 1);
    return s;
}

std::wstring BuildTechnicalSummary(const std::wstring& path, const TakFileInfo& info) {
    wchar_t buf[2048] = {};
    int sec = info.duration_ms / 1000;
    int mins = sec / 60;
    int rem = sec % 60;
    double mb = static_cast<double>(info.file_size) / (1024.0 * 1024.0);

    std::wstring enc_str = L"N/A";
    if (info.has_encoder_info) {
        enc_str = L"TAK v" + FormatTakVersion(info.encoder_version) + L" " +
                  FormatTakPreset(info.encoder_preset, info.encoder_eval);
    }
    std::wstring spk_str = FormatTakSpeakerMask(info.speaker_mask, info.channels);
    std::wstring md5_str = info.has_md5 ? FormatMd5Hex(info.md5) : L"None";
    std::wstring art_str = L"None";
    if (info.tags.cover_art.present) {
        wchar_t abuf[128];
        _snwprintf_s(abuf, _countof(abuf), _TRUNCATE, L"%ls (%.1f KB)",
                     info.tags.cover_art.format_name.c_str(),
                     static_cast<double>(info.tags.cover_art.image_bytes) / 1024.0);
        art_str = abuf;
    }

    std::wstring cue_str = info.tags.FindText("Cuesheet").empty() ? L"No" : L"Embedded";

    _snwprintf_s(
        buf, _countof(buf), _TRUNCATE,
        L"File: %ls\r\n"
        L"Codec: %ls   |   Encoder: %ls\r\n"
        L"Format: %d Hz, %d-bit%ls PCM, %ls (%d ch)\r\n"
        L"Length: %d:%02d (%lld samples)   |   Size: %.2f MB (%llu bytes)\r\n"
        L"Bitrate: %d kbps   |   Compression Ratio: %.2f%%   |   Frame: %d samples\r\n"
        L"MD5: %ls\r\n"
        L"APEv2 Tag: %ls (%zu items)   |   Cover Art: %ls   |   Cuesheet: %ls",
        path.c_str(),
        info.codec_name.c_str(), enc_str.c_str(),
        info.sample_rate, info.sample_bits,
        (info.valid_bits > 0 && info.valid_bits != info.sample_bits) ? L" (padded)" : L"",
        spk_str.c_str(), info.channels,
        mins, rem, static_cast<long long>(info.total_samples), mb,
        static_cast<unsigned long long>(info.file_size),
        info.avg_bitrate_kbps, info.compression_ratio_pct, info.frame_size_samples,
        md5_str.c_str(),
        info.tags.has_tag ? L"Present" : L"None", info.tags.items.size(),
        art_str.c_str(), cue_str.c_str());

    std::wstring out(buf);
    std::wstring rg_tg, rg_ag;
    info.tags.QueryExtendedField("replaygain_track_gain", rg_tg);
    info.tags.QueryExtendedField("replaygain_album_gain", rg_ag);
    if (!rg_tg.empty() || !rg_ag.empty()) {
        out += L"\r\nReplayGain: Track=";
        out += rg_tg.empty() ? L"-" : rg_tg;
        out += L", Album=";
        out += rg_ag.empty() ? L"-" : rg_ag;
    }
    return out;
}

INT_PTR CALLBACK InfoDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_INITDIALOG: {
            auto* st = reinterpret_cast<InfoDlgState*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            if (st) {
                std::wstring summary = BuildTechnicalSummary(st->path, st->info);
                SetDlgItemTextW(hwnd, kIdInfoTech, summary.c_str());

                auto set_field = [&](int id, const char* wkey) {
                    std::wstring v;
                    if (st->info.tags.QueryExtendedField(wkey, v)) {
                        SetDlgItemTextW(hwnd, id, v.c_str());
                    }
                };
                set_field(kIdEditTitle, "title");
                set_field(kIdEditArtist, "artist");
                set_field(kIdEditAlbum, "album");
                set_field(kIdEditAlbumArtist, "albumartist");
                // Show full raw Track / Disc string (e.g. "01/12") so user doesn't lose total count
                std::wstring raw_trk = st->info.tags.FindText("Track");
                if (raw_trk.empty()) raw_trk = st->info.tags.FindText("TrackNumber");
                SetDlgItemTextW(hwnd, kIdEditTrack, raw_trk.c_str());
                std::wstring raw_disc = st->info.tags.FindText("Disc");
                if (raw_disc.empty()) raw_disc = st->info.tags.FindText("DiscNumber");
                SetDlgItemTextW(hwnd, kIdEditDisc, raw_disc.c_str());
                set_field(kIdEditYear, "year");
                set_field(kIdEditGenre, "genre");
                set_field(kIdEditComment, "comment");
            }
            return TRUE;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == kIdBtnSave) {
                auto* st = reinterpret_cast<InfoDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
                if (st) {
                    std::vector<std::pair<std::string, std::wstring>> updates = {
                        {"title", GetEditText(hwnd, kIdEditTitle)},
                        {"artist", GetEditText(hwnd, kIdEditArtist)},
                        {"album", GetEditText(hwnd, kIdEditAlbum)},
                        {"albumartist", GetEditText(hwnd, kIdEditAlbumArtist)},
                        {"track", GetEditText(hwnd, kIdEditTrack)},
                        {"disc", GetEditText(hwnd, kIdEditDisc)},
                        {"year", GetEditText(hwnd, kIdEditYear)},
                        {"genre", GetEditText(hwnd, kIdEditGenre)},
                        {"comment", GetEditText(hwnd, kIdEditComment)},
                    };
                    if (WriteApeV2UpdatesToFile(st->path, updates)) {
                        InvalidateTakInfoCache(st->path);
                        st->saved = true;
                        EndDialog(hwnd, IDOK);
                    } else {
                        MessageBoxW(hwnd,
                                    L"Could not write APEv2 tags to this TAK file.\r\n"
                                    L"Ensure the file is not read-only or locked by another application.",
                                    L"TAK File Information", MB_OK | MB_ICONWARNING);
                    }
                }
                return TRUE;
            }
            if (id == IDCANCEL || id == IDOK) {
                EndDialog(hwnd, IDCANCEL);
                return TRUE;
            }
            break;
        }
    }
    return FALSE;
}

}  // namespace

void ShowConfigDialog(HWND hwnd_parent, HINSTANCE hinst) {
    DlgTemplateBuilder b;
    b.Begin(L"TAK Audio Decoder Configuration", 0, 0, 290, 168,
            DS_MODALFRAME | DS_CENTER | WS_POPUP | WS_CAPTION | WS_SYSMENU);

    b.AddControlAtom(kClsButton, 0, L"Decoder & Output Settings", 7, 6, 276, 108, BS_GROUPBOX);
    b.AddControlAtom(kClsStatic, 0, L"Output bit depth:", 16, 22, 70, 10, SS_LEFT);
    b.AddControlAtom(kClsCombo, kIdComboBps, L"", 88, 19, 186, 80,
                     CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL);

    b.AddControlAtom(kClsButton, kIdChkBuffer, L"Buffer input file stream (recommended for fast seeking)",
                     16, 40, 258, 12, BS_AUTOCHECKBOX | WS_TABSTOP);
    b.AddControlAtom(kClsButton, kIdChkLiveBitrate, L"Display live frame bitrate during playback (VBR readout)",
                     16, 56, 258, 12, BS_AUTOCHECKBOX | WS_TABSTOP);
    b.AddControlAtom(kClsButton, kIdChkSkipDamaged, L"Skip damaged frames instead of muting them with silence",
                     16, 72, 258, 12, BS_AUTOCHECKBOX | WS_TABSTOP);
    b.AddControlAtom(kClsButton, kIdChkCpuOpt, L"Enable TAK SIMD/CPU optimizations (SSE/AVX)",
                     16, 88, 258, 12, BS_AUTOCHECKBOX | WS_TABSTOP);

    b.AddControlAtom(kClsStatic, kIdLibStatus, L"", 8, 120, 274, 20, SS_LEFT);

    b.AddControlAtom(kClsButton, IDOK, L"OK", 174, 146, 52, 15, BS_DEFPUSHBUTTON | WS_TABSTOP);
    b.AddControlAtom(kClsButton, IDCANCEL, L"Cancel", 231, 146, 52, 15, BS_PUSHBUTTON | WS_TABSTOP);

    DialogBoxIndirectParamW(hinst, b.Data(), hwnd_parent, ConfigDlgProc, 0);
}

void ShowAboutDialog(HWND hwnd_parent) {
    std::wstring lib_status = GetTakLibStatusText();
    std::wstring msg =
#ifdef _WIN64
        L"TAK Audio Decoder Plug-in v1.0 (x64)\r\n"
#else
        L"TAK Audio Decoder Plug-in v1.0 (x86)\r\n"
#endif
        L"Native Unicode TAK (.tak) Input Plug-in for WACUP x86 & x64.\r\n\r\n"
        L"Features:\r\n"
        L" - 8 / 16 / 24-bit PCM & multichannel lossless TAK decoding\r\n"
        L" - Sample-accurate seeking & 24->16-bit visualization downconversion\r\n"
        L" - Full UTF-8 APEv2 tag reading & writing (including ReplayGain)\r\n"
        L" - ExtendedRead (16/24-bit & 32-bit float) for Waveform Seeker & Transcoder\r\n\r\n"
        L"Decoder Library:\r\n " +
        lib_status +
        L"\r\n\r\nPowered by TAK SDK 2.3.3 (Copyright Thomas Becker).";

    MessageBoxW(hwnd_parent, msg.c_str(), L"About TAK Audio Decoder Plug-in", MB_OK | MB_ICONINFORMATION);
}

int ShowTrackInfoDialog(HWND hwnd_parent, HINSTANCE hinst, const std::wstring& path, const TakFileInfo& info) {
    InfoDlgState st;
    st.path = path;
    st.info = info;

    DlgTemplateBuilder b;
    b.Begin(L"TAK File Information & APEv2 Tag Editor", 0, 0, 340, 268,
            DS_MODALFRAME | DS_CENTER | WS_POPUP | WS_CAPTION | WS_SYSMENU);

    b.AddControlAtom(kClsButton, 0, L"Stream Details", 7, 5, 326, 98, BS_GROUPBOX);
    b.AddControlAtom(kClsEdit, kIdInfoTech, L"", 14, 17, 312, 80,
                     ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_BORDER);

    b.AddControlAtom(kClsButton, 0, L"APEv2 Tags (UTF-8)", 7, 108, 326, 134, BS_GROUPBOX);

    auto add_row = [&](const wchar_t* lbl, int edit_id, short y, short edit_w) {
        b.AddControlAtom(kClsStatic, 0, lbl, 14, y + 2, 54, 10, SS_LEFT);
        b.AddControlAtom(kClsEdit, edit_id, L"", 70, y, edit_w, 13, ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP);
    };

    add_row(L"Title:", kIdEditTitle, 121, 256);
    add_row(L"Artist:", kIdEditArtist, 138, 256);
    add_row(L"Album:", kIdEditAlbum, 155, 256);
    add_row(L"Album Artist:", kIdEditAlbumArtist, 172, 256);

    b.AddControlAtom(kClsStatic, 0, L"Track:", 14, 191, 30, 10, SS_LEFT);
    b.AddControlAtom(kClsEdit, kIdEditTrack, L"", 70, 189, 54, 13, ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP);
    b.AddControlAtom(kClsStatic, 0, L"Disc:", 134, 191, 24, 10, SS_LEFT);
    b.AddControlAtom(kClsEdit, kIdEditDisc, L"", 160, 189, 44, 13, ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP);
    b.AddControlAtom(kClsStatic, 0, L"Year:", 214, 191, 24, 10, SS_LEFT);
    b.AddControlAtom(kClsEdit, kIdEditYear, L"", 242, 189, 84, 13, ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP);

    add_row(L"Genre:", kIdEditGenre, 206, 256);
    add_row(L"Comment:", kIdEditComment, 223, 256);

    b.AddControlAtom(kClsButton, kIdBtnSave, L"Save Tags", 216, 248, 56, 15, BS_DEFPUSHBUTTON | WS_TABSTOP);
    b.AddControlAtom(kClsButton, IDCANCEL, L"Close", 277, 248, 56, 15, BS_PUSHBUTTON | WS_TABSTOP);

    DialogBoxIndirectParamW(hinst, b.Data(), hwnd_parent, InfoDlgProc, reinterpret_cast<LPARAM>(&st));
    return st.saved ? 0 : 1;  // INFOBOX_EDITED = 0, INFOBOX_UNCHANGED = 1
}

}  // namespace takplugin
