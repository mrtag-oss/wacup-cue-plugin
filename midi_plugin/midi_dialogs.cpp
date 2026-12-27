#include "midi_dialogs.h"
#include "dls_loader.h"
#include "synth_engine.h"
#include "winmm_midi.h"

#include <commctrl.h>
#include <commdlg.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <vector>

namespace midisynth {

namespace {

// Control IDs for Configure dialog
constexpr int IDC_RAD_PCM       = 1001;
constexpr int IDC_RAD_WINMM     = 1002;
constexpr int IDC_EDT_BANK      = 1003;
constexpr int IDC_BTN_BROWSE    = 1004;
constexpr int IDC_BTN_DEFAULT   = 1005;
constexpr int IDC_LBL_BANKSTAT  = 1006;
constexpr int IDC_CMB_SRATE     = 1007;
constexpr int IDC_CMB_POLY      = 1008;
constexpr int IDC_CMB_GAIN      = 1009;
constexpr int IDC_CHK_REVERB    = 1010;
constexpr int IDC_CMB_REVERB    = 1011;
constexpr int IDC_CHK_LOOP      = 1012;
constexpr int IDC_CMB_WINMM     = 1013;
constexpr int IDC_CHK_ML_AUTO   = 1014;
constexpr int IDC_LBL_BANK      = 1015;
constexpr int IDC_LBL_SRATE     = 1016;
constexpr int IDC_LBL_POLY      = 1017;
constexpr int IDC_LBL_GAIN      = 1018;
constexpr int IDC_LBL_WINMM     = 1019;
constexpr int IDC_LBL_NOTE      = 1020;

// Control IDs for InfoBox dialog
constexpr int IDC_INFO_EDIT     = 2001;

// Helper to build an in-memory DLGTEMPLATEEX / DLGTEMPLATE
class DialogBuilder {
public:
    DialogBuilder(const wchar_t* title, short w, short h, DWORD style) {
        // Standard DLGTEMPLATE (18 bytes) + menu(0) + class(0) + title + font
        AppendU32(style | DS_SETFONT | DS_MODALFRAME | WS_POPUP | WS_CAPTION | WS_SYSMENU);
        AppendU32(0);  // dwExtendedStyle
        count_offset_ = buf_.size();
        AppendU16(0);  // cdit (patched later)
        AppendS16(0);
        AppendS16(0);
        AppendS16(w);
        AppendS16(h);
        AppendU16(0);  // menu
        AppendU16(0);  // class
        AppendWStr(title);
        AppendU16(9);  // point size
        AppendWStr(L"Segoe UI");
    }

    void AddItem(WORD atom_class, WORD id, short x, short y, short w, short h,
                 DWORD style, const wchar_t* text, DWORD ex_style = 0) {
        Align4();
        AppendU32(style | WS_CHILD | WS_VISIBLE);
        AppendU32(ex_style);
        AppendS16(x);
        AppendS16(y);
        AppendS16(w);
        AppendS16(h);
        AppendU16(id);
        AppendU16(0xFFFFu);
        AppendU16(atom_class);  // 0x0080 Button, 0x0081 Edit, 0x0082 Static, 0x0085 ComboBox
        AppendWStr(text ? text : L"");
        AppendU16(0);  // creation data
        ++item_count_;
    }

    const DLGTEMPLATE* Finalize() {
        buf_[count_offset_] = static_cast<uint8_t>(item_count_ & 0xFFu);
        buf_[count_offset_ + 1] = static_cast<uint8_t>((item_count_ >> 8) & 0xFFu);
        return reinterpret_cast<const DLGTEMPLATE*>(buf_.data());
    }

private:
    void Align4() {
        while (buf_.size() & 3u) buf_.push_back(0);
    }
    void AppendU16(uint16_t v) {
        buf_.push_back(static_cast<uint8_t>(v & 0xFFu));
        buf_.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    }
    void AppendS16(int16_t v) { AppendU16(static_cast<uint16_t>(v)); }
    void AppendU32(uint32_t v) {
        AppendU16(static_cast<uint16_t>(v & 0xFFFFu));
        AppendU16(static_cast<uint16_t>((v >> 16) & 0xFFFFu));
    }
    void AppendWStr(const wchar_t* s) {
        while (*s) {
            AppendU16(static_cast<uint16_t>(*s));
            ++s;
        }
        AppendU16(0);
    }

    std::vector<uint8_t> buf_;
    size_t count_offset_ = 0;
    uint16_t item_count_ = 0;
};

struct ConfigDialogState {
    PluginSettings settings;
    std::vector<MidiOutDeviceInfo> devices;
    bool bank_valid = true;
    std::wstring bank_error;
};

std::wstring BankStrToWide(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(),
                                static_cast<int>(s.size()), nullptr, 0);
    if (n > 0) {
        std::wstring w(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(),
                            static_cast<int>(s.size()), &w[0], n);
        return w;
    }
    // Many .sf2 / .dls INAM chunks use legacy ANSI (Windows-1251/1252) encoding.
    n = MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_ACP, 0, s.c_str(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

void UpdateBankStatusLabel(HWND hdlg, ConfigDialogState* state, const std::wstring& path) {
    BankStatus st = SoundBankCache::Instance().ProbeBank(path);
    std::wstring msg;
    if (st.loaded) {
        const wchar_t* kind_str = (st.kind == SoundBankKind::Sf2) ? L"SF2" : L"DLS";
        std::wstring bname = BankStrToWide(st.bank_name);
        if (bname.empty()) bname = L"(Unnamed Bank)";
        wchar_t buf[512];
        _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"Active [%ls]: %ls (%d presets)",
                     kind_str, bname.c_str(), st.preset_count);
        msg = buf;
        if (state) {
            state->bank_valid = true;
            state->bank_error.clear();
        }
    } else {
        std::wstring errw = BankStrToWide(st.error);
        msg = L"Error: " + errw;
        if (state) {
            state->bank_valid = false;
            state->bank_error = errw;
        }
    }
    SetDlgItemTextW(hdlg, IDC_LBL_BANKSTAT, msg.c_str());
}

void UpdateBackendControlStates(HWND hdlg) {
    bool is_pcm = (IsDlgButtonChecked(hdlg, IDC_RAD_PCM) == BST_CHECKED);
    bool reverb_on = (IsDlgButtonChecked(hdlg, IDC_CHK_REVERB) == BST_CHECKED);

    EnableWindow(GetDlgItem(hdlg, IDC_LBL_BANK), is_pcm);
    EnableWindow(GetDlgItem(hdlg, IDC_EDT_BANK), is_pcm);
    EnableWindow(GetDlgItem(hdlg, IDC_BTN_BROWSE), is_pcm);
    EnableWindow(GetDlgItem(hdlg, IDC_BTN_DEFAULT), is_pcm);
    EnableWindow(GetDlgItem(hdlg, IDC_LBL_BANKSTAT), is_pcm);
    EnableWindow(GetDlgItem(hdlg, IDC_LBL_SRATE), is_pcm);
    EnableWindow(GetDlgItem(hdlg, IDC_CMB_SRATE), is_pcm);
    EnableWindow(GetDlgItem(hdlg, IDC_LBL_POLY), is_pcm);
    EnableWindow(GetDlgItem(hdlg, IDC_CMB_POLY), is_pcm);
    EnableWindow(GetDlgItem(hdlg, IDC_LBL_GAIN), is_pcm);
    EnableWindow(GetDlgItem(hdlg, IDC_CMB_GAIN), is_pcm);
    EnableWindow(GetDlgItem(hdlg, IDC_CHK_REVERB), is_pcm);
    EnableWindow(GetDlgItem(hdlg, IDC_CMB_REVERB), is_pcm && reverb_on);

    EnableWindow(GetDlgItem(hdlg, IDC_LBL_WINMM), !is_pcm);
    EnableWindow(GetDlgItem(hdlg, IDC_CMB_WINMM), !is_pcm);
}

INT_PTR CALLBACK ConfigDlgProc(HWND hdlg, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* st = reinterpret_cast<ConfigDialogState*>(GetWindowLongPtrW(hdlg, GWLP_USERDATA));

    switch (msg) {
        case WM_INITDIALOG: {
            st = reinterpret_cast<ConfigDialogState*>(lParam);
            SetWindowLongPtrW(hdlg, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(st));

            CheckRadioButton(hdlg, IDC_RAD_PCM, IDC_RAD_WINMM,
                             (st->settings.backend == OutputBackend::SystemWinMm) ? IDC_RAD_WINMM : IDC_RAD_PCM);

            SetDlgItemTextW(hdlg, IDC_EDT_BANK,
                            st->settings.soundbank_path.empty() ? L"(Windows default: gm.dls)"
                                                                : st->settings.soundbank_path.c_str());
            UpdateBankStatusLabel(hdlg, st, st->settings.soundbank_path);

            // Sample rates
            HWND hSr = GetDlgItem(hdlg, IDC_CMB_SRATE);
            static const int kRates[3] = {44100, 48000, 96000};
            static const wchar_t* kRateLabels[3] = {L"44100 Hz", L"48000 Hz", L"96000 Hz"};
            int sr_sel = 0;
            for (int i = 0; i < 3; ++i) {
                SendMessageW(hSr, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(kRateLabels[i]));
                if (st->settings.sample_rate == kRates[i]) sr_sel = i;
            }
            SendMessageW(hSr, CB_SETCURSEL, sr_sel, 0);

            // Polyphony (nearest match in case INI was edited manually)
            HWND hPoly = GetDlgItem(hdlg, IDC_CMB_POLY);
            static const int kPolys[4] = {64, 128, 256, 512};
            int poly_sel = 2;
            int best_poly_diff = 999999;
            for (int i = 0; i < 4; ++i) {
                wchar_t buf[32];
                _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%d voices", kPolys[i]);
                SendMessageW(hPoly, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(buf));
                int d = std::abs(st->settings.max_polyphony - kPolys[i]);
                if (d < best_poly_diff) {
                    best_poly_diff = d;
                    poly_sel = i;
                }
            }
            SendMessageW(hPoly, CB_SETCURSEL, poly_sel, 0);

            // Master Gain (-12 dB .. +12 dB in 2 dB steps; avoid user32 wsprintfW which lacks %+d)
            HWND hGain = GetDlgItem(hdlg, IDC_CMB_GAIN);
            int gain_sel = 6;  // 0 dB
            int best_gain_diff = 999999;
            for (int db = -12, idx = 0; db <= 12; db += 2, ++idx) {
                wchar_t buf[32];
                _snwprintf_s(buf, _countof(buf), _TRUNCATE, (db > 0) ? L"+%d dB" : L"%d dB", db);
                SendMessageW(hGain, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(buf));
                int d = std::abs(st->settings.gain_tenths_db - db * 10);
                if (d < best_gain_diff) {
                    best_gain_diff = d;
                    gain_sel = idx;
                }
            }
            SendMessageW(hGain, CB_SETCURSEL, gain_sel, 0);

            // Reverb
            CheckDlgButton(hdlg, IDC_CHK_REVERB, st->settings.reverb_enabled ? BST_CHECKED : BST_UNCHECKED);
            HWND hRev = GetDlgItem(hdlg, IDC_CMB_REVERB);
            static const int kWet[5] = {10, 22, 35, 48, 60};
            static const wchar_t* kWetLbl[5] = {L"Light (10%)", L"Medium (22%)", L"Hall (35%)", L"Large (48%)", L"Cathedral (60%)"};
            int rev_sel = 1;
            int best_diff = 999;
            for (int i = 0; i < 5; ++i) {
                SendMessageW(hRev, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(kWetLbl[i]));
                int d = std::abs(st->settings.reverb_wet_pct - kWet[i]);
                if (d < best_diff) { best_diff = d; rev_sel = i; }
            }
            SendMessageW(hRev, CB_SETCURSEL, rev_sel, 0);

            // Loop & Media Library auto-add
            CheckDlgButton(hdlg, IDC_CHK_LOOP, st->settings.loop_playback ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_ML_AUTO, st->settings.auto_add_playlist_to_ml ? BST_CHECKED : BST_UNCHECKED);

            // Windows MIDI Out devices
            st->devices = EnumerateMidiOutDevices();
            HWND hDev = GetDlgItem(hdlg, IDC_CMB_WINMM);
            int dev_sel = 0;
            for (size_t i = 0; i < st->devices.size(); ++i) {
                SendMessageW(hDev, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(st->devices[i].name.c_str()));
                if (!st->settings.winmm_device_name.empty() &&
                    st->devices[i].name == st->settings.winmm_device_name) {
                    dev_sel = static_cast<int>(i);
                } else if (st->settings.winmm_device_name.empty() &&
                           st->devices[i].id == st->settings.winmm_device_id) {
                    dev_sel = static_cast<int>(i);
                }
            }
            SendMessageW(hDev, CB_SETCURSEL, dev_sel, 0);

            UpdateBackendControlStates(hdlg);
            return TRUE;
        }

        case WM_COMMAND: {
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);
            if ((id == IDC_RAD_PCM || id == IDC_RAD_WINMM || id == IDC_CHK_REVERB) && code == BN_CLICKED) {
                UpdateBackendControlStates(hdlg);
                return TRUE;
            }
            if (id == IDC_BTN_BROWSE && code == BN_CLICKED && st) {
                wchar_t file_buf[MAX_PATH * 2] = {};
                std::wstring init_dir;
                if (!st->settings.soundbank_path.empty()) {
                    DWORD attrs = GetFileAttributesW(st->settings.soundbank_path.c_str());
                    if (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
                        wcsncpy_s(file_buf, st->settings.soundbank_path.c_str(), _TRUNCATE);
                    } else {
                        auto sl = st->settings.soundbank_path.find_last_of(L"\\/");
                        if (sl != std::wstring::npos && sl > 0) {
                            std::wstring dir = st->settings.soundbank_path.substr(0, sl);
                            DWORD da = GetFileAttributesW(dir.c_str());
                            if (da != INVALID_FILE_ATTRIBUTES && (da & FILE_ATTRIBUTE_DIRECTORY)) {
                                init_dir = dir;
                            }
                        }
                    }
                }
                OPENFILENAMEW ofn = {};
                ofn.lStructSize = sizeof(ofn);
                ofn.hwndOwner = hdlg;
                ofn.lpstrFilter = L"SoundFont / DLS Banks (*.sf2;*.dls)\0*.sf2;*.dls\0"
                                  L"SoundFont 2 (*.sf2)\0*.sf2\0"
                                  L"Downloadable Sounds (*.dls)\0*.dls\0"
                                  L"All Files (*.*)\0*.*\0";
                ofn.lpstrFile = file_buf;
                ofn.nMaxFile = _countof(file_buf);
                if (!init_dir.empty()) {
                    ofn.lpstrInitialDir = init_dir.c_str();
                }
                ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
                if (GetOpenFileNameW(&ofn)) {
                    st->settings.soundbank_path = file_buf;
                    SetDlgItemTextW(hdlg, IDC_EDT_BANK, file_buf);
                    UpdateBankStatusLabel(hdlg, st, st->settings.soundbank_path);
                }
                return TRUE;
            }
            if (id == IDC_BTN_DEFAULT && code == BN_CLICKED && st) {
                st->settings.soundbank_path.clear();
                SetDlgItemTextW(hdlg, IDC_EDT_BANK, L"(Windows default: gm.dls)");
                UpdateBankStatusLabel(hdlg, st, st->settings.soundbank_path);
                return TRUE;
            }
            if (id == IDOK && code == BN_CLICKED && st) {
                OutputBackend chosen_backend = (IsDlgButtonChecked(hdlg, IDC_RAD_WINMM) == BST_CHECKED)
                                                   ? OutputBackend::SystemWinMm
                                                   : OutputBackend::SoftwarePcm;

                if (chosen_backend == OutputBackend::SoftwarePcm &&
                    !st->settings.soundbank_path.empty() && !st->bank_valid) {
                    std::wstring warn = L"The selected sound bank could not be loaded:\r\n" +
                                        st->bank_error +
                                        L"\r\n\r\nSave anyway (playback will fall back to Windows default gm.dls)?";
                    if (MessageBoxW(hdlg, warn.c_str(), L"Sound Bank Warning",
                                    MB_YESNO | MB_ICONWARNING) != IDYES) {
                        return TRUE;
                    }
                }

                st->settings.backend = chosen_backend;

                static const int kRates[3] = {44100, 48000, 96000};
                int sr_i = static_cast<int>(SendDlgItemMessageW(hdlg, IDC_CMB_SRATE, CB_GETCURSEL, 0, 0));
                st->settings.sample_rate = (sr_i >= 0 && sr_i < 3) ? kRates[sr_i] : 44100;

                static const int kPolys[4] = {64, 128, 256, 512};
                int poly_i = static_cast<int>(SendDlgItemMessageW(hdlg, IDC_CMB_POLY, CB_GETCURSEL, 0, 0));
                st->settings.max_polyphony = (poly_i >= 0 && poly_i < 4) ? kPolys[poly_i] : 256;

                int gain_i = static_cast<int>(SendDlgItemMessageW(hdlg, IDC_CMB_GAIN, CB_GETCURSEL, 0, 0));
                if (gain_i < 0 || gain_i > 12) gain_i = 6;
                st->settings.gain_tenths_db = (-12 + gain_i * 2) * 10;

                st->settings.reverb_enabled = (IsDlgButtonChecked(hdlg, IDC_CHK_REVERB) == BST_CHECKED);
                static const int kWet[5] = {10, 22, 35, 48, 60};
                int rev_i = static_cast<int>(SendDlgItemMessageW(hdlg, IDC_CMB_REVERB, CB_GETCURSEL, 0, 0));
                st->settings.reverb_wet_pct = (rev_i >= 0 && rev_i < 5) ? kWet[rev_i] : 22;

                st->settings.loop_playback = (IsDlgButtonChecked(hdlg, IDC_CHK_LOOP) == BST_CHECKED);
                st->settings.auto_add_playlist_to_ml = (IsDlgButtonChecked(hdlg, IDC_CHK_ML_AUTO) == BST_CHECKED);

                int dev_i = static_cast<int>(SendDlgItemMessageW(hdlg, IDC_CMB_WINMM, CB_GETCURSEL, 0, 0));
                if (dev_i >= 0 && static_cast<size_t>(dev_i) < st->devices.size()) {
                    st->settings.winmm_device_id = st->devices[static_cast<size_t>(dev_i)].id;
                    st->settings.winmm_device_name = st->devices[static_cast<size_t>(dev_i)].name;
                }

                SetPluginSettings(st->settings);
                EndDialog(hdlg, IDOK);
                return TRUE;
            }
            if (id == IDCANCEL && code == BN_CLICKED) {
                EndDialog(hdlg, IDCANCEL);
                return TRUE;
            }
            break;
        }
    }
    return FALSE;
}

INT_PTR CALLBACK InfoDlgProc(HWND hdlg, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_INITDIALOG: {
            const auto* text = reinterpret_cast<const std::wstring*>(lParam);
            if (text) {
                SetDlgItemTextW(hdlg, IDC_INFO_EDIT, text->c_str());
            }
            SendDlgItemMessageW(hdlg, IDC_INFO_EDIT, EM_SETSEL, 0, 0);
            SetFocus(GetDlgItem(hdlg, IDOK));
            return FALSE;
        }
        case WM_COMMAND:
            if (LOWORD(wParam) == IDOK || LOWORD(wParam) == IDCANCEL) {
                EndDialog(hdlg, 0);
                return TRUE;
            }
            break;
    }
    return FALSE;
}

}  // namespace

void ShowConfigDialog(HWND hwnd_parent, HINSTANCE hinst) {
    ConfigDialogState state;
    state.settings = GetPluginSettings();

    DialogBuilder db(L"WACUP MIDI Synthesizer Configuration", 310, 274, DS_CENTER);

    // Output backend group
    db.AddItem(0x0080, 0, 8, 6, 294, 42, BS_GROUPBOX, L"Output Engine");
    db.AddItem(0x0080, IDC_RAD_PCM, 16, 18, 278, 12, BS_AUTORADIOBUTTON | WS_GROUP | WS_TABSTOP,
               L"Software PCM Synthesizer (.sf2 / Windows gm.dls -> WACUP Output / EQ / Vis)");
    db.AddItem(0x0080, IDC_RAD_WINMM, 16, 32, 278, 12, BS_AUTORADIOBUTTON,
               L"System Windows MIDI Out (winmm.dll: GS Wavetable / VirtualMIDISynth / Port)");

    // Software synthesizer group (WS_GROUP ends the radio button group cleanly)
    db.AddItem(0x0080, 0, 8, 53, 294, 92, BS_GROUPBOX | WS_GROUP, L"Software Synthesizer (TinySoundFont)");
    db.AddItem(0x0082, IDC_LBL_BANK, 16, 66, 50, 10, SS_LEFT, L"Sound Bank:");
    db.AddItem(0x0081, IDC_EDT_BANK, 68, 64, 134, 14,
               ES_AUTOHSCROLL | ES_READONLY | WS_GROUP | WS_TABSTOP, L"", WS_EX_CLIENTEDGE);
    db.AddItem(0x0080, IDC_BTN_BROWSE, 206, 63, 44, 15, BS_PUSHBUTTON | WS_TABSTOP, L"Browse...");
    db.AddItem(0x0080, IDC_BTN_DEFAULT, 253, 63, 42, 15, BS_PUSHBUTTON | WS_TABSTOP, L"Default");
    db.AddItem(0x0082, IDC_LBL_BANKSTAT, 16, 82, 278, 11, SS_LEFT | SS_PATHELLIPSIS | SS_NOPREFIX, L"");

    db.AddItem(0x0082, IDC_LBL_SRATE, 16, 100, 50, 10, SS_LEFT, L"Sample Rate:");
    db.AddItem(0x0085, IDC_CMB_SRATE, 68, 98, 74, 80, CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, L"");
    db.AddItem(0x0082, IDC_LBL_POLY, 152, 100, 46, 10, SS_LEFT, L"Polyphony:");
    db.AddItem(0x0085, IDC_CMB_POLY, 202, 98, 92, 80, CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, L"");

    db.AddItem(0x0082, IDC_LBL_GAIN, 16, 120, 50, 10, SS_LEFT, L"Master Gain:");
    db.AddItem(0x0085, IDC_CMB_GAIN, 68, 118, 74, 100, CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, L"");
    db.AddItem(0x0080, IDC_CHK_REVERB, 152, 120, 46, 11, BS_AUTOCHECKBOX | WS_TABSTOP, L"Reverb:");
    db.AddItem(0x0085, IDC_CMB_REVERB, 202, 118, 92, 80, CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, L"");

    // System Windows MIDI Out group
    db.AddItem(0x0080, 0, 8, 150, 294, 34, BS_GROUPBOX, L"System Windows MIDI Out Device");
    db.AddItem(0x0082, IDC_LBL_WINMM, 16, 165, 50, 10, SS_LEFT, L"MIDI Port:");
    db.AddItem(0x0085, IDC_CMB_WINMM, 68, 163, 226, 100, CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, L"");

    // Shared playback & Media Library options (apply to both engines)
    db.AddItem(0x0080, 0, 8, 189, 294, 42, BS_GROUPBOX, L"Playback && Media Library");
    db.AddItem(0x0080, IDC_CHK_LOOP, 16, 201, 278, 12, BS_AUTOCHECKBOX | WS_TABSTOP,
               L"Loop MIDI playback continuously");
    db.AddItem(0x0080, IDC_CHK_ML_AUTO, 16, 215, 278, 12, BS_AUTOCHECKBOX | WS_TABSTOP,
               L"Auto-add queued MIDI playlist tracks to Local Library");

    db.AddItem(0x0082, IDC_LBL_NOTE, 10, 236, 290, 10, SS_LEFT | SS_NOPREFIX,
               L"Gain, Reverb, Polyphony & Loop apply immediately; engine/bank/rate on next track.");

    // OK / Cancel
    db.AddItem(0x0080, IDOK, 198, 252, 50, 15, BS_DEFPUSHBUTTON | WS_TABSTOP, L"OK");
    db.AddItem(0x0080, IDCANCEL, 252, 252, 50, 15, BS_PUSHBUTTON | WS_TABSTOP, L"Cancel");

    DialogBoxIndirectParamW(hinst, db.Finalize(), hwnd_parent, ConfigDlgProc,
                            reinterpret_cast<LPARAM>(&state));
}

void ShowAboutDialog(HWND hwnd_parent) {
#ifdef _WIN64
    const wchar_t* arch = L"x64 (64-bit)";
#else
    const wchar_t* arch = L"x86 (32-bit)";
#endif
    wchar_t msg[1024];
    _snwprintf_s(msg, _countof(msg), _TRUNCATE,
        L"WACUP MIDI Synthesizer Input Plug-in (in_midisynth.dll)\r\n"
        L"Version 1.0.0 — %ls\r\n\r\n"
        L"Supported formats: .MID, .MIDI, .RMI, .RMID, .KAR, .SMF\r\n\r\n"
        L"Engines:\r\n"
        L" - Software PCM Synth: TinySoundFont (MIT) + native SoundFont 2 (.sf2)\r\n"
        L"   and built-in Windows General MIDI DLS (gm.dls) converter + Stereo Reverb\r\n"
        L" - System Windows MIDI Out (winmm.dll): GS Wavetable / VirtualMIDISynth / Hardware\r\n"
        L" - ExtendedRead support for WACUP Waveform Seeker & Format Converter",
        arch);
    MessageBoxW(hwnd_parent, msg, L"About MIDI Synthesizer Plug-in", MB_OK | MB_ICONINFORMATION);
}

int ShowTrackInfoDialog(HWND hwnd_parent, HINSTANCE hinst, const std::wstring& file_path,
                        const MidiSongInfo& info) {
    PluginSettings s = GetPluginSettings();
    std::wstring text;
    wchar_t buf[512];

    text += L"File: " + file_path + L"\r\n";
    const wchar_t* cont = (info.container == MidiFileContainer::Riff) ? L"RIFF MIDI (RMID)" : L"Standard MIDI File (SMF)";
    _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"Container: %ls (Format %u)\r\n", cont, info.format);
    text += buf;

    uint32_t sec = info.duration_ms / 1000;
    _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"Duration: %u:%02u.%03u (%u ms)\r\n",
                 sec / 60, sec % 60, info.duration_ms % 1000, info.duration_ms);
    text += buf;

    int ch_count = 0;
    for (int i = 0; i < 16; ++i) {
        if (info.used_channels_mask & (1u << i)) ++ch_count;
    }
    _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                 L"Tracks: %u | Channels used: %d | Notes: %u | Events: %u\r\n",
                 info.num_tracks, ch_count, info.note_count, info.event_count);
    text += buf;

    if (info.is_smpte) {
        _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"Timing: SMPTE (0x%04X)\r\n", info.division);
    } else {
        _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                     L"Timing: %u PPQN | Initial Tempo: %.1f BPM (%u tempo changes)\r\n",
                     info.division, info.initial_bpm, info.tempo_changes);
    }
    text += buf;

    if (!info.reset_standard.empty()) {
        text += L"MIDI Standard: " + BankStrToWide(info.reset_standard) + L"\r\n";
    }

    // Active engine info
    if (s.backend == OutputBackend::SystemWinMm) {
        text += L"Engine: Windows MIDI Out (" +
                (s.winmm_device_name.empty() ? L"MIDI Mapper" : s.winmm_device_name) + L")\r\n";
    } else {
        BankStatus bs = SoundBankCache::Instance().ProbeBank(s.soundbank_path);
        text += L"Engine: Software PCM Synth (" + std::to_wstring(s.sample_rate) + L" Hz, " +
                (bs.loaded ? BankStrToWide(bs.bank_name) : L"fallback: Windows gm.dls") + L")\r\n";
    }

    text += L"\r\n--- Embedded Metadata ---\r\n";
    if (!info.title.empty()) text += L"Title: " + info.title + L"\r\n";
    if (!info.artist.empty()) text += L"Artist: " + info.artist + L"\r\n";
    if (!info.copyright.empty()) text += L"Copyright: " + info.copyright + L"\r\n";
    if (!info.genre.empty()) text += L"Genre: " + info.genre + L"\r\n";
    if (!info.year.empty()) text += L"Year: " + info.year + L"\r\n";
    if (!info.comment.empty()) text += L"Comment: " + info.comment + L"\r\n";
    if (!info.lyrics_preview.empty()) text += L"\r\nLyrics preview:\r\n" + info.lyrics_preview + L"\r\n";

    DialogBuilder db(L"MIDI File Information", 290, 210, DS_CENTER);
    db.AddItem(0x0081, IDC_INFO_EDIT, 8, 8, 274, 174,
               ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_BORDER | WS_TABSTOP, L"");
    db.AddItem(0x0080, IDOK, 232, 188, 50, 15, BS_DEFPUSHBUTTON | WS_TABSTOP, L"Close");

    DialogBoxIndirectParamW(hinst, db.Finalize(), hwnd_parent, InfoDlgProc,
                            reinterpret_cast<LPARAM>(&text));
    return 0;  // INFOBOX_UNCHANGED
}

}  // namespace midisynth
