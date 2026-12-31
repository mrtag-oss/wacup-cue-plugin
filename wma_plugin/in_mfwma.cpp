#define UNICODE_INPUT_PLUGIN

#include "../sdk/Winamp/in2.h"
#include "../sdk/Winamp/wa_ipc.h"

#include "asf_tag.h"
#include "wma_dialogs.h"
#include "wma_mf_decoder.h"
#include "wma_settings.h"
#include "../src/album_art_core.h"
#include "../src/wasabi_albumart.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <climits>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace wmaplugin {

namespace {

HINSTANCE g_hinst = nullptr;

// Optional diagnostic logging controlled strictly by WACUP_WMA_LOG environment variable.
void WmaLog(const wchar_t* fmt, ...) {
    static std::once_flag s_once;
    static std::wstring s_log_path;
    static std::mutex s_log_mtx;
    std::call_once(s_once, []() {
        wchar_t buf[MAX_PATH * 2] = {};
        DWORD n = GetEnvironmentVariableW(L"WACUP_WMA_LOG", buf, _countof(buf));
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
        std::string u8 = WideToUtf8(line);
        if (!u8.empty()) {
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

std::wstring GetFileStem(const std::wstring& path) {
    auto sl = path.find_last_of(L"\\/");
    std::wstring stem = (sl == std::wstring::npos) ? path : path.substr(sl + 1);
    auto dot = stem.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) stem.resize(dot);
    return stem;
}

std::wstring FormatDisplayTitle(const std::wstring& path, const WmaFileInfo& info) {
    std::wstring artist, title;
    info.tags.QueryExtendedField("artist", artist);
    info.tags.QueryExtendedField("title", title);
    if (!artist.empty() && !title.empty()) return artist + L" - " + title;
    if (!title.empty()) return title;
    return GetFileStem(path);
}

extern In_Module g_mod;

// ---- Settings persistence ----

std::mutex g_settings_mtx;
WmaPluginSettings g_settings;
bool g_settings_loaded = false;
std::mutex g_art_ini_mtx;
std::wstring g_art_ini_dir;

std::wstring GetCachedArtIniDir() {
    std::lock_guard<std::mutex> lock(g_art_ini_mtx);
    return g_art_ini_dir;
}

void CacheArtIniDir(HWND hwnd_winamp) {
    if (!hwnd_winamp || !IsWindow(hwnd_winamp)) return;
    const wchar_t* ini_dir = reinterpret_cast<const wchar_t*>(
        SendMessageW(hwnd_winamp, WM_WA_IPC, 0, IPC_GETINIDIRECTORYW));
    if (ini_dir && ini_dir[0]) {
        std::wstring s(ini_dir);
        while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
        std::lock_guard<std::mutex> lock(g_art_ini_mtx);
        g_art_ini_dir = std::move(s);
    }
}

bool WmaArtIsMine(const wchar_t* fn) {
    return fn && fn[0] && IsWmaExtension(fn);
}

bool WmaArtGetData(const wchar_t* fn,
                   const wchar_t* /*type*/,
                   std::vector<uint8_t>& out_bytes,
                   std::wstring& out_ext) {
    std::wstring artist, album_artist, album;
    WmaFileInfo info;
    if (ProbeWmaFileCached(fn, info)) {
        info.tags.QueryExtendedField("artist", artist);
        info.tags.QueryExtendedField("albumartist", album_artist);
        info.tags.QueryExtendedField("album", album);
    }
    albumart::ArtImageInfo img_info;
    if (!albumart::ResolveStandaloneAudioAlbumArt(fn, GetCachedArtIniDir(),
                                                  artist, album_artist, album,
                                                  out_bytes, img_info)) {
        return false;
    }
    out_ext = img_info.ext;
    return true;
}

// {C41E7B82-9D40-4F15-82A6-3E9D7B14C52F}
const GUID kWmaAlbumArtProviderGuid = {
    0xc41e7b82, 0x9d40, 0x4f15, {0x82, 0xa6, 0x3e, 0x9d, 0x7b, 0x14, 0xc5, 0x2f}
};

albumart::WasabiAlbumArtHost g_wma_art_host(
    kWmaAlbumArtProviderGuid,
    "WMA Media Foundation Album Art Provider",
    &WmaArtIsMine,
    &WmaArtGetData);

std::wstring ComputeIniPath() {
    if (g_mod.hMainWindow && IsWindow(g_mod.hMainWindow)) {
        const wchar_t* ini_dir = reinterpret_cast<const wchar_t*>(
            SendMessageW(g_mod.hMainWindow, WM_WA_IPC, 0, IPC_GETINIDIRECTORYW));
        if (ini_dir && ini_dir[0]) {
            std::wstring p(ini_dir);
            if (!p.empty() && p.back() != L'\\' && p.back() != L'/') p += L'\\';
            p += L"Plugins";
            CreateDirectoryW(p.c_str(), nullptr);
            p += L"\\in_mfwma.ini";
            return p;
        }
    }
    return GetDllDirectory() + L"\\in_mfwma.ini";
}

void LoadSettingsLocked() {
    std::wstring ini = ComputeIniPath();
    const wchar_t* sec = L"in_mfwma";

    int bps_mode = GetPrivateProfileIntW(sec, L"output_bps_mode", 0, ini.c_str());
    if (bps_mode < 0 || bps_mode > 2) bps_mode = 0;
    g_settings.output_bps = static_cast<OutputBpsMode>(bps_mode);
    g_settings.downmix_to_stereo = (GetPrivateProfileIntW(sec, L"downmix_to_stereo", 0, ini.c_str()) != 0);
    g_settings_loaded = true;
}

void SaveSettingsLocked() {
    std::wstring ini = ComputeIniPath();
    const wchar_t* sec = L"in_mfwma";
    wchar_t b[32];
    wsprintfW(b, L"%d", static_cast<int>(g_settings.output_bps));
    WritePrivateProfileStringW(sec, L"output_bps_mode", b, ini.c_str());
    WritePrivateProfileStringW(sec, L"downmix_to_stereo", g_settings.downmix_to_stereo ? L"1" : L"0", ini.c_str());
}

// ---- Playback state & single-thread COM handshake ----

struct StartHandshake {
    std::mutex mtx;
    std::condition_variable cv;
    bool open_done = false;
    bool open_ok = false;
    bool proceed_ready = false;
    bool proceed_go = false;

    int sample_rate = 0;
    int channels = 0;
    int source_bps = 16;
    int out_bps = 16;
    int duration_ms = 0;
    int bitrate_kbps = 0;
};

struct PlaybackState {
    std::wstring current_file;
    std::wstring current_title;
    std::atomic<int> duration_ms{0};
    int sample_rate = 44100;
    int channels = 2;
    int out_bps = 16;
    bool out_opened = false;
    bool savsa_inited = false;

    std::atomic<bool> paused{false};
    std::atomic<bool> kill_thread{false};
    std::atomic<int> seek_needed{-1};
    std::atomic<int> decode_pos_ms{0};
    std::atomic<int> last_volume{255};
    std::atomic<int> last_pan{0};

    std::thread decode_thread;
};

PlaybackState g_play;
std::mutex g_meta_mtx;

// ---- Buffered tag edits for winampSetExtendedFileInfoW / winampWriteExtendedFileInfo ----

std::mutex g_tag_edit_mtx;
std::wstring g_tag_edit_file;
std::vector<std::pair<std::string, std::wstring>> g_tag_edit_pending;

bool IsWritableTagField(const char* data) {
    if (!data || !data[0]) return false;
    if (_stricmp(data, "length") == 0 || _stricmp(data, "length_seconds") == 0 ||
        _stricmp(data, "bitrate") == 0 ||
        _stricmp(data, "type") == 0 || _stricmp(data, "streamtype") == 0 ||
        _stricmp(data, "streammetadata") == 0 ||
        _stricmp(data, "lossless") == 0 || _stricmp(data, "family") == 0 ||
        _stricmp(data, "decoder") == 0 || _stricmp(data, "hasartwork") == 0 ||
        _stricmp(data, "srate") == 0 || _stricmp(data, "samplerate") == 0 ||
        _stricmp(data, "nch") == 0 || _stricmp(data, "channels") == 0 ||
        _stricmp(data, "bps") == 0 || _stricmp(data, "bitdepth") == 0 ||
        _stricmp(data, "bitspersample") == 0 ||
        _stricmp(data, "formatinformation") == 0 ||
        _stricmp(data, "resetcache") == 0 || _stricmp(data, "reset") == 0) {
        return false;
    }
    return true;
}

int DecideOutputBps(int src_bps, OutputBpsMode mode) {
    if (src_bps <= 16) return 16;
    if (mode == OutputBpsMode::Force16) return 16;
    if (mode == OutputBpsMode::Prefer24) return 24;

    // Auto: query WACUP's 24-bit output preference if available (IPC_GET_BITS_PER_SAMPLE = 3022)
    constexpr LPARAM kIpcGetBitsPerSample = 3022;
    if (g_mod.hMainWindow && IsWindow(g_mod.hMainWindow)) {
        LRESULT bits = SendMessageW(g_mod.hMainWindow, WM_WA_IPC, 0, kIpcGetBitsPerSample);
        if (bits >= 24) return 24;
    }
    return 16;
}

#ifdef _WIN64
wchar_t g_plugin_desc_init[] = L"wacup(in_mfwma.dll) WMA Media Foundation Decoder v1.0";
wchar_t g_plugin_desc[] = L"WMA Media Foundation Decoder v1.0 (x64)";
wchar_t g_file_exts[] = L"WMA\0Windows Media Audio Files (*.WMA)\0";
#else
wchar_t g_plugin_desc[] = L"WMA Media Foundation Decoder v1.0 (x86)";
char g_file_exts[] = "WMA\0Windows Media Audio Files (*.WMA)\0";
#endif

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
        IN_MODULE_WACUP_FLAG_SET_EXTENDED_FILE_INFO |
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

void DecodeThreadMain(std::wstring path, int want_bps, bool downmix_stereo,
                      std::shared_ptr<StartHandshake> hs) {
    WmaStreamDecoder decoder;
    bool ok = decoder.Open(path, want_bps, false, downmix_stereo);
    {
        std::lock_guard<std::mutex> lock(hs->mtx);
        hs->open_ok = ok;
        if (ok) {
            hs->sample_rate = decoder.SampleRate();
            hs->channels = decoder.Channels();
            hs->source_bps = decoder.SourceBps();
            hs->out_bps = decoder.OutputBps();
            hs->duration_ms = decoder.DurationMs();
            hs->bitrate_kbps = decoder.BitrateKbps();
        }
        hs->open_done = true;
    }
    hs->cv.notify_all();
    if (!ok) {
        return;
    }

    // Wait for Play() on UI thread to open outMod before pushing PCM samples
    {
        std::unique_lock<std::mutex> lock(hs->mtx);
        hs->cv.wait(lock, [&]() { return hs->proceed_ready; });
        if (!hs->proceed_go) {
            decoder.Close();
            return;
        }
    }

    constexpr int kChunkFrames = 576;
    const int nch = decoder.Channels();
    const int bps = decoder.OutputBps();
    const int srate = decoder.SampleRate();
    const int bytes_per_frame = nch * (bps / 8);
    if (bytes_per_frame <= 0 || srate <= 0) {
        decoder.Close();
        return;
    }

    // 2x headroom for Winamp DSP plugins that expand sample count
    std::vector<uint8_t> pcm_buf(static_cast<size_t>(kChunkFrames * bytes_per_frame * 2));
    std::vector<int16_t> vis16_buf;
    if (bps == 24) {
        vis16_buf.resize(static_cast<size_t>(kChunkFrames * nch));
    }
    bool eof_sent = false;

    while (!g_play.kill_thread.load(std::memory_order_acquire)) {
        int seek_ms = g_play.seek_needed.exchange(-1, std::memory_order_acq_rel);
        if (seek_ms >= 0) {
            if (decoder.SeekMs(seek_ms)) {
                g_play.decode_pos_ms.store(seek_ms, std::memory_order_release);
                if (g_mod.outMod) {
                    g_mod.outMod->Flush(seek_ms);
                }
                eof_sent = false;
            }
        }

        if (g_play.paused.load(std::memory_order_acquire)) {
            Sleep(10);
            continue;
        }

        if (eof_sent) {
            if (g_mod.outMod) {
                g_mod.outMod->CanWrite();
            }
            if (!g_mod.outMod || !g_mod.outMod->IsPlaying()) {
                if (!g_play.kill_thread.load(std::memory_order_acquire) && g_mod.hMainWindow) {
                    PostMessageW(g_mod.hMainWindow, WM_WA_MPEG_EOF, 0, 0);
                }
                break;
            }
            Sleep(10);
            continue;
        }

        const int need_bytes = kChunkFrames * bytes_per_frame * ((g_mod.dsp_isactive && g_mod.dsp_isactive()) ? 2 : 1);
        if (g_mod.outMod && g_mod.outMod->CanWrite() < need_bytes) {
            Sleep(5);
            continue;
        }

        int pos_ms = static_cast<int>((decoder.CurrentSample() * 1000LL) / srate);
        int frames = decoder.ReadFrames(pcm_buf.data(), kChunkFrames);
        if (frames <= 0) {
            eof_sent = true;
            if (g_mod.outMod) {
                g_mod.outMod->Write(reinterpret_cast<char*>(pcm_buf.data()), 0);
            }
            continue;
        }

        // Feed visualization plugins (downconvert 24-bit -> 16-bit for broad plugin compatibility)
        if (bps == 16) {
            if (g_mod.SAAddPCMData) {
                g_mod.SAAddPCMData(pcm_buf.data(), nch, 16, pos_ms);
            }
#ifndef _WIN64
            if (g_mod.VSAAddPCMData) {
                g_mod.VSAAddPCMData(pcm_buf.data(), nch, 16, pos_ms);
            }
#endif
        } else if (bps == 24) {
            const size_t total_smp = static_cast<size_t>(frames) * static_cast<size_t>(nch);
            for (size_t i = 0; i < total_smp; ++i) {
                vis16_buf[i] = static_cast<int16_t>(
                    static_cast<uint16_t>(pcm_buf[i * 3 + 1]) |
                    (static_cast<uint16_t>(pcm_buf[i * 3 + 2]) << 8));
            }
            if (g_mod.SAAddPCMData) {
                g_mod.SAAddPCMData(vis16_buf.data(), nch, 16, pos_ms);
            }
#ifndef _WIN64
            if (g_mod.VSAAddPCMData) {
                g_mod.VSAAddPCMData(vis16_buf.data(), nch, 16, pos_ms);
            }
#endif
        }

        int out_frames = frames;
        if (g_mod.dsp_isactive && g_mod.dsp_isactive() && g_mod.dsp_dosamples) {
            out_frames = g_mod.dsp_dosamples(reinterpret_cast<short*>(pcm_buf.data()),
                                             frames, bps, nch, srate);
        }

        if (out_frames > 0 && g_mod.outMod) {
            int out_bytes = out_frames * bytes_per_frame;
            while (!g_play.kill_thread.load(std::memory_order_acquire) &&
                   g_play.seek_needed.load(std::memory_order_acquire) < 0 &&
                   g_mod.outMod->CanWrite() < out_bytes) {
                Sleep(5);
            }
            if (!g_play.kill_thread.load(std::memory_order_acquire) &&
                g_play.seek_needed.load(std::memory_order_acquire) < 0) {
                g_mod.outMod->Write(reinterpret_cast<char*>(pcm_buf.data()), out_bytes);
            }
        }
        g_play.decode_pos_ms.store(static_cast<int>((decoder.CurrentSample() * 1000LL) / srate),
                                   std::memory_order_release);
    }

    decoder.Close();
}

std::shared_ptr<StartHandshake> StartDecodeThreadAndOpenOutMod(
    const std::wstring& path, int want_bps, bool downmix_stereo, int& out_maxlatency) {
    auto hs = std::make_shared<StartHandshake>();
    g_play.kill_thread.store(false, std::memory_order_release);
    g_play.paused.store(false, std::memory_order_release);
    g_play.seek_needed.store(-1, std::memory_order_release);
    g_play.decode_pos_ms.store(0, std::memory_order_release);

    g_play.decode_thread = std::thread(DecodeThreadMain, path, want_bps, downmix_stereo, hs);

    {
        std::unique_lock<std::mutex> lock(hs->mtx);
        hs->cv.wait(lock, [&]() { return hs->open_done; });
    }
    if (!hs->open_ok) {
        if (g_play.decode_thread.joinable()) g_play.decode_thread.join();
        return nullptr;
    }

    int maxlat = g_mod.outMod->Open(hs->sample_rate, hs->channels, hs->out_bps, -1, -1);
    if (maxlat < 0) {
        {
            std::lock_guard<std::mutex> lock(hs->mtx);
            hs->proceed_go = false;
            hs->proceed_ready = true;
        }
        hs->cv.notify_all();
        if (g_play.decode_thread.joinable()) g_play.decode_thread.join();
        return nullptr;
    }

    out_maxlatency = maxlat;
    return hs;
}

void __cdecl Config(HWND hwndParent) {
    ShowConfigDialog(hwndParent ? hwndParent : g_mod.hMainWindow, g_hinst);
}

void __cdecl About(HWND hwndParent) {
    ShowAboutDialog(hwndParent ? hwndParent : g_mod.hMainWindow);
}

int __cdecl Init() {
#ifdef _WIN64
    g_mod.description = reinterpret_cast<char*>(g_plugin_desc);
#endif
    GetPluginSettings();
    CacheArtIniDir(g_mod.hMainWindow);
    bool art_ok = g_wma_art_host.Register(g_mod.hMainWindow, g_mod.service);
    WmaLog(L"Init() hMainWindow=0x%p mf_ready=%d art_provider=%d",
           g_mod.hMainWindow, EnsureMfLoaded() ? 1 : 0, art_ok ? 1 : 0);
    return IN_INIT_SUCCESS;
}

void __cdecl Quit() {
    WmaLog(L"Quit()");
    g_wma_art_host.Shutdown();
    Stop();
    InvalidateWmaInfoCache();
    ShutdownMf();
}

void __cdecl GetFileInfo(const in_char* file, in_char* title, int* length_in_ms) {
    if (!file || !file[0]) {
        std::lock_guard<std::mutex> lock(g_meta_mtx);
        if (length_in_ms) *length_in_ms = g_play.duration_ms.load(std::memory_order_acquire);
        if (title) CopyWideSafe(title, GETFILEINFO_TITLE_LENGTH, g_play.current_title);
        return;
    }

    std::wstring path(file);
    WmaFileInfo info;
    if (ProbeWmaFileCached(path, info)) {
        if (length_in_ms) *length_in_ms = info.duration_ms;
        if (title) CopyWideSafe(title, GETFILEINFO_TITLE_LENGTH, FormatDisplayTitle(path, info));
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

    WmaFileInfo info;
    if (!ProbeWmaFileCached(path, info)) {
        MessageBoxW(hwndParent,
                    L"Unable to read WMA file information.",
                    L"WMA File Information", MB_OK | MB_ICONWARNING);
        return 1;
    }
    return ShowTrackInfoDialog(hwndParent, g_hinst, path, info);
}

int __cdecl IsOurFile(const in_char* fn) {
    return IsWmaExtension(fn) ? 1 : 0;
}

int __cdecl Play(const in_char* fn) {
    if (!fn || !fn[0]) return 1;
    WmaLog(L"Play(%ls)", fn);
    Stop();

    if (!g_mod.outMod) {
        WmaLog(L"g_mod.outMod is null");
        return 1;
    }

    std::wstring path(fn);
    WmaPluginSettings settings = GetPluginSettings();
    WmaFileInfo probe;
    ProbeWmaFileCached(path, probe);

    int want_bps = DecideOutputBps(probe.bits_per_sample > 0 ? probe.bits_per_sample : 16, settings.output_bps);
    int maxlatency = -1;

    auto hs = StartDecodeThreadAndOpenOutMod(path, want_bps, settings.downmix_to_stereo, maxlatency);
    if (!hs && (want_bps == 24 || (!settings.downmix_to_stereo && probe.channels > 2))) {
        WmaLog(L"Primary outMod->Open failed; falling back to 16-bit stereo");
        hs = StartDecodeThreadAndOpenOutMod(path, 16, true, maxlatency);
    }
    if (!hs) {
        WmaLog(L"Failed to start WMA playback for %ls", fn);
        return 1;
    }

    {
        std::lock_guard<std::mutex> lock(g_meta_mtx);
        g_play.current_file = path;
        g_play.current_title = FormatDisplayTitle(path, probe);
    }
    const int dur_ms = (hs->duration_ms > 0) ? hs->duration_ms : probe.duration_ms;
    const int src_bps = hs->source_bps;
    g_play.duration_ms.store(dur_ms, std::memory_order_release);
    g_play.sample_rate = hs->sample_rate;
    g_play.channels = hs->channels;
    g_play.out_bps = hs->out_bps;
    g_play.out_opened = true;

    g_mod.outMod->SetVolume(g_play.last_volume.load(std::memory_order_acquire));
    g_mod.outMod->SetPan(g_play.last_pan.load(std::memory_order_acquire));

    int br = (hs->bitrate_kbps > 0) ? hs->bitrate_kbps : probe.avg_bitrate_kbps;
    if (g_mod.SetInfo) {
        g_mod.SetInfo(br, g_play.sample_rate / 1000, g_play.channels, 1);
    }
    if (g_mod.SAVSAInit) {
        g_mod.SAVSAInit(maxlatency, g_play.sample_rate);
        g_play.savsa_inited = true;
    }
#ifndef _WIN64
    if (g_mod.VSASetInfo) {
        g_mod.VSASetInfo(g_play.sample_rate, g_play.channels);
    }
#endif

    // Signal decode thread only after all output/visualization/state setup has completed
    {
        std::lock_guard<std::mutex> lock(hs->mtx);
        hs->proceed_go = true;
        hs->proceed_ready = true;
    }
    hs->cv.notify_all();

    WmaLog(L"Started WMA playback: %d Hz, %d-bit (out %d-bit), %d ch, dur=%dms, br=%d kbps",
           g_play.sample_rate, src_bps, g_play.out_bps, g_play.channels, dur_ms, br);
    return 0;
}

void __cdecl Pause() {
    g_play.paused.store(true, std::memory_order_release);
    if (g_mod.outMod && g_play.out_opened) {
        g_mod.outMod->Pause(1);
    }
}

void __cdecl UnPause() {
    g_play.paused.store(false, std::memory_order_release);
    if (g_mod.outMod && g_play.out_opened) {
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
    g_play.seek_needed.store(-1, std::memory_order_release);
}

int __cdecl GetLength() {
    return g_play.duration_ms.load(std::memory_order_acquire);
}

int __cdecl GetOutputTime() {
    int pending = g_play.seek_needed.load(std::memory_order_acquire);
    if (pending >= 0) return pending;
    if (g_mod.outMod && g_play.out_opened) {
        int t = g_mod.outMod->GetOutputTime();
        if (t < 0) t = 0;
        int dur = g_play.duration_ms.load(std::memory_order_acquire);
        if (dur > 0 && t > dur) t = dur;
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
    g_play.seek_needed.store(time_in_ms, std::memory_order_release);
}

void __cdecl SetVolume(int volume) {
    if (volume < 0) volume = 0;
    if (volume > 255) volume = 255;
    g_play.last_volume.store(volume, std::memory_order_release);
    if (g_mod.outMod) {
        g_mod.outMod->SetVolume(volume);
    }
}

void __cdecl SetPan(int pan) {
    g_play.last_pan.store(pan, std::memory_order_release);
    if (g_mod.outMod) {
        g_mod.outMod->SetPan(pan);
    }
}

#ifndef _WIN64
void __cdecl EQSet(int, char[10], int) {}
#endif

// ---- ExtendedRead (Waveform Seeker / ReplayGain Scanner / Format Converter) ----

struct ExtendedReadContext {
    WmaStreamDecoder decoder;
    int bytes_per_frame = 4;
};

intptr_t OpenExtendedReadInternal(const wchar_t* fn, intptr_t* size, int* bps, int* nch, int* srate, bool as_float) {
    if (!fn || !fn[0] || !IsWmaExtension(fn)) return 0;

    WmaPluginSettings settings = GetPluginSettings();
    int want_bps = as_float ? 32 : 0;
    if (!as_float && bps && (*bps == 16 || *bps == 24)) {
        want_bps = *bps;
    }

    auto* ctx = new ExtendedReadContext();
    if (!ctx->decoder.Open(fn, want_bps, as_float, settings.downmix_to_stereo)) {
        delete ctx;
        return 0;
    }

    const int out_bps = ctx->decoder.OutputBps();
    const int out_nch = ctx->decoder.Channels();
    const int out_sr = ctx->decoder.SampleRate();
    ctx->bytes_per_frame = out_nch * (out_bps / 8);

    if (bps) *bps = out_bps;
    if (nch) *nch = out_nch;
    if (srate) *srate = out_sr;
    if (size) {
        int64_t total_bytes = ctx->decoder.TotalSamples() * static_cast<int64_t>(ctx->bytes_per_frame);
        if (total_bytes <= 0) *size = -1;
        else if (total_bytes > static_cast<int64_t>(INTPTR_MAX)) *size = INTPTR_MAX;
        else *size = static_cast<intptr_t>(total_bytes);
    }
    return reinterpret_cast<intptr_t>(ctx);
}

}  // namespace

WmaPluginSettings GetPluginSettings() {
    std::lock_guard<std::mutex> lock(g_settings_mtx);
    if (!g_settings_loaded) LoadSettingsLocked();
    return g_settings;
}

void SetPluginSettings(const WmaPluginSettings& s) {
    std::lock_guard<std::mutex> lock(g_settings_mtx);
    g_settings = s;
    g_settings_loaded = true;
    SaveSettingsLocked();
}

}  // namespace wmaplugin

extern "C" {

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
        wmaplugin::g_hinst = hinstDLL;
    }
    return TRUE;
}

__declspec(dllexport) In_Module* __cdecl winampGetInModule2() {
    return &wmaplugin::g_mod;
}

__declspec(dllexport) int __cdecl winampUninstallPlugin(HINSTANCE, HWND, int) {
    return IN_PLUGIN_UNINSTALL_NOW;
}

__declspec(dllexport) int __cdecl winampGetExtendedFileInfoW(
    const wchar_t* fn, const char* data, wchar_t* dest, size_t destlen) {
    if (!data || !dest || destlen == 0) return 0;
    dest[0] = L'\0';

    if (_stricmp(data, "resetcache") == 0 || _stricmp(data, "reset") == 0) {
        wmaplugin::InvalidateWmaInfoCache();
        return 1;
    }

    if (!fn || !fn[0] || !wmaplugin::IsWmaExtension(fn)) {
        return 0;
    }

    if (_stricmp(data, "type") == 0 || _stricmp(data, "streamtype") == 0 ||
        _stricmp(data, "streammetadata") == 0) {
        wmaplugin::CopyWideSafe(dest, destlen, L"0");
        return 1;
    }
    if (_stricmp(data, "family") == 0) {
        wmaplugin::CopyWideSafe(dest, destlen, L"Windows Media Audio (WMA)");
        return 1;
    }
    if (_stricmp(data, "decoder") == 0) {
        wmaplugin::CopyWideSafe(dest, destlen, L"WMA Media Foundation Decoder");
        return 1;
    }

    wmaplugin::WmaFileInfo info;
    if (!wmaplugin::ProbeWmaFileCached(fn, info)) {
        return 0;
    }

    wchar_t buf[512] = {};
    if (_stricmp(data, "lossless") == 0) {
        wmaplugin::CopyWideSafe(dest, destlen, info.is_lossless ? L"1" : L"0");
        return 1;
    }
    if (_stricmp(data, "hasartwork") == 0) {
        wmaplugin::CopyWideSafe(dest, destlen, info.tags.cover_art.present ? L"1" : L"0");
        return 1;
    }
    if (_stricmp(data, "length") == 0) {
        wsprintfW(buf, L"%d", info.duration_ms);
        wmaplugin::CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "length_seconds") == 0) {
        wsprintfW(buf, L"%d", (info.duration_ms + 500) / 1000);
        wmaplugin::CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "bitrate") == 0) {
        wsprintfW(buf, L"%d", info.avg_bitrate_kbps);
        wmaplugin::CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "srate") == 0 || _stricmp(data, "samplerate") == 0) {
        wsprintfW(buf, L"%d", info.sample_rate);
        wmaplugin::CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "nch") == 0 || _stricmp(data, "channels") == 0) {
        wsprintfW(buf, L"%d", info.channels);
        wmaplugin::CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "bps") == 0 || _stricmp(data, "bitdepth") == 0 ||
        _stricmp(data, "bitspersample") == 0) {
        wsprintfW(buf, L"%d", info.bits_per_sample);
        wmaplugin::CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "formatinformation") == 0) {
        _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                     L"%ls | %d Hz, %d-bit, %d ch | %d kbps",
                     info.codec_name.c_str(), info.sample_rate, info.bits_per_sample,
                     info.channels, info.avg_bitrate_kbps);
        wmaplugin::CopyWideSafe(dest, destlen, buf);
        return 1;
    }

    std::wstring val;
    if (info.tags.QueryExtendedField(data, val)) {
        wmaplugin::CopyWideSafe(dest, destlen, val);
        return 1;
    }
    return 0;
}

__declspec(dllexport) int __cdecl winampSetExtendedFileInfoW(
    const wchar_t* fn, const char* data, const wchar_t* val) {
    if (!fn || !fn[0] || !wmaplugin::IsWmaExtension(fn)) return 0;
    if (!wmaplugin::IsWritableTagField(data)) return 0;

    std::lock_guard<std::mutex> lock(wmaplugin::g_tag_edit_mtx);
    if (_wcsicmp(wmaplugin::g_tag_edit_file.c_str(), fn) != 0) {
        wmaplugin::g_tag_edit_file = fn;
        wmaplugin::g_tag_edit_pending.clear();
    }

    std::string field(data);
    std::wstring wval = val ? val : L"";
    for (auto& kv : wmaplugin::g_tag_edit_pending) {
        if (_stricmp(kv.first.c_str(), field.c_str()) == 0) {
            kv.second = std::move(wval);
            return 1;
        }
    }
    wmaplugin::g_tag_edit_pending.emplace_back(std::move(field), std::move(wval));
    return 1;
}

__declspec(dllexport) int __cdecl winampWriteExtendedFileInfo() {
    std::wstring file;
    std::vector<std::pair<std::string, std::wstring>> updates;
    {
        std::lock_guard<std::mutex> lock(wmaplugin::g_tag_edit_mtx);
        if (wmaplugin::g_tag_edit_file.empty() || wmaplugin::g_tag_edit_pending.empty()) {
            return 1;
        }
        file = wmaplugin::g_tag_edit_file;
        updates.swap(wmaplugin::g_tag_edit_pending);
        wmaplugin::g_tag_edit_file.clear();
    }

    bool ok = wmaplugin::WriteWmaPropertyUpdates(file, updates);
    if (ok) {
        wmaplugin::InvalidateWmaInfoCache(file);
    }
    return ok ? 1 : 0;
}

__declspec(dllexport) intptr_t __cdecl winampGetExtendedRead_openW(
    const wchar_t* fn, intptr_t* size, int* bps, int* nch, int* srate) {
    return wmaplugin::OpenExtendedReadInternal(fn, size, bps, nch, srate, false);
}

__declspec(dllexport) intptr_t __cdecl winampGetExtendedRead_openW_float(
    const wchar_t* fn, intptr_t* size, int* bps, int* nch, int* srate) {
    return wmaplugin::OpenExtendedReadInternal(fn, size, bps, nch, srate, true);
}

__declspec(dllexport) intptr_t __cdecl winampGetExtendedRead_getData(
    intptr_t handle, char* dest, size_t len, int* killswitch) {
    auto* ctx = reinterpret_cast<wmaplugin::ExtendedReadContext*>(handle);
    if (!ctx || !dest || len == 0 || ctx->bytes_per_frame <= 0) return 0;
    if (killswitch && *killswitch) return 0;

    int max_frames = static_cast<int>(len / static_cast<size_t>(ctx->bytes_per_frame));
    if (max_frames <= 0) return 0;
    int got_frames = ctx->decoder.ReadFrames(dest, max_frames);
    if (got_frames <= 0) return 0;
    return static_cast<intptr_t>(got_frames) * static_cast<intptr_t>(ctx->bytes_per_frame);
}

__declspec(dllexport) int __cdecl winampGetExtendedRead_setTime(
    intptr_t handle, int millisecs) {
    auto* ctx = reinterpret_cast<wmaplugin::ExtendedReadContext*>(handle);
    if (!ctx) return 0;
    return ctx->decoder.SeekMs(millisecs) ? 1 : 0;
}

__declspec(dllexport) void __cdecl winampGetExtendedRead_close(intptr_t handle) {
    auto* ctx = reinterpret_cast<wmaplugin::ExtendedReadContext*>(handle);
    delete ctx;
}

}  // extern "C"
