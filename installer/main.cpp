#include "guard_ops.h"
#include "payload_bundle.h"

#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace wacup_setup {

namespace {

// Control IDs
constexpr int IDC_LBL_TITLE     = 1001;
constexpr int IDC_LBL_SUBTITLE  = 1002;
constexpr int IDC_BTN_LANG      = 1003;

constexpr int IDC_GRP_TARGETS   = 1010;
constexpr int IDC_CHK_X86       = 1011;
constexpr int IDC_EDT_X86       = 1012;
constexpr int IDC_BTN_BROWSE86  = 1013;
constexpr int IDC_LBL_STAT86    = 1014;
constexpr int IDC_CHK_X64       = 1015;
constexpr int IDC_EDT_X64       = 1016;
constexpr int IDC_BTN_BROWSE64  = 1017;
constexpr int IDC_LBL_STAT64    = 1018;

constexpr int IDC_GRP_COMPS     = 1020;
constexpr int IDC_CHK_CUE       = 1021;
constexpr int IDC_CHK_NDE       = 1022;
constexpr int IDC_CHK_LOADER    = 1023;
constexpr int IDC_CHK_MIDI      = 1024;
constexpr int IDC_CHK_TAK       = 1025;
constexpr int IDC_CHK_WMA       = 1026;

constexpr int IDC_GRP_OPTS      = 1030;
constexpr int IDC_CHK_LOCK      = 1031;
constexpr int IDC_CHK_LEGACY    = 1032;

constexpr int IDC_BTN_INSTALL   = 1041;
constexpr int IDC_BTN_RESTORE   = 1042;
constexpr int IDC_BTN_SAFEUPD   = 1043;
constexpr int IDC_BTN_UNLOCK    = 1044;
constexpr int IDC_BTN_UNINSTALL = 1045;

constexpr int IDC_PROGRESS      = 1050;
constexpr int IDC_EDT_LOG       = 1051;
constexpr int IDC_LBL_FOOTER    = 1052;

constexpr UINT WM_APP_LOG       = WM_APP + 10;
constexpr UINT WM_APP_PROGRESS  = WM_APP + 11;
constexpr UINT WM_APP_DONE      = WM_APP + 12;
constexpr UINT WM_APP_AUTOSTART = WM_APP + 13;

// ---- Localized Strings (Russian / English) ----

struct UiStrings {
    const wchar_t* win_title;
    const wchar_t* header_title;
    const wchar_t* header_sub;
    const wchar_t* lang_btn;
    const wchar_t* grp_targets;
    const wchar_t* chk_x86;
    const wchar_t* chk_x64;
    const wchar_t* btn_browse;
    const wchar_t* grp_comps;
    const wchar_t* chk_cue;
    const wchar_t* chk_nde;
    const wchar_t* chk_loader;
    const wchar_t* chk_midi;
    const wchar_t* chk_tak;
    const wchar_t* chk_wma;
    const wchar_t* grp_opts;
    const wchar_t* chk_lock;
    const wchar_t* chk_legacy;
    const wchar_t* btn_install;
    const wchar_t* btn_restore;
    const wchar_t* btn_safeupd;
    const wchar_t* btn_unlock;
    const wchar_t* btn_uninstall;
    const wchar_t* btn_close;
    const wchar_t* footer_hint;
    const wchar_t* not_found;
    const wchar_t* running_prompt;
    const wchar_t* running_title;
    const wchar_t* still_running;
    const wchar_t* uninstall_confirm;
    const wchar_t* uninstall_title;
    const wchar_t* pick_installer_title;
    const wchar_t* pick_folder_title;
    const wchar_t* done_ok;
    const wchar_t* done_err;
};

const UiStrings kStrEn = {
    L"WACUP Plugins Pack Installer",
    L"WACUP Plugins Pack Installer (x86 & x64)",
    L"Self-contained setup with SHA-256 verification, ABI checks and NTFS update protection",
    L"RU",
    L"WACUP Installations",
    L"WACUP 32-bit (x86):",
    L"WACUP 64-bit (x64):",
    L"Browse...",
    L"Components",
    L"CUE Sheet Input Plug-in (in_cuesheet.dll + tak_deco_lib.dll)",
    L"SQLite NDE Database Bridge (nde.dll — backs up nde.orig.dll + ABI check)",
    L"x64 3rd-Party Plug-in Loader (gen_bigclock2.dll — x64 only + Winamp.dll ABI check)",
    L"MIDI Synthesizer Plug-in (in_midisynth.dll — TinySoundFont SF2/gm.dls + WinMM)",
    L"TAK Lossless Audio Decoder (in_takdeco.dll + tak_deco_lib.dll)",
    L"WMA Media Foundation Decoder (in_mfwma.dll — replaces DirectShow in_what.dll)",
    L"Protection && Compatibility Options",
    L"Enable NTFS overwrite protection after install (Lock + Golden Vault)",
    L"Disable legacy x86 in_midi.dll / in_tak.dll (-> .off) to avoid conflicts",
    L"Install / Update",
    L"Restore",
    L"Safe Update...",
    L"Unlock All",
    L"Uninstall",
    L"Close",
    L"Tip: Drag & drop WACUP_Preview_*.exe onto this window for Safe Update.",
    L"Not found (folder missing or no Plugins subfolder)",
    L"WACUP is currently running. Close WACUP automatically and continue?",
    L"WACUP is Running",
    L"Please close WACUP manually and try again.",
    L"Uninstall the selected plugins (and restore stock nde.dll / legacy plugins if checked)?",
    L"Confirm Uninstall",
    L"Select WACUP Setup Installer (.exe)",
    L"Select WACUP installation folder",
    L"Operation completed successfully.",
    L"Operation finished with warnings/errors — see log above."
};

const UiStrings kStrRu = {
    L"Установщик плагинов WACUP",
    L"Установщик пакета плагинов WACUP (x86 & x64)",
    L"Автономный установщик: проверка SHA-256, ABI и NTFS-защита от перезаписи",
    L"EN",
    L"Установленные редакции WACUP",
    L"WACUP 32-bit (x86):",
    L"WACUP 64-bit (x64):",
    L"Обзор...",
    L"Компоненты",
    L"CUE Sheet плагин (in_cuesheet.dll + tak_deco_lib.dll)",
    L"SQLite NDE мост базы данных (nde.dll — бэкап nde.orig.dll + проверка ABI)",
    L"Загрузчик сторонних x64-плагинов (gen_bigclock2.dll — только x64 + проверка ABI)",
    L"MIDI-синтезатор (in_midisynth.dll — TinySoundFont SF2/gm.dls + WinMM)",
    L"TAK Lossless декодер (in_takdeco.dll + tak_deco_lib.dll)",
    L"WMA Media Foundation декодер (in_mfwma.dll — замена DirectShow in_what.dll)",
    L"Защита от обновлений и совместимость",
    L"Включить NTFS-защиту от перезаписи (Lock + резервное хранилище Vault)",
    L"Отключать старые x86 in_midi.dll / in_tak.dll (-> .off) во избежание конфликтов",
    L"Установить",
    L"Восстановить",
    L"Обновить WACUP...",
    L"Снять Lock",
    L"Удалить",
    L"Закрыть",
    L"Совет: перетащите WACUP_Preview_*.exe в это окно для безопасного обновления.",
    L"Не найдено (папка отсутствует или нет подпапки Plugins)",
    L"WACUP сейчас запущен. Закрыть WACUP автоматически и продолжить?",
    L"WACUP запущен",
    L"Пожалуйста, закройте WACUP вручную и повторите попытку.",
    L"Удалить выбранные плагины (и вернуть штатную nde.dll / старые плагины)?",
    L"Подтверждение удаления",
    L"Выберите установщик WACUP (.exe)",
    L"Выберите папку установки WACUP",
    L"Операция успешно завершена.",
    L"Завершено с предупреждениями или ошибками — см. журнал выше."
};

// ---- In-memory DLGTEMPLATEEX builder (supports Segoe UI 9pt cleanly) ----

class DlgBuilder {
public:
    void Begin(const wchar_t* title, short w, short h, DWORD style) {
        buf_.clear();
        PushU16(1);       // dlgVer
        PushU16(0xFFFF);  // signature (DLGTEMPLATEEX)
        PushU32(0);       // helpID
        PushU32(0);       // exStyle
        PushU32(style | DS_SETFONT | DS_MODALFRAME | WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX);
        count_off_ = buf_.size();
        PushU16(0);       // cDlgItems
        PushS16(0);
        PushS16(0);
        PushS16(w);
        PushS16(h);
        PushU16(0);       // menu
        PushU16(0);       // windowClass
        PushWStr(title);
        PushU16(9);       // pointsize
        PushU16(400);     // weight
        PushU8(0);        // italic
        PushU8(1);        // DEFAULT_CHARSET
        PushWStr(L"Segoe UI");
    }

    void AddAtom(WORD atom, DWORD id, short x, short y, short w, short h,
                 DWORD style, const wchar_t* text, DWORD ex_style = 0) {
        Align4();
        PushU32(0);
        PushU32(ex_style);
        PushU32(style | WS_CHILD | WS_VISIBLE);
        PushS16(x);
        PushS16(y);
        PushS16(w);
        PushS16(h);
        PushU32(id);
        PushU16(0xFFFF);
        PushU16(atom);
        PushWStr(text ? text : L"");
        PushU16(0);
        IncCount();
    }

    void AddClass(const wchar_t* cls, DWORD id, short x, short y, short w, short h,
                  DWORD style, const wchar_t* text, DWORD ex_style = 0) {
        Align4();
        PushU32(0);
        PushU32(ex_style);
        PushU32(style | WS_CHILD | WS_VISIBLE);
        PushS16(x);
        PushS16(y);
        PushS16(w);
        PushS16(h);
        PushU32(id);
        PushWStr(cls);
        PushWStr(text ? text : L"");
        PushU16(0);
        IncCount();
    }

    const DLGTEMPLATE* Data() const {
        return reinterpret_cast<const DLGTEMPLATE*>(buf_.data());
    }

private:
    void Align4() { while (buf_.size() & 3u) buf_.push_back(0); }
    void PushU8(uint8_t v) { buf_.push_back(v); }
    void PushU16(uint16_t v) {
        buf_.push_back(static_cast<uint8_t>(v & 0xFFu));
        buf_.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    }
    void PushS16(int16_t v) { PushU16(static_cast<uint16_t>(v)); }
    void PushU32(uint32_t v) {
        PushU16(static_cast<uint16_t>(v & 0xFFFFu));
        PushU16(static_cast<uint16_t>((v >> 16) & 0xFFFFu));
    }
    void PushWStr(const wchar_t* s) {
        if (!s) { PushU16(0); return; }
        while (*s) PushU16(static_cast<uint16_t>(*s++));
        PushU16(0);
    }
    void IncCount() {
        uint16_t c = static_cast<uint16_t>(buf_[count_off_] | (buf_[count_off_ + 1] << 8));
        ++c;
        buf_[count_off_] = static_cast<uint8_t>(c & 0xFFu);
        buf_[count_off_ + 1] = static_cast<uint8_t>((c >> 8) & 0xFFu);
    }

    std::vector<uint8_t> buf_;
    size_t count_off_ = 0;
};

struct GuiState {
    PayloadBundle* bundle = nullptr;
    SetupOptions opt;
    bool use_ru = false;
    std::wstring autostart_safeupdate_exe;
    HFONT bold_font = nullptr;
    HICON icon_big = nullptr;
    HICON icon_small = nullptr;
    std::atomic<bool> busy{false};
    std::thread worker;

    const UiStrings& S() const { return use_ru ? kStrRu : kStrEn; }
};

std::wstring GetDlgTextW(HWND hdlg, int id) {
    HWND hw = GetDlgItem(hdlg, id);
    if (!hw) return L"";
    int len = GetWindowTextLengthW(hw);
    if (len <= 0) return L"";
    std::wstring s(static_cast<size_t>(len), L'\0');
    GetWindowTextW(hw, &s[0], len + 1);
    return s;
}

void AppendLogEdit(HWND hdlg, const std::wstring& line) {
    HWND he = GetDlgItem(hdlg, IDC_EDT_LOG);
    if (!he) return;
    int len = GetWindowTextLengthW(he);
    std::wstring add = (len > 0 ? L"\r\n" : L"") + line;
    SendMessageW(he, EM_SETSEL, len, len);
    SendMessageW(he, EM_REPLACESEL, FALSE, reinterpret_cast<LPARAM>(add.c_str()));
    SendMessageW(he, EM_SCROLLCARET, 0, 0);
}

void SetControlsEnabled(HWND hdlg, bool enabled) {
    static const int kIds[] = {
        IDC_BTN_LANG, IDC_CHK_X86, IDC_EDT_X86, IDC_BTN_BROWSE86,
        IDC_CHK_X64, IDC_EDT_X64, IDC_BTN_BROWSE64,
        IDC_CHK_CUE, IDC_CHK_NDE, IDC_CHK_LOADER, IDC_CHK_MIDI, IDC_CHK_TAK, IDC_CHK_WMA,
        IDC_CHK_LOCK, IDC_CHK_LEGACY,
        IDC_BTN_INSTALL, IDC_BTN_RESTORE, IDC_BTN_SAFEUPD, IDC_BTN_UNLOCK, IDC_BTN_UNINSTALL, IDCANCEL
    };
    for (int id : kIds) {
        EnableWindow(GetDlgItem(hdlg, id), enabled);
    }
}

std::wstring FormatStatusSummary(const ArchStatusSummary& st, bool ru, bool is_x64) {
    if (!st.found) return ru ? kStrRu.not_found : kStrEn.not_found;
    wchar_t buf[256];
    std::wstring ver = st.version.empty() ? L"?" : (L"v" + st.version);
    if (ru) {
        _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%ls — установлено: %d, Lock: %d%ls%ls%ls",
                     ver.c_str(), st.installed_count, st.locked_count,
                     st.stock_overwritten_count > 0 ? L", ПЕРЕЗАПИСАНО ОБНОВЛЕНИЕМ!" : L"",
                     st.outdated_count > 0 ? L", есть обновления" : L"",
                     is_x64 ? (st.abi_ok ? L", ABI OK" : L", ABI ОШИБКА!") : L"");
    } else {
        _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%ls — installed: %d, locked: %d%ls%ls%ls",
                     ver.c_str(), st.installed_count, st.locked_count,
                     st.stock_overwritten_count > 0 ? L", OVERWRITTEN BY UPDATE!" : L"",
                     st.outdated_count > 0 ? L", update available" : L"",
                     is_x64 ? (st.abi_ok ? L", ABI OK" : L", ABI FAILED!") : L"");
    }
    return buf;
}

void RefreshStatuses(HWND hdlg, GuiState* gs) {
    gs->opt.dir_x86 = GetDlgTextW(hdlg, IDC_EDT_X86);
    gs->opt.dir_x64 = GetDlgTextW(hdlg, IDC_EDT_X64);
    ArchStatusSummary s86 = InspectArchStatus(*gs->bundle, TargetArch::X86, gs->opt.dir_x86);
    ArchStatusSummary s64 = InspectArchStatus(*gs->bundle, TargetArch::X64, gs->opt.dir_x64);
    SetDlgItemTextW(hdlg, IDC_LBL_STAT86, FormatStatusSummary(s86, gs->use_ru, false).c_str());
    SetDlgItemTextW(hdlg, IDC_LBL_STAT64, FormatStatusSummary(s64, gs->use_ru, true).c_str());
}

void ApplyLanguage(HWND hdlg, GuiState* gs) {
    const UiStrings& s = gs->S();
    SetWindowTextW(hdlg, s.win_title);
    SetDlgItemTextW(hdlg, IDC_LBL_TITLE, s.header_title);
    SetDlgItemTextW(hdlg, IDC_LBL_SUBTITLE, s.header_sub);
    SetDlgItemTextW(hdlg, IDC_BTN_LANG, s.lang_btn);
    SetDlgItemTextW(hdlg, IDC_GRP_TARGETS, s.grp_targets);
    SetDlgItemTextW(hdlg, IDC_CHK_X86, s.chk_x86);
    SetDlgItemTextW(hdlg, IDC_CHK_X64, s.chk_x64);
    SetDlgItemTextW(hdlg, IDC_BTN_BROWSE86, s.btn_browse);
    SetDlgItemTextW(hdlg, IDC_BTN_BROWSE64, s.btn_browse);
    SetDlgItemTextW(hdlg, IDC_GRP_COMPS, s.grp_comps);
    SetDlgItemTextW(hdlg, IDC_CHK_CUE, s.chk_cue);
    SetDlgItemTextW(hdlg, IDC_CHK_NDE, s.chk_nde);
    SetDlgItemTextW(hdlg, IDC_CHK_LOADER, s.chk_loader);
    SetDlgItemTextW(hdlg, IDC_CHK_MIDI, s.chk_midi);
    SetDlgItemTextW(hdlg, IDC_CHK_TAK, s.chk_tak);
    SetDlgItemTextW(hdlg, IDC_CHK_WMA, s.chk_wma);
    SetDlgItemTextW(hdlg, IDC_GRP_OPTS, s.grp_opts);
    SetDlgItemTextW(hdlg, IDC_CHK_LOCK, s.chk_lock);
    SetDlgItemTextW(hdlg, IDC_CHK_LEGACY, s.chk_legacy);
    SetDlgItemTextW(hdlg, IDC_BTN_INSTALL, s.btn_install);
    SetDlgItemTextW(hdlg, IDC_BTN_RESTORE, s.btn_restore);
    SetDlgItemTextW(hdlg, IDC_BTN_SAFEUPD, s.btn_safeupd);
    SetDlgItemTextW(hdlg, IDC_BTN_UNLOCK, s.btn_unlock);
    SetDlgItemTextW(hdlg, IDC_BTN_UNINSTALL, s.btn_uninstall);
    SetDlgItemTextW(hdlg, IDCANCEL, s.btn_close);
    SetDlgItemTextW(hdlg, IDC_LBL_FOOTER, s.footer_hint);
    RefreshStatuses(hdlg, gs);
}

void ReadOptionsFromUi(HWND hdlg, SetupOptions& opt) {
    opt.target_x86 = (IsDlgButtonChecked(hdlg, IDC_CHK_X86) == BST_CHECKED);
    opt.target_x64 = (IsDlgButtonChecked(hdlg, IDC_CHK_X64) == BST_CHECKED);
    opt.dir_x86 = GetDlgTextW(hdlg, IDC_EDT_X86);
    opt.dir_x64 = GetDlgTextW(hdlg, IDC_EDT_X64);
    opt.comp_cue = (IsDlgButtonChecked(hdlg, IDC_CHK_CUE) == BST_CHECKED);
    opt.comp_nde = (IsDlgButtonChecked(hdlg, IDC_CHK_NDE) == BST_CHECKED);
    opt.comp_loader = (IsDlgButtonChecked(hdlg, IDC_CHK_LOADER) == BST_CHECKED);
    opt.comp_midi = (IsDlgButtonChecked(hdlg, IDC_CHK_MIDI) == BST_CHECKED);
    opt.comp_tak = (IsDlgButtonChecked(hdlg, IDC_CHK_TAK) == BST_CHECKED);
    opt.comp_wma = (IsDlgButtonChecked(hdlg, IDC_CHK_WMA) == BST_CHECKED);
    opt.lock_after = (IsDlgButtonChecked(hdlg, IDC_CHK_LOCK) == BST_CHECKED);
    opt.disable_legacy_x86 = (IsDlgButtonChecked(hdlg, IDC_CHK_LEGACY) == BST_CHECKED);
}

bool PickFolderDialog(HWND owner, const wchar_t* title, std::wstring& in_out_dir) {
    bool ok = false;
    HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
    bool did_com = SUCCEEDED(hr);

    IFileOpenDialog* dlg = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&dlg))) && dlg) {
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
        if (title) dlg->SetTitle(title);
        if (!in_out_dir.empty() && DirExistsW(in_out_dir)) {
            IShellItem* init_item = nullptr;
            if (SUCCEEDED(SHCreateItemFromParsingName(in_out_dir.c_str(), nullptr,
                                                      IID_PPV_ARGS(&init_item))) && init_item) {
                dlg->SetFolder(init_item);
                init_item->Release();
            }
        }
        if (SUCCEEDED(dlg->Show(owner))) {
            IShellItem* res = nullptr;
            if (SUCCEEDED(dlg->GetResult(&res)) && res) {
                PWSTR path = nullptr;
                if (SUCCEEDED(res->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path) {
                    in_out_dir = path;
                    CoTaskMemFree(path);
                    ok = true;
                }
                res->Release();
            }
        }
        dlg->Release();
    }
    if (did_com) CoUninitialize();
    return ok;
}

bool PickExeDialog(HWND owner, const wchar_t* title, std::wstring& out_path) {
    wchar_t buf[MAX_PATH * 2] = {};
    OPENFILENAMEW ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = owner;
    ofn.lpstrTitle = title;
    ofn.lpstrFilter = L"WACUP Installer (*.exe)\0*.exe\0All Files (*.*)\0*.*\0";
    ofn.lpstrFile = buf;
    ofn.nMaxFile = _countof(buf);
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (GetOpenFileNameW(&ofn)) {
        out_path = buf;
        return true;
    }
    return false;
}

bool EnsureWacupClosedInteractive(HWND hdlg, GuiState* gs) {
    if (FindRunningWacupPids().empty()) return true;
    int ans = MessageBoxW(hdlg, gs->S().running_prompt, gs->S().running_title,
                          MB_YESNO | MB_ICONWARNING);
    if (ans != IDYES) return false;
    if (!CloseRunningWacupGracefully(5000)) {
        MessageBoxW(hdlg, gs->S().still_running, gs->S().running_title, MB_OK | MB_ICONERROR);
        return false;
    }
    return true;
}

void LaunchWorker(HWND hdlg, GuiState* gs, std::function<bool(const LogCallback&, const ProgressCallback&)> task) {
    if (gs->busy.exchange(true)) return;
    if (gs->worker.joinable()) gs->worker.join();
    SetControlsEnabled(hdlg, false);
    SendDlgItemMessageW(hdlg, IDC_PROGRESS, PBM_SETPOS, 0, 0);
    SetDlgItemTextW(hdlg, IDC_EDT_LOG, L"");

    gs->worker = std::thread([hdlg, gs, task = std::move(task)]() {
        auto log_fn = [hdlg](const std::wstring& msg) {
            auto* copy = new std::wstring(msg);
            PostMessageW(hdlg, WM_APP_LOG, 0, reinterpret_cast<LPARAM>(copy));
        };
        auto prog_fn = [hdlg](int pct) {
            PostMessageW(hdlg, WM_APP_PROGRESS, static_cast<WPARAM>(pct), 0);
        };
        bool ok = task(log_fn, prog_fn);
        PostMessageW(hdlg, WM_APP_PROGRESS, 100, 0);
        PostMessageW(hdlg, WM_APP_DONE, ok ? 1 : 0, 0);
    });
}

INT_PTR CALLBACK SetupDlgProc(HWND hdlg, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* gs = reinterpret_cast<GuiState*>(GetWindowLongPtrW(hdlg, GWLP_USERDATA));

    switch (msg) {
        case WM_INITDIALOG: {
            gs = reinterpret_cast<GuiState*>(lParam);
            SetWindowLongPtrW(hdlg, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(gs));

            // Set window icons
            HINSTANCE hi = GetModuleHandleW(nullptr);
            gs->icon_big = static_cast<HICON>(LoadImageW(hi, MAKEINTRESOURCEW(IDI_SETUP_ICON),
                                                         IMAGE_ICON, 32, 32, LR_DEFAULTCOLOR));
            gs->icon_small = static_cast<HICON>(LoadImageW(hi, MAKEINTRESOURCEW(IDI_SETUP_ICON),
                                                           IMAGE_ICON, 16, 16, LR_DEFAULTCOLOR));
            if (gs->icon_big) SendMessageW(hdlg, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(gs->icon_big));
            if (gs->icon_small) SendMessageW(hdlg, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(gs->icon_small));

            // Create bold header font matching dialog font
            HFONT base_font = reinterpret_cast<HFONT>(SendMessageW(hdlg, WM_GETFONT, 0, 0));
            if (base_font) {
                LOGFONTW lf = {};
                if (GetObjectW(base_font, sizeof(lf), &lf) > 0) {
                    lf.lfWeight = FW_SEMIBOLD;
                    lf.lfHeight = static_cast<LONG>(lf.lfHeight * 1.25);
                    gs->bold_font = CreateFontIndirectW(&lf);
                    if (gs->bold_font) {
                        SendDlgItemMessageW(hdlg, IDC_LBL_TITLE, WM_SETFONT,
                                            reinterpret_cast<WPARAM>(gs->bold_font), TRUE);
                    }
                }
            }

            SetDlgItemTextW(hdlg, IDC_EDT_X86, gs->opt.dir_x86.c_str());
            SetDlgItemTextW(hdlg, IDC_EDT_X64, gs->opt.dir_x64.c_str());

            bool found86 = DirExistsW(JoinPathW(gs->opt.dir_x86, L"Plugins"));
            bool found64 = DirExistsW(JoinPathW(gs->opt.dir_x64, L"Plugins"));
            CheckDlgButton(hdlg, IDC_CHK_X86, (gs->opt.target_x86 && found86) ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_X64, (gs->opt.target_x64 && found64) ? BST_CHECKED : BST_UNCHECKED);

            CheckDlgButton(hdlg, IDC_CHK_CUE, gs->opt.comp_cue ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_NDE, gs->opt.comp_nde ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_LOADER, gs->opt.comp_loader ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_MIDI, gs->opt.comp_midi ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_TAK, gs->opt.comp_tak ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_WMA, gs->opt.comp_wma ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_LOCK, gs->opt.lock_after ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_LEGACY, gs->opt.disable_legacy_x86 ? BST_CHECKED : BST_UNCHECKED);

            SendDlgItemMessageW(hdlg, IDC_PROGRESS, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
            DragAcceptFiles(hdlg, TRUE);

            ApplyLanguage(hdlg, gs);
            AppendLogEdit(hdlg, gs->use_ru
                ? L"Готово. Встроено " + std::to_wstring(gs->bundle->entries.size()) + L" модулей (x86/x64)."
                : L"Ready. Embedded " + std::to_wstring(gs->bundle->entries.size()) + L" binaries (x86/x64).");

            if (!gs->autostart_safeupdate_exe.empty()) {
                PostMessageW(hdlg, WM_APP_AUTOSTART, 0, 0);
            }
            return TRUE;
        }

        case WM_APP_AUTOSTART: {
            if (!gs || gs->autostart_safeupdate_exe.empty()) return TRUE;
            std::wstring exe = gs->autostart_safeupdate_exe;
            gs->autostart_safeupdate_exe.clear();
            if (!EnsureWacupClosedInteractive(hdlg, gs)) return TRUE;
            ReadOptionsFromUi(hdlg, gs->opt);
            SetupOptions opt_copy = gs->opt;
            PayloadBundle* b = gs->bundle;
            LaunchWorker(hdlg, gs, [b, opt_copy, exe](const LogCallback& log, const ProgressCallback& prog) {
                return RunSafeWacupUpdate(*b, opt_copy, exe, log, prog);
            });
            return TRUE;
        }

        case WM_DROPFILES: {
            if (!gs || gs->busy.load()) {
                DragFinish(reinterpret_cast<HDROP>(wParam));
                return TRUE;
            }
            HDROP hdrop = reinterpret_cast<HDROP>(wParam);
            wchar_t path[MAX_PATH * 2] = {};
            if (DragQueryFileW(hdrop, 0, path, _countof(path)) > 0) {
                std::wstring dropped(path);
                if (x64loader::EndsWithInsensitiveW(dropped, L".exe")) {
                    if (EnsureWacupClosedInteractive(hdlg, gs)) {
                        ReadOptionsFromUi(hdlg, gs->opt);
                        SetupOptions opt_copy = gs->opt;
                        PayloadBundle* b = gs->bundle;
                        LaunchWorker(hdlg, gs, [b, opt_copy, dropped](const LogCallback& log, const ProgressCallback& prog) {
                            return RunSafeWacupUpdate(*b, opt_copy, dropped, log, prog);
                        });
                    }
                }
            }
            DragFinish(hdrop);
            return TRUE;
        }

        case WM_APP_LOG: {
            auto* s = reinterpret_cast<std::wstring*>(lParam);
            if (s) {
                AppendLogEdit(hdlg, *s);
                delete s;
            }
            return TRUE;
        }

        case WM_APP_PROGRESS: {
            SendDlgItemMessageW(hdlg, IDC_PROGRESS, PBM_SETPOS, wParam, 0);
            return TRUE;
        }

        case WM_APP_DONE: {
            if (gs) {
                if (gs->worker.joinable()) gs->worker.join();
                gs->busy.store(false);
                SetControlsEnabled(hdlg, true);
                RefreshStatuses(hdlg, gs);
                AppendLogEdit(hdlg, wParam ? gs->S().done_ok : gs->S().done_err);
            }
            return TRUE;
        }

        case WM_COMMAND: {
            if (!gs) break;
            int id = LOWORD(wParam);
            int code = HIWORD(wParam);

            if ((id == IDC_EDT_X86 || id == IDC_EDT_X64) && code == EN_KILLFOCUS) {
                RefreshStatuses(hdlg, gs);
                return TRUE;
            }
            if (code != BN_CLICKED) break;

            if (id == IDC_BTN_LANG) {
                gs->use_ru = !gs->use_ru;
                ApplyLanguage(hdlg, gs);
                return TRUE;
            }
            if (id == IDC_BTN_BROWSE86) {
                std::wstring dir = GetDlgTextW(hdlg, IDC_EDT_X86);
                if (PickFolderDialog(hdlg, gs->S().pick_folder_title, dir)) {
                    SetDlgItemTextW(hdlg, IDC_EDT_X86, dir.c_str());
                    if (DirExistsW(JoinPathW(dir, L"Plugins"))) {
                        CheckDlgButton(hdlg, IDC_CHK_X86, BST_CHECKED);
                    }
                    RefreshStatuses(hdlg, gs);
                }
                return TRUE;
            }
            if (id == IDC_BTN_BROWSE64) {
                std::wstring dir = GetDlgTextW(hdlg, IDC_EDT_X64);
                if (PickFolderDialog(hdlg, gs->S().pick_folder_title, dir)) {
                    SetDlgItemTextW(hdlg, IDC_EDT_X64, dir.c_str());
                    if (DirExistsW(JoinPathW(dir, L"Plugins"))) {
                        CheckDlgButton(hdlg, IDC_CHK_X64, BST_CHECKED);
                    }
                    RefreshStatuses(hdlg, gs);
                }
                return TRUE;
            }
            if (id == IDC_BTN_INSTALL) {
                if (!EnsureWacupClosedInteractive(hdlg, gs)) return TRUE;
                ReadOptionsFromUi(hdlg, gs->opt);
                SetupOptions opt_copy = gs->opt;
                PayloadBundle* b = gs->bundle;
                LaunchWorker(hdlg, gs, [b, opt_copy](const LogCallback& log, const ProgressCallback& prog) {
                    return RunInstall(*b, opt_copy, log, prog);
                });
                return TRUE;
            }
            if (id == IDC_BTN_RESTORE) {
                if (!EnsureWacupClosedInteractive(hdlg, gs)) return TRUE;
                ReadOptionsFromUi(hdlg, gs->opt);
                SetupOptions opt_copy = gs->opt;
                PayloadBundle* b = gs->bundle;
                LaunchWorker(hdlg, gs, [b, opt_copy](const LogCallback& log, const ProgressCallback& prog) {
                    return RunRestoreAfterUpdate(*b, opt_copy, log, prog);
                });
                return TRUE;
            }
            if (id == IDC_BTN_SAFEUPD) {
                std::wstring exe;
                if (!PickExeDialog(hdlg, gs->S().pick_installer_title, exe)) return TRUE;
                if (!EnsureWacupClosedInteractive(hdlg, gs)) return TRUE;
                ReadOptionsFromUi(hdlg, gs->opt);
                SetupOptions opt_copy = gs->opt;
                PayloadBundle* b = gs->bundle;
                LaunchWorker(hdlg, gs, [b, opt_copy, exe](const LogCallback& log, const ProgressCallback& prog) {
                    return RunSafeWacupUpdate(*b, opt_copy, exe, log, prog);
                });
                return TRUE;
            }
            if (id == IDC_BTN_UNLOCK) {
                ReadOptionsFromUi(hdlg, gs->opt);
                SetupOptions opt_copy = gs->opt;
                PayloadBundle* b = gs->bundle;
                LaunchWorker(hdlg, gs, [b, opt_copy](const LogCallback& log, const ProgressCallback& prog) {
                    return RunLockOrUnlockAll(*b, opt_copy, false, log, prog);
                });
                return TRUE;
            }
            if (id == IDC_BTN_UNINSTALL) {
                if (MessageBoxW(hdlg, gs->S().uninstall_confirm, gs->S().uninstall_title,
                                MB_YESNO | MB_ICONQUESTION) != IDYES) {
                    return TRUE;
                }
                if (!EnsureWacupClosedInteractive(hdlg, gs)) return TRUE;
                ReadOptionsFromUi(hdlg, gs->opt);
                SetupOptions opt_copy = gs->opt;
                PayloadBundle* b = gs->bundle;
                LaunchWorker(hdlg, gs, [b, opt_copy](const LogCallback& log, const ProgressCallback& prog) {
                    return RunUninstall(*b, opt_copy, log, prog);
                });
                return TRUE;
            }
            if (id == IDCANCEL) {
                if (gs->busy.load()) return TRUE;
                EndDialog(hdlg, 0);
                return TRUE;
            }
            break;
        }

        case WM_DESTROY: {
            if (gs) {
                if (gs->worker.joinable()) gs->worker.join();
                if (gs->bold_font) DeleteObject(gs->bold_font);
                if (gs->icon_big) DestroyIcon(gs->icon_big);
                if (gs->icon_small) DestroyIcon(gs->icon_small);
            }
            break;
        }
    }
    return FALSE;
}

int RunGui(PayloadBundle& bundle, SetupOptions opt, bool use_ru, const std::wstring& autostart_exe) {
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);

    DlgBuilder db;
    db.Begin(use_ru ? kStrRu.win_title : kStrEn.win_title, 416, 384, DS_CENTER);

    // Header
    db.AddAtom(0x0082, IDC_LBL_TITLE, 10, 6, 348, 14, SS_LEFT | SS_NOPREFIX, L"");
    db.AddAtom(0x0082, IDC_LBL_SUBTITLE, 10, 20, 348, 10, SS_LEFT | SS_NOPREFIX, L"");
    db.AddAtom(0x0080, IDC_BTN_LANG, 368, 8, 40, 16, BS_PUSHBUTTON | WS_TABSTOP, L"EN");

    // Target WACUP Installations
    db.AddAtom(0x0080, IDC_GRP_TARGETS, 8, 34, 400, 70, BS_GROUPBOX, L"");
    db.AddAtom(0x0080, IDC_CHK_X86, 16, 47, 98, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0081, IDC_EDT_X86, 116, 45, 228, 14, ES_AUTOHSCROLL | WS_TABSTOP, L"", WS_EX_CLIENTEDGE);
    db.AddAtom(0x0080, IDC_BTN_BROWSE86, 348, 44, 52, 15, BS_PUSHBUTTON | WS_TABSTOP, L"");
    db.AddAtom(0x0082, IDC_LBL_STAT86, 26, 61, 374, 10, SS_LEFT | SS_NOPREFIX | SS_PATHELLIPSIS, L"");

    db.AddAtom(0x0080, IDC_CHK_X64, 16, 75, 98, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0081, IDC_EDT_X64, 116, 73, 228, 14, ES_AUTOHSCROLL | WS_TABSTOP, L"", WS_EX_CLIENTEDGE);
    db.AddAtom(0x0080, IDC_BTN_BROWSE64, 348, 72, 52, 15, BS_PUSHBUTTON | WS_TABSTOP, L"");
    db.AddAtom(0x0082, IDC_LBL_STAT64, 26, 89, 374, 10, SS_LEFT | SS_NOPREFIX | SS_PATHELLIPSIS, L"");

    // Components
    db.AddAtom(0x0080, IDC_GRP_COMPS, 8, 108, 400, 96, BS_GROUPBOX, L"");
    db.AddAtom(0x0080, IDC_CHK_CUE, 16, 120, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_CHK_NDE, 16, 133, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_CHK_LOADER, 16, 146, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_CHK_MIDI, 16, 159, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_CHK_TAK, 16, 172, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_CHK_WMA, 16, 185, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");

    // Options
    db.AddAtom(0x0080, IDC_GRP_OPTS, 8, 208, 400, 40, BS_GROUPBOX, L"");
    db.AddAtom(0x0080, IDC_CHK_LOCK, 16, 220, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_CHK_LEGACY, 16, 233, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");

    // Action Buttons (total width 400: 84+4+74+4+96+4+68+4+62 = 400)
    db.AddAtom(0x0080, IDC_BTN_INSTALL,   8,   253, 84, 17, BS_DEFPUSHBUTTON | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_BTN_RESTORE,   96,  253, 74, 17, BS_PUSHBUTTON | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_BTN_SAFEUPD,   174, 253, 96, 17, BS_PUSHBUTTON | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_BTN_UNLOCK,    274, 253, 68, 17, BS_PUSHBUTTON | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_BTN_UNINSTALL, 346, 253, 62, 17, BS_PUSHBUTTON | WS_TABSTOP, L"");

    // Progress & Log
    db.AddClass(PROGRESS_CLASSW, IDC_PROGRESS, 8, 275, 400, 9, PBS_SMOOTH, L"");
    db.AddAtom(0x0081, IDC_EDT_LOG, 8, 288, 400, 70,
               ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_TABSTOP, L"", WS_EX_CLIENTEDGE);

    // Footer
    db.AddAtom(0x0082, IDC_LBL_FOOTER, 8, 365, 342, 11, SS_LEFT | SS_NOPREFIX, L"");
    db.AddAtom(0x0080, IDCANCEL, 354, 362, 54, 16, BS_PUSHBUTTON | WS_TABSTOP, L"");

    GuiState gs;
    gs.bundle = &bundle;
    gs.opt = std::move(opt);
    gs.use_ru = use_ru;
    gs.autostart_safeupdate_exe = autostart_exe;

    DialogBoxIndirectParamW(GetModuleHandleW(nullptr), db.Data(), nullptr,
                            SetupDlgProc, reinterpret_cast<LPARAM>(&gs));
    return 0;
}

// ---- Console output helper for CLI mode ----

void WriteStdoutLine(const std::wstring& line) {
    HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!h || h == INVALID_HANDLE_VALUE) return;
    DWORD mode = 0;
    std::wstring full = line + L"\r\n";
    if (GetConsoleMode(h, &mode)) {
        DWORD wr = 0;
        WriteConsoleW(h, full.c_str(), static_cast<DWORD>(full.size()), &wr, nullptr);
    } else {
        int u8len = WideCharToMultiByte(CP_UTF8, 0, full.c_str(), static_cast<int>(full.size()),
                                        nullptr, 0, nullptr, nullptr);
        if (u8len > 0) {
            std::string u8(static_cast<size_t>(u8len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, full.c_str(), static_cast<int>(full.size()),
                                &u8[0], u8len, nullptr, nullptr);
            DWORD wr = 0;
            WriteFile(h, u8.data(), static_cast<DWORD>(u8.size()), &wr, nullptr);
        }
    }
}

void PrintCliStatus(const PayloadBundle& bundle, const SetupOptions& opt) {
    struct T { TargetArch arch; const wchar_t* tag; std::wstring dir; bool enabled; };
    T list[2] = {
        {TargetArch::X86, L"x86", opt.dir_x86, opt.target_x86},
        {TargetArch::X64, L"x64", opt.dir_x64, opt.target_x64},
    };
    for (const auto& t : list) {
        if (!t.enabled) continue;
        ArchStatusSummary s = InspectArchStatus(bundle, t.arch, t.dir);
        WriteStdoutLine(std::wstring(L"=== WACUP [") + t.tag + L"] (" + t.dir + L") ===");
        if (!s.found) {
            WriteStdoutLine(L"  Not found");
            continue;
        }
        WriteStdoutLine(L"  Core Winamp.dll : v" + (s.version.empty() ? L"?" : s.version));
        for (const auto& e : bundle.entries) {
            if (e.arch != t.arch) continue;
            std::wstring dst = JoinPathW(t.dir, e.rel_dst);
            if (!FileExistsW(dst)) {
                WriteStdoutLine(L"  " + e.rel_dst + L" : MISSING");
                continue;
            }
            std::wstring lck = TestFileLocked(dst) ? L"[LOCKED  ] " : L"[UNLOCKED] ";
            std::wstring state = L"OK";
            if (e.comp == ComponentId::SqliteNde && !IsOurSqliteNde(dst)) {
                state = L"OVERWRITTEN BY STOCK WACUP!";
            } else if (e.comp == ComponentId::X64Loader && !IsOurX64Loader(dst)) {
                state = L"OVERWRITTEN BY STOCK WACUP!";
            } else {
                std::wstring h = ComputeSha256FileHex(dst);
                if (_wcsicmp(h.c_str(), e.sha256_hex.c_str()) != 0) state = L"OUTDATED";
            }
            WriteStdoutLine(L"  " + e.rel_dst + L" : " + lck + state);
        }
        if (t.arch == TargetArch::X64) {
            WriteStdoutLine(std::wstring(L"  x64 Winamp.dll ABI : ") + (s.abi_ok ? L"OK (" : L"FAILED (") + s.abi_detail + L")");
        }
    }
}

void ApplyComponentFilter(SetupOptions& opt, const std::wstring& csv) {
    std::wstring low = x64loader::ToLowerAsciiW(csv);
    if (low == L"all") return;
    opt.comp_cue = opt.comp_nde = opt.comp_loader = opt.comp_midi = opt.comp_tak = opt.comp_wma = false;
    size_t pos = 0;
    while (pos < low.size()) {
        size_t comma = low.find(L',', pos);
        std::wstring tok = (comma == std::wstring::npos) ? low.substr(pos) : low.substr(pos, comma - pos);
        if (tok == L"cue" || tok == L"cuesheet") opt.comp_cue = true;
        else if (tok == L"nde" || tok == L"sqlite") opt.comp_nde = true;
        else if (tok == L"loader" || tok == L"x64loader") opt.comp_loader = true;
        else if (tok == L"midi") opt.comp_midi = true;
        else if (tok == L"tak") opt.comp_tak = true;
        else if (tok == L"wma") opt.comp_wma = true;
        if (comma == std::wstring::npos) break;
        pos = comma + 1;
    }
}

}  // namespace
}  // namespace wacup_setup

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, LPWSTR lpCmdLine, int) {
    using namespace wacup_setup;

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    enum class Action { Gui, Install, Uninstall, Restore, Lock, Unlock, Status, SafeUpdate };
    Action action = Action::Gui;
    bool no_elevate = false;
    bool silent = false;
    bool lang_set = false;
    bool use_ru = (PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN);
    std::wstring safeupdate_exe;

    SetupOptions opt;
    opt.dir_x86 = DetectWacupDir(TargetArch::X86);
    opt.dir_x64 = DetectWacupDir(TargetArch::X64);
    opt.vault_root = GetDefaultVaultRoot();

    for (int i = 1; i < argc; ++i) {
        std::wstring arg = argv[i];
        std::wstring low = x64loader::ToLowerAsciiW(arg);
        if (low == L"--install" || low == L"-install") action = Action::Install;
        else if (low == L"--uninstall" || low == L"-uninstall") action = Action::Uninstall;
        else if (low == L"--restore" || low == L"-restore") action = Action::Restore;
        else if (low == L"--lock" || low == L"-lock") action = Action::Lock;
        else if (low == L"--unlock" || low == L"-unlock") action = Action::Unlock;
        else if (low == L"--status" || low == L"-status") action = Action::Status;
        else if ((low == L"--safe-update" || low == L"-safeupdate") && i + 1 < argc) {
            action = Action::SafeUpdate;
            safeupdate_exe = argv[++i];
        } else if (low == L"--arch" && i + 1 < argc) {
            std::wstring a = x64loader::ToLowerAsciiW(argv[++i]);
            if (a == L"x86") { opt.target_x86 = true; opt.target_x64 = false; }
            else if (a == L"x64") { opt.target_x86 = false; opt.target_x64 = true; }
            else { opt.target_x86 = true; opt.target_x64 = true; }
        } else if (low == L"--components" && i + 1 < argc) {
            ApplyComponentFilter(opt, argv[++i]);
        } else if (low == L"--x86-dir" && i + 1 < argc) {
            opt.dir_x86 = argv[++i];
        } else if (low == L"--x64-dir" && i + 1 < argc) {
            opt.dir_x64 = argv[++i];
        } else if (low == L"--vault" && i + 1 < argc) {
            opt.vault_root = argv[++i];
        } else if (low == L"--no-lock") {
            opt.lock_after = false;
        } else if (low == L"--keep-legacy") {
            opt.disable_legacy_x86 = false;
        } else if (low == L"--force") {
            opt.force_abi = true;
        } else if (low == L"--silent" || low == L"/s") {
            silent = true;
        } else if (low == L"--no-elevate") {
            no_elevate = true;
        } else if (low == L"--lang" && i + 1 < argc) {
            std::wstring l = x64loader::ToLowerAsciiW(argv[++i]);
            lang_set = true;
            use_ru = (l == L"ru");
        } else if (x64loader::EndsWithInsensitiveW(arg, L".exe") && FileExistsW(arg)) {
            // Drag-and-drop WACUP installer onto WACUP_Plugins_Setup.exe
            safeupdate_exe = arg;
            if (silent) action = Action::SafeUpdate;
        }
    }
    (void)lang_set;
    if (argv) LocalFree(argv);

    // Self-elevate via UAC unless --no-elevate or read-only --status
    if (!no_elevate && action != Action::Status && !IsProcessElevated()) {
        wchar_t self_path[MAX_PATH * 2] = {};
        if (GetModuleFileNameW(hinst, self_path, _countof(self_path)) > 0) {
            HINSTANCE res = ShellExecuteW(nullptr, L"runas", self_path,
                                          (lpCmdLine && lpCmdLine[0]) ? lpCmdLine : nullptr,
                                          nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<INT_PTR>(res) > 32) {
                return 0;
            }
            return 1;
        }
    }

    PayloadBundle bundle;
    if (!bundle.LoadFromResource(hinst)) {
        if (action == Action::Gui) {
            MessageBoxW(nullptr, L"Embedded plugin bundle is missing or corrupted.",
                        L"WACUP Plugins Pack Installer", MB_OK | MB_ICONERROR);
        }
        return 2;
    }

    if (action == Action::Gui) {
        return RunGui(bundle, opt, use_ru, safeupdate_exe);
    }

    // CLI mode: attach parent console if stdout is not redirected
    HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!hOut || hOut == INVALID_HANDLE_VALUE) {
        AttachConsole(ATTACH_PARENT_PROCESS);
    }

    auto cli_log = [&](const std::wstring& msg) {
        if (!silent) WriteStdoutLine(msg);
    };

    bool ok = false;
    switch (action) {
        case Action::Status:
            PrintCliStatus(bundle, opt);
            ok = true;
            break;
        case Action::Install:
            ok = RunInstall(bundle, opt, cli_log, nullptr);
            break;
        case Action::Uninstall:
            ok = RunUninstall(bundle, opt, cli_log, nullptr);
            break;
        case Action::Restore:
            ok = RunRestoreAfterUpdate(bundle, opt, cli_log, nullptr);
            break;
        case Action::Lock:
            ok = RunLockOrUnlockAll(bundle, opt, true, cli_log, nullptr);
            break;
        case Action::Unlock:
            ok = RunLockOrUnlockAll(bundle, opt, false, cli_log, nullptr);
            break;
        case Action::SafeUpdate:
            ok = RunSafeWacupUpdate(bundle, opt, safeupdate_exe, cli_log, nullptr);
            break;
        case Action::Gui:
            break;
    }
    return ok ? 0 : 1;
}
