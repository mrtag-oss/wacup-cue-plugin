#include "wma_dialogs.h"
#include "asf_tag.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace wmaplugin {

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
        PushWord(0);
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
        PushDword(0);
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
        PushWord(0);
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

constexpr int kIdComboBps = 1001;
constexpr int kIdChkDownmix = 1002;
constexpr int kIdMfStatus = 1003;

INT_PTR CALLBACK ConfigDlgProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM) {
    switch (msg) {
        case WM_INITDIALOG: {
            WmaPluginSettings s = GetPluginSettings();
            HWND cb = GetDlgItem(hwnd, kIdComboBps);
            SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Auto (match WACUP 16/24-bit setting)"));
            SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Force 16-bit PCM"));
            SendMessageW(cb, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Prefer 24-bit PCM (WMA Pro / Lossless)"));
            int sel = static_cast<int>(s.output_bps);
            if (sel < 0 || sel > 2) sel = 0;
            SendMessageW(cb, CB_SETCURSEL, static_cast<WPARAM>(sel), 0);

            CheckDlgButton(hwnd, kIdChkDownmix, s.downmix_to_stereo ? BST_CHECKED : BST_UNCHECKED);
            SetDlgItemTextW(hwnd, kIdMfStatus, GetMfStatusText().c_str());
            return TRUE;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == IDOK) {
                WmaPluginSettings s = GetPluginSettings();
                int sel = static_cast<int>(SendDlgItemMessageW(hwnd, kIdComboBps, CB_GETCURSEL, 0, 0));
                if (sel < 0 || sel > 2) sel = 0;
                s.output_bps = static_cast<OutputBpsMode>(sel);
                s.downmix_to_stereo = (IsDlgButtonChecked(hwnd, kIdChkDownmix) == BST_CHECKED);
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
    WmaFileInfo info;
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

std::wstring FormatChannelsLabel(int ch) {
    switch (ch) {
        case 1: return L"Mono";
        case 2: return L"Stereo";
        case 6: return L"5.1 Surround";
        case 8: return L"7.1 Surround";
        default: {
            wchar_t b[32];
            _snwprintf_s(b, _countof(b), _TRUNCATE, L"%d ch", ch);
            return b;
        }
    }
}

std::wstring BuildTechnicalSummary(const std::wstring& path, const WmaFileInfo& info) {
    wchar_t buf[2048] = {};
    int sec = info.duration_ms / 1000;
    int mins = sec / 60;
    int rem = sec % 60;
    double mb = static_cast<double>(info.file_size) / (1024.0 * 1024.0);

    std::wstring art_str = L"None";
    if (info.tags.cover_art.present) {
        wchar_t abuf[128];
        _snwprintf_s(abuf, _countof(abuf), _TRUNCATE, L"%ls (%.1f KB)",
                     info.tags.cover_art.format_name.c_str(),
                     static_cast<double>(info.tags.cover_art.image_bytes) / 1024.0);
        art_str = abuf;
    }

    _snwprintf_s(
        buf, _countof(buf), _TRUNCATE,
        L"File: %ls\r\n"
        L"Codec: %ls (%ls%ls)   |   Backend: Windows Media Foundation\r\n"
        L"Format: %d Hz, %d-bit, %ls (%d ch)\r\n"
        L"Length: %d:%02d   |   Bitrate: %d kbps   |   Size: %.2f MB (%llu bytes)\r\n"
        L"ASF Metadata: %ls (%zu attributes)   |   Cover Art: %ls",
        path.c_str(),
        info.codec_name.c_str(),
        info.is_lossless ? L"Lossless" : L"Lossy",
        info.is_vbr ? L", VBR" : L"",
        info.sample_rate, info.bits_per_sample,
        FormatChannelsLabel(info.channels).c_str(), info.channels,
        mins, rem, info.avg_bitrate_kbps, mb,
        static_cast<unsigned long long>(info.file_size),
        info.tags.has_tags ? L"Present" : L"None", info.tags.items.size(),
        art_str.c_str());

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
    auto* st = reinterpret_cast<InfoDlgState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_INITDIALOG: {
            st = reinterpret_cast<InfoDlgState*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));
            if (!st) return TRUE;

            SetDlgItemTextW(hwnd, kIdInfoTech, BuildTechnicalSummary(st->path, st->info).c_str());

            auto set_field = [&](int ctrl_id, const char* field) {
                std::wstring v;
                st->info.tags.QueryExtendedField(field, v);
                SetDlgItemTextW(hwnd, ctrl_id, v.c_str());
            };
            set_field(kIdEditTitle, "title");
            set_field(kIdEditArtist, "artist");
            set_field(kIdEditAlbum, "album");
            set_field(kIdEditAlbumArtist, "albumartist");
            set_field(kIdEditTrack, "track");
            set_field(kIdEditDisc, "disc");
            set_field(kIdEditYear, "year");
            set_field(kIdEditGenre, "genre");
            set_field(kIdEditComment, "comment");
            return TRUE;
        }
        case WM_COMMAND: {
            int id = LOWORD(wParam);
            if (id == kIdBtnSave && st) {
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
                if (WriteWmaPropertyUpdates(st->path, updates)) {
                    InvalidateWmaInfoCache(st->path);
                    st->saved = true;
                    WmaFileInfo refreshed;
                    if (ProbeWmaFileCached(st->path, refreshed)) {
                        st->info = std::move(refreshed);
                        SetDlgItemTextW(hwnd, kIdInfoTech, BuildTechnicalSummary(st->path, st->info).c_str());
                    }
                    MessageBoxW(hwnd, L"WMA metadata tags saved successfully.",
                                L"WMA File Information", MB_OK | MB_ICONINFORMATION);
                } else {
                    MessageBoxW(hwnd,
                                L"Failed to save WMA metadata tags.\r\n"
                                L"If this file is currently playing, stop playback first or check file permissions.",
                                L"WMA File Information", MB_OK | MB_ICONERROR);
                }
                return TRUE;
            }
            if (id == IDOK || id == IDCANCEL) {
                EndDialog(hwnd, (st && st->saved) ? 0 : 1);
                return TRUE;
            }
            break;
        }
        case WM_CLOSE:
            EndDialog(hwnd, (st && st->saved) ? 0 : 1);
            return TRUE;
    }
    return FALSE;
}

}  // namespace

void ShowConfigDialog(HWND hwndParent, HINSTANCE hinst) {
    DlgTemplateBuilder dlg;
    dlg.Begin(L"WMA Media Foundation Decoder Settings", 0, 0, 290, 146,
              DS_MODALFRAME | DS_CENTER | WS_POPUP | WS_CAPTION | WS_SYSMENU);

    dlg.AddControlAtom(kClsStatic, 0xFFFF, L"Output bit depth:", 10, 12, 85, 10, SS_LEFT);
    dlg.AddControlAtom(kClsCombo, kIdComboBps, L"", 96, 10, 184, 70,
                       CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP);

    dlg.AddControlAtom(kClsButton, kIdChkDownmix,
                       L"Downmix multichannel WMA Pro (5.1 / 7.1) to stereo",
                       10, 34, 270, 12, BS_AUTOCHECKBOX | WS_TABSTOP);

    dlg.AddControlAtom(kClsStatic, 0xFFFF, L"Decoder backend:", 10, 58, 270, 10, SS_LEFT);
    dlg.AddControlAtom(kClsEdit, kIdMfStatus, L"", 10, 70, 270, 26,
                       ES_LEFT | ES_MULTILINE | ES_READONLY | WS_BORDER);

    dlg.AddControlAtom(kClsStatic, 0xFFFF,
                       L"Replaces DirectShow (quartz.dll) for WMA Standard, Pro, Lossless & Voice.",
                       10, 102, 270, 14, SS_LEFT);

    dlg.AddControlAtom(kClsButton, IDOK, L"OK", 174, 122, 50, 15, BS_DEFPUSHBUTTON | WS_TABSTOP);
    dlg.AddControlAtom(kClsButton, IDCANCEL, L"Cancel", 230, 122, 50, 15, BS_PUSHBUTTON | WS_TABSTOP);

    DialogBoxIndirectParamW(hinst, dlg.Data(), hwndParent, ConfigDlgProc, 0);
}

void ShowAboutDialog(HWND hwndParent) {
#ifdef _WIN64
    const wchar_t* arch = L"64-bit (x64)";
#else
    const wchar_t* arch = L"32-bit (x86)";
#endif
    std::wstring msg =
        L"Windows Media Audio (WMA) Decoder Plug-in v1.0 (" + std::wstring(arch) + L")\r\n\r\n"
        L"Decodes WMA Standard, WMA Pro (24-bit / surround), WMA Lossless, and WMA Voice\r\n"
        L"using native Windows Media Foundation (no DirectShow / quartz.dll).\r\n\r\n"
        L"Features:\r\n"
        L"  - Fast native ASF header & metadata parser (UTF-16, Cover Art, ReplayGain)\r\n"
        L"  - Metadata tag editing via Windows Shell PropertyStore\r\n"
        L"  - 16-bit / 24-bit integer PCM playback + 32-bit float ExtendedRead\r\n"
        L"  - Sample-accurate seeking with ASF keyframe pre-roll\r\n\r\n"
        L"Status: " + GetMfStatusText();

    MessageBoxW(hwndParent, msg.c_str(), L"About WMA Media Foundation Decoder", MB_OK | MB_ICONINFORMATION);
}

int ShowTrackInfoDialog(HWND hwndParent, HINSTANCE hinst, const std::wstring& path, const WmaFileInfo& info) {
    InfoDlgState state;
    state.path = path;
    state.info = info;

    DlgTemplateBuilder dlg;
    dlg.Begin(L"WMA File Information & Tags", 0, 0, 344, 256,
              DS_MODALFRAME | DS_CENTER | WS_POPUP | WS_CAPTION | WS_SYSMENU);

    dlg.AddControlAtom(kClsEdit, kIdInfoTech, L"", 8, 8, 328, 72,
                       ES_LEFT | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_BORDER);

    short y = 88;
    auto add_row = [&](const wchar_t* label, uint16_t id) {
        dlg.AddControlAtom(kClsStatic, 0xFFFF, label, 8, y + 2, 62, 10, SS_LEFT);
        dlg.AddControlAtom(kClsEdit, id, L"", 72, y, 264, 13, ES_LEFT | ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP);
        y += 17;
    };
    add_row(L"Title:", kIdEditTitle);
    add_row(L"Artist:", kIdEditArtist);
    add_row(L"Album:", kIdEditAlbum);
    add_row(L"Album Artist:", kIdEditAlbumArtist);

    dlg.AddControlAtom(kClsStatic, 0xFFFF, L"Track:", 8, y + 2, 62, 10, SS_LEFT);
    dlg.AddControlAtom(kClsEdit, kIdEditTrack, L"", 72, y, 56, 13, ES_LEFT | ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP);
    dlg.AddControlAtom(kClsStatic, 0xFFFF, L"Disc:", 136, y + 2, 24, 10, SS_LEFT);
    dlg.AddControlAtom(kClsEdit, kIdEditDisc, L"", 162, y, 54, 13, ES_LEFT | ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP);
    dlg.AddControlAtom(kClsStatic, 0xFFFF, L"Year:", 224, y + 2, 24, 10, SS_LEFT);
    dlg.AddControlAtom(kClsEdit, kIdEditYear, L"", 250, y, 86, 13, ES_LEFT | ES_AUTOHSCROLL | WS_BORDER | WS_TABSTOP);
    y += 17;

    add_row(L"Genre:", kIdEditGenre);

    dlg.AddControlAtom(kClsStatic, 0xFFFF, L"Comment:", 8, y + 2, 62, 10, SS_LEFT);
    dlg.AddControlAtom(kClsEdit, kIdEditComment, L"", 72, y, 264, 24,
                       ES_LEFT | ES_MULTILINE | ES_AUTOVSCROLL | WS_VSCROLL | WS_BORDER | WS_TABSTOP);

    dlg.AddControlAtom(kClsButton, kIdBtnSave, L"Save Tags", 168, 234, 62, 15, BS_PUSHBUTTON | WS_TABSTOP);
    dlg.AddControlAtom(kClsButton, IDOK, L"Close", 236, 234, 50, 15, BS_DEFPUSHBUTTON | WS_TABSTOP);
    dlg.AddControlAtom(kClsButton, IDCANCEL, L"Cancel", 290, 234, 46, 15, BS_PUSHBUTTON | WS_TABSTOP);

    INT_PTR r = DialogBoxIndirectParamW(hinst, dlg.Data(), hwndParent, InfoDlgProc,
                                        reinterpret_cast<LPARAM>(&state));
    return (r == 0) ? 0 : 1;
}

}  // namespace wmaplugin
