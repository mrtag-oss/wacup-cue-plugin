#include "guard_ops.h"
#include "payload_bundle.h"
#include "self_updater.h"
#include "version.h"

#include <windows.h>
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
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
constexpr int IDC_CHK_WACUPFIX  = 1027;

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
constexpr int IDC_BTN_UPDATE    = 1053;

constexpr UINT WM_APP_LOG               = WM_APP + 10;
constexpr UINT WM_APP_PROGRESS          = WM_APP + 11;
constexpr UINT WM_APP_DONE              = WM_APP + 12;
constexpr UINT WM_APP_AUTOSTART         = WM_APP + 13;
constexpr UINT WM_APP_UPDATE_INFO       = WM_APP + 14;
constexpr UINT WM_APP_MANUAL_CHECK_DONE = WM_APP + 15;
constexpr UINT WM_APP_SELF_UPDATED      = WM_APP + 16;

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
    const wchar_t* chk_wacupfix;
    const wchar_t* grp_opts;
    const wchar_t* chk_lock;
    const wchar_t* chk_legacy;
    const wchar_t* btn_install;
    const wchar_t* btn_restore;
    const wchar_t* btn_safeupd;
    const wchar_t* btn_unlock;
    const wchar_t* btn_uninstall;
    const wchar_t* btn_update;
    const wchar_t* btn_update_avail_prefix;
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
    const wchar_t* upd_title;
    const wchar_t* upd_up_to_date;
    const wchar_t* upd_prompt_fmt;
    const wchar_t* upd_err_prefix;
    const wchar_t* upd_found_log_fmt;
    const wchar_t* upd_checking_log;
};

const UiStrings kStrEn = {
    L"WACUP Plugins Pack Installer " SETUP_VER_TAG_W,
    L"WACUP Plugins Pack Installer " SETUP_VER_TAG_W L" (x86 & x64)",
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
    L"WACUP Bug Fixes Plug-in (gen_wacupfix.dll — ML tree freeze, titles, auto-add)",
    L"Protection && Compatibility Options",
    L"Enable NTFS overwrite protection after install (Lock + Golden Vault)",
    L"Disable legacy x86 in_midi.dll / in_tak.dll (-> .off) to avoid conflicts",
    L"Install / Update",
    L"Restore",
    L"Safe Update...",
    L"Unlock All",
    L"Uninstall",
    L"Check Updates",
    L"Update -> ",
    L"Close",
    L"Drag & drop WACUP_Preview_*.exe here for Safe Update.",
    L"Not found (folder missing or no Plugins subfolder)",
    L"WACUP is currently running. Close WACUP automatically and continue?",
    L"WACUP is Running",
    L"Please close WACUP manually and try again.",
    L"Uninstall the selected plugins (and restore stock nde.dll / legacy plugins if checked)?",
    L"Confirm Uninstall",
    L"Select WACUP Setup Installer (.exe)",
    L"Select WACUP installation folder",
    L"Operation completed successfully.",
    L"Operation finished with warnings/errors — see log above.",
    L"Installer Update",
    L"You already have the latest version of WACUP Plugins Pack Installer.",
    L"A new version (%ls) is available (current: %ls).\n\nDownload from GitHub Releases, verify SHA-256, replace this installer and restart now?",
    L"Update check failed: ",
    L"Update available: %ls (current: %ls) — click \"Update -> %ls\" to upgrade.",
    L"Checking GitHub Releases for installer updates..."
};

const UiStrings kStrRu = {
    L"Установщик плагинов WACUP " SETUP_VER_TAG_W,
    L"Установщик пакета плагинов WACUP " SETUP_VER_TAG_W L" (x86 & x64)",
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
    L"Исправления багов WACUP (gen_wacupfix.dll — дерево ML, заголовки, автодобавление)",
    L"Защита от обновлений и совместимость",
    L"Включить NTFS-защиту от перезаписи (Lock + резервное хранилище Vault)",
    L"Отключать старые x86 in_midi.dll / in_tak.dll (-> .off) во избежание конфликтов",
    L"Установить",
    L"Восстановить",
    L"Обновить WACUP...",
    L"Снять Lock",
    L"Удалить",
    L"Обновления",
    L"Обновить -> ",
    L"Закрыть",
    L"Перетащите WACUP_Preview_*.exe сюда для обновления.",
    L"Не найдено (папка отсутствует или нет подпапки Plugins)",
    L"WACUP сейчас запущен. Закрыть WACUP автоматически и продолжить?",
    L"WACUP запущен",
    L"Пожалуйста, закройте WACUP вручную и повторите попытку.",
    L"Удалить выбранные плагины (и вернуть штатную nde.dll / старые плагины)?",
    L"Подтверждение удаления",
    L"Выберите установщик WACUP (.exe)",
    L"Выберите папку установки WACUP",
    L"Операция успешно завершена.",
    L"Завершено с предупреждениями или ошибками — см. журнал выше.",
    L"Обновление установщика",
    L"У вас уже установлена последняя версия установщика WACUP Plugins Pack.",
    L"Доступна новая версия (%ls) (текущая: %ls).\n\nСкачать с GitHub Releases, проверить SHA-256, заменить установщик и перезапустить?",
    L"Ошибка проверки обновлений: ",
    L"Доступно обновление: %ls (текущая: %ls) — нажмите \"Обновить -> %ls\" для установки.",
    L"Проверка обновлений установщика на GitHub Releases..."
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

struct ScopedStaCom {
    bool did_init = false;
    ScopedStaCom() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        did_init = (hr == S_OK || hr == S_FALSE);
    }
    ~ScopedStaCom() {
        if (did_init) CoUninitialize();
    }
    ScopedStaCom(const ScopedStaCom&) = delete;
    ScopedStaCom& operator=(const ScopedStaCom&) = delete;
};

struct GuiState {
    PayloadBundle* bundle = nullptr;
    SetupOptions opt;
    bool use_ru = false;
    bool no_update_check = false;
    bool no_elevate = false;
    std::wstring self_exe;
    std::wstring current_tag = SETUP_VER_TAG_W;
    std::wstring autostart_safeupdate_exe;
    ReleaseUpdateInfo update_info;

    std::mutex log_mtx;
    std::deque<std::wstring> log_queue;
    bool log_msg_posted = false;

    std::mutex update_res_mtx;
    ReleaseUpdateInfo startup_update_res;
    ReleaseUpdateInfo manual_update_res;
    UpdateCancelToken update_cancel;
    std::thread startup_update_thread;

    HFONT bold_font = nullptr;
    HICON icon_big = nullptr;
    HICON icon_small = nullptr;
    std::atomic<bool> busy{false};
    std::thread worker;

    ~GuiState() {
        update_cancel.Cancel();
        if (startup_update_thread.joinable()) startup_update_thread.join();
        if (worker.joinable()) worker.join();
        if (bold_font) { DeleteObject(bold_font); bold_font = nullptr; }
        if (icon_big) { DestroyIcon(icon_big); icon_big = nullptr; }
        if (icon_small) { DestroyIcon(icon_small); icon_small = nullptr; }
    }

    const UiStrings& S() const { return use_ru ? kStrRu : kStrEn; }
};

void EnqueueGuiLog(HWND hdlg, GuiState* gs, const std::wstring& msg) {
    if (!gs) return;
    bool should_post = false;
    {
        std::lock_guard<std::mutex> lock(gs->log_mtx);
        gs->log_queue.push_back(msg);
        if (!gs->log_msg_posted) {
            gs->log_msg_posted = true;
            should_post = true;
        }
    }
    if (should_post) {
        if (!PostMessageW(hdlg, WM_APP_LOG, 0, 0)) {
            std::lock_guard<std::mutex> lock(gs->log_mtx);
            gs->log_msg_posted = false;
        }
    }
}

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
        IDC_CHK_CUE, IDC_CHK_NDE, IDC_CHK_LOADER, IDC_CHK_MIDI, IDC_CHK_TAK, IDC_CHK_WMA, IDC_CHK_WACUPFIX,
        IDC_CHK_LOCK, IDC_CHK_LEGACY,
        IDC_BTN_INSTALL, IDC_BTN_RESTORE, IDC_BTN_SAFEUPD, IDC_BTN_UNLOCK, IDC_BTN_UNINSTALL,
        IDC_BTN_UPDATE, IDCANCEL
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

void UpdateButtonLabel(HWND hdlg, GuiState* gs) {
    const UiStrings& s = gs->S();
    if (gs->update_info.has_update && !gs->update_info.remote_tag.empty()) {
        std::wstring lbl = std::wstring(s.btn_update_avail_prefix) + gs->update_info.remote_tag;
        SetDlgItemTextW(hdlg, IDC_BTN_UPDATE, lbl.c_str());
    } else {
        SetDlgItemTextW(hdlg, IDC_BTN_UPDATE, s.btn_update);
    }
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
    SetDlgItemTextW(hdlg, IDC_CHK_WACUPFIX, s.chk_wacupfix);
    SetDlgItemTextW(hdlg, IDC_GRP_OPTS, s.grp_opts);
    SetDlgItemTextW(hdlg, IDC_CHK_LOCK, s.chk_lock);
    SetDlgItemTextW(hdlg, IDC_CHK_LEGACY, s.chk_legacy);
    SetDlgItemTextW(hdlg, IDC_BTN_INSTALL, s.btn_install);
    SetDlgItemTextW(hdlg, IDC_BTN_RESTORE, s.btn_restore);
    SetDlgItemTextW(hdlg, IDC_BTN_SAFEUPD, s.btn_safeupd);
    SetDlgItemTextW(hdlg, IDC_BTN_UNLOCK, s.btn_unlock);
    SetDlgItemTextW(hdlg, IDC_BTN_UNINSTALL, s.btn_uninstall);
    UpdateButtonLabel(hdlg, gs);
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
    opt.comp_wacupfix = (IsDlgButtonChecked(hdlg, IDC_CHK_WACUPFIX) == BST_CHECKED);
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

void StartSelfUpdateDownload(HWND hdlg, GuiState* gs, const ReleaseUpdateInfo& info) {
    if (gs->busy.exchange(true)) return;
    if (gs->worker.joinable()) gs->worker.join();
    SetControlsEnabled(hdlg, false);
    SendDlgItemMessageW(hdlg, IDC_PROGRESS, PBM_SETPOS, 0, 0);

    std::wstring self_exe = gs->self_exe;
    std::wstring extra_args = gs->use_ru ? L"--lang ru" : L"--lang en";
    if (gs->no_elevate) extra_args += L" --no-elevate";

    gs->worker = std::thread([hdlg, gs, info, self_exe, extra_args]() {
        ScopedStaCom com;
        auto log_fn = [hdlg, gs](const std::wstring& msg) {
            EnqueueGuiLog(hdlg, gs, msg);
        };
        auto prog_fn = [hdlg](int pct) {
            PostMessageW(hdlg, WM_APP_PROGRESS, static_cast<WPARAM>(pct), 0);
        };
        std::wstring tmp_path = ChooseUpdateTempPath(self_exe, info.remote_tag);
        bool ok = DownloadAndVerifyUpdate(info, tmp_path, log_fn, prog_fn);
        if (ok) {
            ok = SwapSelfAndRelaunch(self_exe, tmp_path, extra_args, true, log_fn);
        }
        if (ok) {
            PostMessageW(hdlg, WM_APP_SELF_UPDATED, 0, 0);
        } else {
            PostMessageW(hdlg, WM_APP_PROGRESS, 0, 0);
            PostMessageW(hdlg, WM_APP_DONE, 0, 0);
        }
    });
}

void PromptAndApplyUpdate(HWND hdlg, GuiState* gs) {
    const ReleaseUpdateInfo& info = gs->update_info;
    wchar_t prompt[512];
    _snwprintf_s(prompt, _countof(prompt), _TRUNCATE, gs->S().upd_prompt_fmt,
                 info.remote_tag.c_str(), info.current_tag.c_str());
    if (MessageBoxW(hdlg, prompt, gs->S().upd_title, MB_YESNO | MB_ICONQUESTION) == IDYES) {
        StartSelfUpdateDownload(hdlg, gs, info);
    }
}

void LaunchWorker(HWND hdlg, GuiState* gs, std::function<bool(const LogCallback&, const ProgressCallback&)> task) {
    if (gs->busy.exchange(true)) return;
    if (gs->worker.joinable()) gs->worker.join();
    SetControlsEnabled(hdlg, false);
    SendDlgItemMessageW(hdlg, IDC_PROGRESS, PBM_SETPOS, 0, 0);
    SetDlgItemTextW(hdlg, IDC_EDT_LOG, L"");

    gs->worker = std::thread([hdlg, gs, task = std::move(task)]() {
        ScopedStaCom com;
        auto log_fn = [hdlg, gs](const std::wstring& msg) {
            EnqueueGuiLog(hdlg, gs, msg);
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
            CheckDlgButton(hdlg, IDC_CHK_WACUPFIX, gs->opt.comp_wacupfix ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_LOCK, gs->opt.lock_after ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hdlg, IDC_CHK_LEGACY, gs->opt.disable_legacy_x86 ? BST_CHECKED : BST_UNCHECKED);

            SendDlgItemMessageW(hdlg, IDC_PROGRESS, PBM_SETRANGE, 0, MAKELPARAM(0, 100));
            DragAcceptFiles(hdlg, TRUE);

            ApplyLanguage(hdlg, gs);
            AppendLogEdit(hdlg, gs->use_ru
                ? L"Готово (" + gs->current_tag + L"). Встроено " + std::to_wstring(gs->bundle->entries.size()) + L" модулей (x86/x64)."
                : L"Ready (" + gs->current_tag + L"). Embedded " + std::to_wstring(gs->bundle->entries.size()) + L" binaries (x86/x64).");

            if (!gs->no_update_check) {
                std::wstring tag = gs->current_tag;
                gs->startup_update_thread = std::thread([hdlg, gs, tag]() {
                    ReleaseUpdateInfo res = CheckGitHubLatestRelease(tag, &gs->update_cancel);
                    if (!gs->update_cancel.cancelled.load(std::memory_order_acquire)) {
                        {
                            std::lock_guard<std::mutex> lock(gs->update_res_mtx);
                            gs->startup_update_res = std::move(res);
                        }
                        PostMessageW(hdlg, WM_APP_UPDATE_INFO, 0, 0);
                    }
                });
            }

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
            if (gs) {
                std::deque<std::wstring> batch;
                {
                    std::lock_guard<std::mutex> lock(gs->log_mtx);
                    batch.swap(gs->log_queue);
                    gs->log_msg_posted = false;
                }
                for (const auto& line : batch) {
                    AppendLogEdit(hdlg, line);
                }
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

        case WM_APP_UPDATE_INFO: {
            if (gs) {
                if (gs->startup_update_thread.joinable()) gs->startup_update_thread.join();
                ReleaseUpdateInfo info;
                {
                    std::lock_guard<std::mutex> lock(gs->update_res_mtx);
                    info = gs->startup_update_res;
                }
                if (info.checked) {
                    gs->update_info = info;
                    UpdateButtonLabel(hdlg, gs);
                    if (info.has_update) {
                        wchar_t line[320];
                        _snwprintf_s(line, _countof(line), _TRUNCATE, gs->S().upd_found_log_fmt,
                                     info.remote_tag.c_str(), info.current_tag.c_str(),
                                     info.remote_tag.c_str());
                        AppendLogEdit(hdlg, line);
                    }
                }
            }
            return TRUE;
        }

        case WM_APP_MANUAL_CHECK_DONE: {
            if (gs) {
                if (gs->worker.joinable()) gs->worker.join();
                gs->busy.store(false);
                SetControlsEnabled(hdlg, true);
                SendDlgItemMessageW(hdlg, IDC_PROGRESS, PBM_SETPOS, 0, 0);
                ReleaseUpdateInfo info;
                {
                    std::lock_guard<std::mutex> lock(gs->update_res_mtx);
                    info = gs->manual_update_res;
                }
                if (!info.error.empty()) {
                    std::wstring err_msg = std::wstring(gs->S().upd_err_prefix) + info.error;
                    AppendLogEdit(hdlg, err_msg);
                    MessageBoxW(hdlg, err_msg.c_str(), gs->S().upd_title, MB_OK | MB_ICONWARNING);
                } else {
                    gs->update_info = info;
                    UpdateButtonLabel(hdlg, gs);
                    if (info.has_update) {
                        wchar_t line[320];
                        _snwprintf_s(line, _countof(line), _TRUNCATE, gs->S().upd_found_log_fmt,
                                     info.remote_tag.c_str(), info.current_tag.c_str(),
                                     info.remote_tag.c_str());
                        AppendLogEdit(hdlg, line);
                        PromptAndApplyUpdate(hdlg, gs);
                    } else {
                        std::wstring info_msg = std::wstring(gs->S().upd_up_to_date) +
                                                L" (" + info.current_tag + L", GitHub: " + info.remote_tag + L")";
                        AppendLogEdit(hdlg, info_msg);
                        MessageBoxW(hdlg, info_msg.c_str(), gs->S().upd_title, MB_OK | MB_ICONINFORMATION);
                    }
                }
            }
            return TRUE;
        }

        case WM_APP_SELF_UPDATED: {
            if (gs) {
                if (gs->worker.joinable()) gs->worker.join();
                gs->busy.store(false);
            }
            EndDialog(hdlg, 0);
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
            if (id == IDC_BTN_UPDATE) {
                if (gs->update_info.checked && gs->update_info.has_update) {
                    PromptAndApplyUpdate(hdlg, gs);
                    return TRUE;
                }
                if (gs->busy.exchange(true)) return TRUE;
                if (gs->worker.joinable()) gs->worker.join();
                SetControlsEnabled(hdlg, false);
                SendDlgItemMessageW(hdlg, IDC_PROGRESS, PBM_SETPOS, 20, 0);
                AppendLogEdit(hdlg, gs->S().upd_checking_log);
                std::wstring tag = gs->current_tag;
                gs->worker = std::thread([hdlg, gs, tag]() {
                    ReleaseUpdateInfo res = CheckGitHubLatestRelease(tag, &gs->update_cancel);
                    if (!gs->update_cancel.cancelled.load(std::memory_order_acquire)) {
                        {
                            std::lock_guard<std::mutex> lock(gs->update_res_mtx);
                            gs->manual_update_res = std::move(res);
                        }
                        PostMessageW(hdlg, WM_APP_MANUAL_CHECK_DONE, 0, 0);
                    }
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
                gs->update_cancel.Cancel();
                if (gs->startup_update_thread.joinable()) gs->startup_update_thread.join();
                if (gs->worker.joinable()) gs->worker.join();
            }
            break;
        }

        case WM_NCDESTROY: {
            if (gs) {
                if (gs->bold_font) { DeleteObject(gs->bold_font); gs->bold_font = nullptr; }
                if (gs->icon_big) { DestroyIcon(gs->icon_big); gs->icon_big = nullptr; }
                if (gs->icon_small) { DestroyIcon(gs->icon_small); gs->icon_small = nullptr; }
            }
            break;
        }
    }
    return FALSE;
}

int RunGui(PayloadBundle& bundle, SetupOptions opt, bool use_ru, bool no_update_check,
           bool no_elevate, const std::wstring& self_exe, const std::wstring& current_tag,
           const std::wstring& autostart_exe) {
    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_STANDARD_CLASSES | ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);

    DlgBuilder db;
    db.Begin(use_ru ? kStrRu.win_title : kStrEn.win_title, 416, 397, DS_CENTER);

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
    db.AddAtom(0x0080, IDC_GRP_COMPS, 8, 108, 400, 109, BS_GROUPBOX, L"");
    db.AddAtom(0x0080, IDC_CHK_CUE, 16, 120, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_CHK_NDE, 16, 133, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_CHK_LOADER, 16, 146, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_CHK_MIDI, 16, 159, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_CHK_TAK, 16, 172, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_CHK_WMA, 16, 185, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_CHK_WACUPFIX, 16, 198, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");

    // Options
    db.AddAtom(0x0080, IDC_GRP_OPTS, 8, 221, 400, 40, BS_GROUPBOX, L"");
    db.AddAtom(0x0080, IDC_CHK_LOCK, 16, 233, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_CHK_LEGACY, 16, 246, 384, 12, BS_AUTOCHECKBOX | WS_TABSTOP, L"");

    // Action Buttons (total width 400: 84+4+74+4+96+4+68+4+62 = 400)
    db.AddAtom(0x0080, IDC_BTN_INSTALL,   8,   266, 84, 17, BS_DEFPUSHBUTTON | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_BTN_RESTORE,   96,  266, 74, 17, BS_PUSHBUTTON | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_BTN_SAFEUPD,   174, 266, 96, 17, BS_PUSHBUTTON | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_BTN_UNLOCK,    274, 266, 68, 17, BS_PUSHBUTTON | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDC_BTN_UNINSTALL, 346, 266, 62, 17, BS_PUSHBUTTON | WS_TABSTOP, L"");

    // Progress & Log
    db.AddClass(PROGRESS_CLASSW, IDC_PROGRESS, 8, 288, 400, 9, PBS_SMOOTH, L"");
    db.AddAtom(0x0081, IDC_EDT_LOG, 8, 301, 400, 70,
               ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL | WS_VSCROLL | WS_TABSTOP, L"", WS_EX_CLIENTEDGE);

    // Footer
    db.AddAtom(0x0082, IDC_LBL_FOOTER, 8, 378, 248, 11, SS_LEFT | SS_NOPREFIX, L"");
    db.AddAtom(0x0080, IDC_BTN_UPDATE, 260, 375, 90, 16, BS_PUSHBUTTON | WS_TABSTOP, L"");
    db.AddAtom(0x0080, IDCANCEL, 354, 375, 54, 16, BS_PUSHBUTTON | WS_TABSTOP, L"");

    GuiState gs;
    gs.bundle = &bundle;
    gs.opt = std::move(opt);
    gs.use_ru = use_ru;
    gs.no_update_check = no_update_check;
    gs.no_elevate = no_elevate;
    gs.self_exe = self_exe;
    gs.current_tag = current_tag;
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
    opt.comp_cue = opt.comp_nde = opt.comp_loader = opt.comp_midi = opt.comp_tak = opt.comp_wma = opt.comp_wacupfix = false;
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
        else if (tok == L"fix" || tok == L"fixes" || tok == L"wacupfix") opt.comp_wacupfix = true;
        if (comma == std::wstring::npos) break;
        pos = comma + 1;
    }
}

}  // namespace
}  // namespace wacup_setup

int WINAPI wWinMain(HINSTANCE hinst, HINSTANCE, LPWSTR lpCmdLine, int) {
    using namespace wacup_setup;
    ScopedStaCom main_com;

    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    enum class Action { Gui, Install, Uninstall, Restore, Lock, Unlock, Status, SafeUpdate, CheckUpdate, SelfUpdate };
    Action action = Action::Gui;
    bool no_elevate = false;
    bool no_update_check = false;
    bool silent = false;
    bool lang_set = false;
    bool use_ru = (PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_RUSSIAN);
    std::wstring safeupdate_exe;
    std::wstring cleanup_old_path;
    std::wstring current_tag = SETUP_VER_TAG_W;

    wchar_t self_buf[MAX_PATH * 2] = {};
    GetModuleFileNameW(hinst, self_buf, _countof(self_buf));
    std::wstring self_exe(self_buf);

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
        else if (low == L"--check-update" || low == L"-checkupdate") action = Action::CheckUpdate;
        else if (low == L"--self-update" || low == L"-selfupdate") action = Action::SelfUpdate;
        else if (low == L"--no-update-check") no_update_check = true;
        else if (low == L"--cleanup-old" && i + 1 < argc) cleanup_old_path = argv[++i];
        else if (low == L"--current-tag" && i + 1 < argc) current_tag = argv[++i];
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

    // Clean up any leftover `.old` executable from a previous self-update
    if (!self_exe.empty()) {
        if (!cleanup_old_path.empty()) {
            CleanupOldExecutable(self_exe, cleanup_old_path);
        } else if (FileExistsW(self_exe + L".old")) {
            CleanupOldExecutable(self_exe);
        }
    }

    // Check if CLI action can run without UAC elevation
    bool needs_elevation = (action != Action::Status && action != Action::CheckUpdate);
    if (action == Action::SelfUpdate) {
        // Only elevate for --self-update if our executable folder is not writable without admin
        std::wstring probe = self_exe + L".new";
        HANDLE hp = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hp != INVALID_HANDLE_VALUE) {
            CloseHandle(hp);
            DeleteFileW(probe.c_str());
            needs_elevation = false;
        }
    }

    // Self-elevate via UAC unless --no-elevate or non-privileged CLI action
    if (!no_elevate && needs_elevation && !IsProcessElevated()) {
        if (!self_exe.empty()) {
            HINSTANCE res = ShellExecuteW(nullptr, L"runas", self_exe.c_str(),
                                          (lpCmdLine && lpCmdLine[0]) ? lpCmdLine : nullptr,
                                          nullptr, SW_SHOWNORMAL);
            if (reinterpret_cast<INT_PTR>(res) > 32) {
                return 0;
            }
            return 1;
        }
    }

    // Handle update-only CLI actions without needing to load embedded payload
    if (action == Action::CheckUpdate || action == Action::SelfUpdate) {
        HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        if (!hOut || hOut == INVALID_HANDLE_VALUE) {
            AttachConsole(ATTACH_PARENT_PROCESS);
        }
        auto cli_log = [&](const std::wstring& msg) {
            if (!silent) WriteStdoutLine(msg);
        };
        ReleaseUpdateInfo info = CheckGitHubLatestRelease(current_tag);
        if (!info.error.empty()) {
            cli_log(L"CURRENT=" + info.current_tag);
            cli_log(L"STATUS=ERROR");
            cli_log(L"ERROR=" + info.error);
            return 1;
        }
        cli_log(L"CURRENT=" + info.current_tag);
        cli_log(L"LATEST=" + info.remote_tag);
        cli_log(std::wstring(L"STATUS=") + (info.has_update ? L"UPDATE_AVAILABLE" : L"UP_TO_DATE"));
        if (!info.download_url.empty()) cli_log(L"URL=" + info.download_url);
        if (!info.expected_sha256.empty()) cli_log(L"SHA256=" + info.expected_sha256);
        if (action == Action::CheckUpdate || !info.has_update) {
            return 0;
        }
        std::wstring tmp_path = ChooseUpdateTempPath(self_exe, info.remote_tag);
        if (!DownloadAndVerifyUpdate(info, tmp_path, cli_log, nullptr)) {
            return 1;
        }
        if (!SwapSelfAndRelaunch(self_exe, tmp_path, L"", false, cli_log)) {
            return 1;
        }
        cli_log(L"UPDATED=OK");
        return 0;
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
        return RunGui(bundle, opt, use_ru, no_update_check, no_elevate, self_exe, current_tag, safeupdate_exe);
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
        case Action::CheckUpdate:
        case Action::SelfUpdate:
        case Action::Gui:
            break;
    }
    return ok ? 0 : 1;
}
