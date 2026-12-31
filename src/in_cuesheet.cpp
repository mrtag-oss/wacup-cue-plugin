#define UNICODE_INPUT_PLUGIN
#include "../sdk/Winamp/in2.h"
#include "../sdk/Winamp/wa_ipc.h"

#include "audio_source.h"
#include "cue_album_art.h"
#include "cue_parser.h"
#include "debug_log.h"
#include "dialogs.h"
#include "flac_decoder.h"
#include "ml_integration.h"
#include "playlist_hook.h"
#include "wacup_decoder.h"

#include <windows.h>
#include <mmsystem.h>
#include <objbase.h>
#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#ifndef WM_WA_MPEG_EOF
#define WM_WA_MPEG_EOF (WM_USER + 2)
#endif

namespace {

using namespace cuesheet;

// Plugin metadata strings
#ifdef _WIN64
static wchar_t g_plugin_desc_init[] = L"wacup(in_cuesheet.dll) CUE Sheet Input Plug-in v1.0";
static wchar_t g_plugin_desc[] = L"CUE Sheet Input Plug-in v1.0 (x64)";
static wchar_t g_file_exts[] = L"CUE\0CUE Sheet (*.CUE)\0";
#else
static wchar_t g_plugin_desc[] = L"CUE Sheet Input Plug-in v1.0 (x86)";
static char g_file_exts[] = "CUE\0CUE Sheet (*.CUE)\0";
#endif

constexpr UINT_PTR kTimerDeferredStop = 0x43554750;

// Playback state (guarded across UI and decode threads)
struct PlaybackState {
    AudioTrackSource source;
    std::wstring current_uri;
    std::wstring current_title;
    std::wstring current_audio_norm;
    int64_t current_end_frames = -1;
    std::atomic<int> duration_ms{0};
    int sample_rate = 0;
    int channels = 0;
    int bps = 16;
    int bitrate = 0;
    int last_maxlatency = 0;

    HANDLE thread = nullptr;
    std::atomic<int> kill_thread{0};
    int kill_flag_raw = 0; // updated via InterlockedExchange for Winamp ExtendedRead int* killswitch API
    std::atomic<int> seek_needed{-1};
    std::atomic<int> active_seek_ms{-1};
    std::atomic<int> paused{0};
    std::atomic<int> decode_pos_ms{0};
    std::atomic<int> natural_eof{0};
    std::atomic<int> out_time_base_ms{0};
    bool out_opened = false;
    bool deferred_stop = false;
};

static_assert(sizeof(long) == sizeof(int) && alignof(long) == alignof(int),
              "Windows long and int must match for InterlockedExchange on kill_flag_raw");

PlaybackState g_play;
std::mutex g_meta_mutex; // guards current_uri / current_title for GetFileInfo(NULL, ...)

void StopInternal(bool allow_defer);

// Forward declarations of In_Module callbacks
void __cdecl Config(HWND hwndParent);
void __cdecl About(HWND hwndParent);
int __cdecl Init();
void __cdecl Quit();
void __cdecl GetFileInfo(const wchar_t* file, wchar_t* title, int* length_in_ms);
int __cdecl InfoBox(const wchar_t* file, HWND hwndParent);
int __cdecl IsOurFile(const wchar_t* fn);
int __cdecl Play(const wchar_t* fn);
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
    nullptr, // hMainWindow (filled by WACUP)
    nullptr, // hDllInstance (filled by WACUP)
    reinterpret_cast<char*>(g_file_exts),
    1, // is_seekable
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
    nullptr, // SAVSAInit
    nullptr, // SAVSADeInit
    nullptr, // SAAddPCMData
    nullptr, // dsp_isactive
    nullptr, // dsp_dosamples
    nullptr, // SetInfo
    nullptr, // outMod
    nullptr, // service
    nullptr, // PreUpdateExts
    nullptr, // wacup_reserved1
    nullptr, // wacup_reserved2
    nullptr, // wacup_reserved3
    {nullptr, nullptr, nullptr, nullptr}
};
#else
In_Module g_mod = {
    static_cast<int>(IN_VER_RET),
    reinterpret_cast<char*>(g_plugin_desc),
    nullptr, // hMainWindow (filled by WACUP)
    nullptr, // hDllInstance (filled by WACUP)
    reinterpret_cast<char*>(g_file_exts),
    1, // is_seekable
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
    nullptr, // SAVSAInit
    nullptr, // SAVSADeInit
    nullptr, // SAAddPCMData
    nullptr, // SAGetMode
    nullptr, // SAAdd
    nullptr, // VSAAddPCMData
    nullptr, // VSAGetMode
    nullptr, // VSAAdd
    nullptr, // VSASetInfo
    nullptr, // dsp_isactive
    nullptr, // dsp_dosamples
    EQSet,
    nullptr, // SetInfo
    nullptr, // outMod
    nullptr  // service
};
#endif

void CopyWideSafe(wchar_t* dest, size_t destlen, const std::wstring& src) {
    if (!dest || destlen == 0) return;
    size_t n = std::min(src.size(), destlen - 1);
    if (n > 0) {
        std::memcpy(dest, src.data(), n * sizeof(wchar_t));
    }
    dest[n] = 0;
}

bool ResolveCueAndTrack(const wchar_t* fn,
                        std::shared_ptr<const CueSheet>& out_sheet,
                        const CueTrack*& out_track,
                        bool& out_is_virtual) {
    out_sheet.reset();
    out_track = nullptr;
    out_is_virtual = false;

    std::wstring cue_path;
    int trk_num = 0;
    if (!ParseCueUri(fn, cue_path, trk_num, out_is_virtual)) {
        return false;
    }

    out_sheet = GetCachedCueSheet(cue_path);
    if (!out_sheet || out_sheet->tracks.empty()) {
        return false;
    }

    if (out_is_virtual && trk_num > 0) {
        out_track = out_sheet->FindTrack(trk_num);
        return out_track != nullptr;
    }
    out_track = &out_sheet->tracks.front();
    return true;
}

DWORD WINAPI DecodeThreadProc(LPVOID) {
    struct ScopedHighResTimer {
        bool active = false;
        ScopedHighResTimer() { active = (timeBeginPeriod(1) == TIMERR_NOERROR); }
        ~ScopedHighResTimer() { if (active) timeEndPeriod(1); }
    } timer_guard;

    struct ScopedThreadCom {
        bool active = false;
        ScopedThreadCom() {
            HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            active = (hr == S_OK || hr == S_FALSE);
        }
        ~ScopedThreadCom() { if (active) CoUninitialize(); }
    } com_guard;

    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

    constexpr int kChunkSamples = 576;
    const int nch = g_play.channels;
    const int bps = g_play.bps;
    const int srate = g_play.sample_rate;
    const int bytes_per_sample_frame = nch * (bps / 8);
    if (srate <= 0 || nch <= 0 || bytes_per_sample_frame <= 0) {
        return 0;
    }
    const int chunk_bytes = kChunkSamples * bytes_per_sample_frame;

    // Allocate 2x chunk size for DSP plugins that can double sample count
    std::vector<uint8_t> pcm_buf(static_cast<size_t>(chunk_bytes) * 2 + 64);

    bool eof_reached = false;
    int64_t decoded_frames = 0;

    while (!g_play.kill_thread.load(std::memory_order_acquire)) {
        // Handle seek requests without letting GetOutputTime() snap back while SeekMs() runs
        int seek_ms = g_play.seek_needed.load(std::memory_order_acquire);
        if (seek_ms != -1) {
            const int dur_ms = g_play.duration_ms.load(std::memory_order_acquire);
            if (seek_ms < 0) seek_ms = 0;
            if (dur_ms > 0 && seek_ms > dur_ms) {
                seek_ms = dur_ms;
            }
            g_play.active_seek_ms.store(seek_ms, std::memory_order_release);
            int latest = g_play.seek_needed.exchange(-1, std::memory_order_acq_rel);
            if (latest != -1) {
                if (latest < 0) latest = 0;
                if (dur_ms > 0 && latest > dur_ms) {
                    latest = dur_ms;
                }
                seek_ms = latest;
                g_play.active_seek_ms.store(seek_ms, std::memory_order_release);
            }
            if (g_play.source.SeekMs(seek_ms, &g_play.kill_flag_raw)) {
                if (g_play.kill_thread.load(std::memory_order_acquire)) {
                    g_play.active_seek_ms.store(-1, std::memory_order_release);
                    break;
                }
                decoded_frames = MsToSamples(seek_ms, static_cast<uint32_t>(srate));
                g_play.out_time_base_ms.store(0, std::memory_order_release);
                g_play.decode_pos_ms.store(seek_ms, std::memory_order_release);
                if (g_mod.outMod) {
                    g_mod.outMod->Flush(seek_ms);
                }
                eof_reached = false;
            }
            g_play.active_seek_ms.store(-1, std::memory_order_release);
        }

        if (eof_reached) {
            // Wait for output buffer to drain completely before signaling EOF
            if (g_mod.outMod && g_mod.outMod->IsPlaying()) {
                Sleep(5);
                continue;
            }
            if (!g_play.kill_thread.load(std::memory_order_acquire) &&
                g_play.seek_needed.load(std::memory_order_acquire) == -1) {
                g_play.natural_eof.store(1, std::memory_order_release);
                if (g_mod.hMainWindow) {
                    PostMessageW(g_mod.hMainWindow, WM_WA_MPEG_EOF, 0, 0);
                }
                break;
            }
            continue;
        }

        // Check output buffer space (need room for up to 2x if DSP is active)
        const int dsp_active = (g_mod.dsp_isactive && g_mod.dsp_isactive()) ? 1 : 0;
        const int needed_space = dsp_active ? (chunk_bytes * 2) : chunk_bytes;
        if (g_mod.outMod && g_mod.outMod->CanWrite() < needed_space) {
            if (g_play.paused.load(std::memory_order_acquire)) {
                Sleep(10);
            } else {
                int buffered_ms = g_mod.outMod->GetWrittenTime() - g_mod.outMod->GetOutputTime();
                Sleep((buffered_ms < 80) ? 1 : 5);
            }
            continue;
        }

        int got = g_play.source.ReadPcm(pcm_buf.data(), static_cast<size_t>(chunk_bytes), &g_play.kill_flag_raw);
        if (g_play.kill_thread.load(std::memory_order_acquire)) {
            break;
        }
        if (got <= 0) {
            eof_reached = true;
            continue;
        }

        int num_samples = got / bytes_per_sample_frame;
        if (num_samples <= 0) {
            eof_reached = true;
            continue;
        }

        int cur_pos_ms = g_play.decode_pos_ms.load(std::memory_order_relaxed);
        int vis_ts = cur_pos_ms;
        if (g_mod.outMod) {
            int raw_written = g_mod.outMod->GetWrittenTime();
            int base_ms = g_play.out_time_base_ms.load(std::memory_order_acquire);
            vis_ts = std::max(0, raw_written - base_ms);
        }

        if (g_mod.SAAddPCMData) {
            g_mod.SAAddPCMData(pcm_buf.data(), nch, bps, vis_ts);
        }
#ifndef _WIN64
        if (g_mod.VSAAddPCMData) {
            g_mod.VSAAddPCMData(pcm_buf.data(), nch, bps, vis_ts);
        }
#endif

        int out_samples = num_samples;
        if (dsp_active && g_mod.dsp_dosamples) {
            out_samples = g_mod.dsp_dosamples(
                reinterpret_cast<short int*>(pcm_buf.data()), num_samples, bps, nch, srate);
            const int max_out_samples =
                static_cast<int>(pcm_buf.size() / static_cast<size_t>(bytes_per_sample_frame));
            if (out_samples < 0) out_samples = 0;
            if (out_samples > max_out_samples) out_samples = max_out_samples;
        }

        int out_bytes = out_samples * bytes_per_sample_frame;
        if (out_bytes > 0 && g_mod.outMod) {
            // Write to output plugin (non-blocking API; retry briefly if needed)
            int written_res = g_mod.outMod->Write(reinterpret_cast<char*>(pcm_buf.data()), out_bytes);
            while (written_res != 0 && !g_play.kill_thread.load(std::memory_order_acquire) &&
                   g_play.seek_needed.load(std::memory_order_acquire) == -1) {
                Sleep(1);
                written_res = g_mod.outMod->Write(reinterpret_cast<char*>(pcm_buf.data()), out_bytes);
            }
        }

        decoded_frames += static_cast<int64_t>(num_samples);
        int pos_ms = static_cast<int>((decoded_frames * 1000LL) / static_cast<int64_t>(srate));
        g_play.decode_pos_ms.store(pos_ms, std::memory_order_relaxed);
    }

    return 0;
}

void __cdecl Config(HWND hwndParent) {
    ShowConfigDialog(hwndParent, g_mod.hMainWindow);
}

void __cdecl About(HWND hwndParent) {
    ShowAboutDialog(hwndParent);
}

int __cdecl Init() {
#ifdef _WIN64
    g_mod.description = reinterpret_cast<char*>(g_plugin_desc);
#endif
    DebugLog(L"Init() hMainWindow=0x%p hDllInstance=0x%p", g_mod.hMainWindow, g_mod.hDllInstance);
    SetSelfPluginModule(g_mod.hDllInstance);
    EnsureLibFlacLoaded();
    LoadSettings(g_mod.hMainWindow);
    InstallPlaylistHook(g_mod.hMainWindow);
    InitCueAlbumArtProvider(g_mod.hMainWindow, g_mod.service);
    InitMediaLibraryIntegration(g_mod.hMainWindow, g_mod.hDllInstance);
    return IN_INIT_SUCCESS;
}

void FinalizeDeferredStop(bool called_from_timer) {
    if (g_mod.hMainWindow && IsWindow(g_mod.hMainWindow)) {
        KillTimer(g_mod.hMainWindow, kTimerDeferredStop);
    }
    if (!g_play.deferred_stop) {
        return;
    }
    g_play.deferred_stop = false;
    g_play.natural_eof.store(0, std::memory_order_release);

    // If the fallback timer fired and another input plugin is already playing,
    // do not close outMod (it is now owned by that plugin).
    bool other_playing = false;
    if (called_from_timer && g_mod.hMainWindow && IsWindow(g_mod.hMainWindow)) {
        other_playing = (SendMessageW(g_mod.hMainWindow, WM_WA_IPC, 0, IPC_ISPLAYING) != 0);
    }
    if (g_play.out_opened && g_mod.outMod) {
        if (!other_playing) {
            g_mod.outMod->Close();
        }
        g_play.out_opened = false;
    }
    if (!other_playing && g_mod.SAVSADeInit) {
        g_mod.SAVSADeInit();
    }
    g_play.source.Close();
    g_play.current_audio_norm.clear();
    g_play.current_end_frames = -1;
    g_play.out_time_base_ms.store(0, std::memory_order_release);
    g_play.paused.store(0, std::memory_order_release);
    g_play.seek_needed.store(-1, std::memory_order_release);
    g_play.active_seek_ms.store(-1, std::memory_order_release);
}

VOID CALLBACK DeferredStopTimerProc(HWND, UINT, UINT_PTR, DWORD) {
    DebugLog(L"DeferredStopTimerProc fired -> finalizing deferred stop");
    FinalizeDeferredStop(true);
}

// Checks on the UI thread whether WACUP is immediately advancing from the just-finished track
// onto the contiguous next CUE track in the exact same underlying audio image.
bool IsNextPlaylistTrackContiguous() {
    if (g_play.current_end_frames < 0 || g_play.current_audio_norm.empty()) {
        return false;
    }
    if (!g_mod.hMainWindow || !IsWindow(g_mod.hMainWindow)) {
        return false;
    }

    if (SendMessageW(g_mod.hMainWindow, WM_WA_IPC, 0, IPC_GET_SHUFFLE) != 0) {
        return false;
    }
    if (SendMessageW(g_mod.hMainWindow, WM_WA_IPC, 0, IPC_GET_MANUALPLADVANCE) != 0) {
        return false;
    }

    int len = static_cast<int>(SendMessageW(g_mod.hMainWindow, WM_WA_IPC, 0, IPC_GETLISTLENGTH));
    int pos = static_cast<int>(SendMessageW(g_mod.hMainWindow, WM_WA_IPC, 0, IPC_GETLISTPOS));
    if (len <= 0 || pos < 0 || pos >= len) {
        return false;
    }

    auto matches_contiguous = [&](int idx) -> bool {
        if (idx < 0 || idx >= len) return false;
        const wchar_t* next_fn = reinterpret_cast<const wchar_t*>(
            SendMessageW(g_mod.hMainWindow, WM_WA_IPC, static_cast<WPARAM>(idx), IPC_GETPLAYLISTFILEW));
        if (!next_fn || !next_fn[0] || !IsAnyCueInput(next_fn)) {
            return false;
        }
        std::shared_ptr<const CueSheet> next_sheet;
        const CueTrack* next_track = nullptr;
        bool is_virt = false;
        if (!ResolveCueAndTrack(next_fn, next_sheet, next_track, is_virt) || !next_track) {
            return false;
        }
        return NormalizePathForCompare(next_track->audio_file) == g_play.current_audio_norm &&
               next_track->index01_frames == g_play.current_end_frames;
    };

    const wchar_t* cur_fn = reinterpret_cast<const wchar_t*>(
        SendMessageW(g_mod.hMainWindow, WM_WA_IPC, static_cast<WPARAM>(pos), IPC_GETPLAYLISTFILEW));
    std::wstring active_uri;
    {
        std::lock_guard<std::mutex> lock(g_meta_mutex);
        active_uri = g_play.current_uri;
    }
    if (cur_fn && !active_uri.empty() && _wcsicmp(cur_fn, active_uri.c_str()) == 0) {
        return matches_contiguous(pos + 1);
    }
    // Some hosts advance playlist position before calling Stop() on the old track.
    return matches_contiguous(pos);
}

void __cdecl Quit() {
    StopInternal(false);
    FinalizeDeferredStop(false);
    ShutdownMediaLibraryIntegration();
    ShutdownCueAlbumArtProvider();
    UninstallPlaylistHook();
    ClearCueCache();
}

void __cdecl GetFileInfo(const wchar_t* file, wchar_t* title, int* length_in_ms) {
    if (!file || !file[0]) {
        // Query for currently playing track
        std::lock_guard<std::mutex> lock(g_meta_mutex);
        if (title) {
            CopyWideSafe(title, GETFILEINFO_TITLE_LENGTH, g_play.current_title);
        }
        if (length_in_ms) {
            *length_in_ms = g_play.duration_ms.load(std::memory_order_acquire);
        }
        return;
    }

    std::shared_ptr<const CueSheet> sheet;
    const CueTrack* track = nullptr;
    bool is_virtual = false;
    if (!ResolveCueAndTrack(file, sheet, track, is_virtual)) {
        if (title) title[0] = 0;
        if (length_in_ms) *length_in_ms = -1000;
        return;
    }

    if (is_virtual) {
        if (title) {
            CopyWideSafe(title, GETFILEINFO_TITLE_LENGTH, FormatTrackDisplayTitle(*sheet, *track));
        }
        if (length_in_ms) {
            int64_t ms = ComputeTrackDurationMs(*sheet, *track, GetSettings().stop_at_pregap);
            *length_in_ms = (ms >= 0) ? static_cast<int>(ms) : -1000;
        }
    } else {
        // Bare .cue before expansion
        if (title) {
            std::wstring label = !sheet->title.empty()
                                     ? (!sheet->performer.empty() ? (sheet->performer + L" - " + sheet->title)
                                                                  : sheet->title)
                                     : FormatTrackDisplayTitle(*sheet, *track);
            CopyWideSafe(title, GETFILEINFO_TITLE_LENGTH, label);
        }
        if (length_in_ms) {
            int64_t total_ms = 0;
            bool ok = true;
            for (const auto& t : sheet->tracks) {
                int64_t ms = ComputeTrackDurationMs(*sheet, t, GetSettings().stop_at_pregap);
                if (ms < 0) {
                    ok = false;
                    break;
                }
                total_ms += ms;
            }
            *length_in_ms = ok ? static_cast<int>(total_ms) : -1000;
        }
    }
}

int __cdecl InfoBox(const wchar_t* file, HWND hwndParent) {
    ShowTrackInfoDialog(hwndParent, file);
    return INFOBOX_UNCHANGED;
}

int __cdecl IsOurFile(const wchar_t* fn) {
    int r = IsAnyCueInput(fn) ? 1 : 0;
    if (r) {
        DebugLog(L"IsOurFile(%ls) -> 1", fn ? fn : L"(null)");
        if (IsBareCueFile(fn) && GetSettings().auto_expand) {
            ScheduleCuePlaylistExpansion(false);
        }
    }
    return r;
}

int __cdecl Play(const wchar_t* fn) {
    DebugLog(L"Play(%ls)", fn ? fn : L"(null)");
    if (!fn || !fn[0]) {
        FinalizeDeferredStop(false);
        return -1;
    }

    if (g_play.deferred_stop && g_mod.hMainWindow && IsWindow(g_mod.hMainWindow)) {
        KillTimer(g_mod.hMainWindow, kTimerDeferredStop);
    }

    if (!g_play.deferred_stop && (g_play.thread || g_play.out_opened || g_play.source.IsOpen())) {
        StopInternal(false);
        if (g_play.thread) {
            return 1;
        }
    }

    // If a bare .cue file is played directly (e.g. wacup.exe "album.cue") while auto-expand
    // is enabled and the .cue is in the playlist, expand it into tracks and autoplay Track 01!
    if (IsBareCueFile(fn) && GetSettings().auto_expand) {
        auto sheet = GetCachedCueSheet(fn);
        if (sheet && !sheet->tracks.empty() && IsFileInWinampPlaylist(fn)) {
            FinalizeDeferredStop(false);
            ScheduleCuePlaylistExpansion(true);
            return 1; // stop cleanly; WM_APP_EXPAND_CUE will replace entry and trigger IPC_STARTPLAY
        }
    }

    std::shared_ptr<const CueSheet> sheet;
    const CueTrack* track = nullptr;
    bool is_virtual = false;
    if (!ResolveCueAndTrack(fn, sheet, track, is_virtual) || !track) {
        FinalizeDeferredStop(false);
        return -1;
    }

    const bool stop_at_pregap = GetSettings().stop_at_pregap;
    bool gapless_hit = false;

    if (g_play.deferred_stop) {
        if (g_mod.hMainWindow && IsWindow(g_mod.hMainWindow)) {
            KillTimer(g_mod.hMainWindow, kTimerDeferredStop);
        }
        if (g_play.out_opened && g_play.source.IsOpen() &&
            g_play.source.ContinueTrack(*sheet, *track, stop_at_pregap) &&
            static_cast<int>(g_play.source.SampleRate()) == g_play.sample_rate &&
            static_cast<int>(g_play.source.Channels()) == g_play.channels &&
            static_cast<int>(g_play.source.BitsPerSample()) == g_play.bps) {
            gapless_hit = true;
            g_play.deferred_stop = false;
            DebugLog(L"Play() GAPLESS HIT track %d (reused decoder & outMod)", track->number);
        } else {
            FinalizeDeferredStop(false);
        }
    }

    if (g_play.thread) {
        return 1;
    }

    int maxlatency = g_play.last_maxlatency;
    if (!gapless_hit) {
        if (!g_play.source.Open(*sheet, *track, stop_at_pregap, 0)) {
            return -1;
        }

        const int srate = static_cast<int>(g_play.source.SampleRate());
        const int nch = static_cast<int>(g_play.source.Channels());
        const int bps = static_cast<int>(g_play.source.BitsPerSample());

        if (srate <= 0 || nch <= 0 || bps < 8 || (bps % 8) != 0 || !g_mod.outMod) {
            g_play.source.Close();
            return 1;
        }

        maxlatency = g_mod.outMod->Open(srate, nch, bps, -1, -1);
        if (maxlatency < 0) {
            g_play.source.Close();
            return 1;
        }

        g_play.out_opened = true;
        g_play.last_maxlatency = maxlatency;
        g_play.sample_rate = srate;
        g_play.channels = nch;
        g_play.bps = bps;
        g_play.out_time_base_ms.store(0, std::memory_order_release);
    } else {
        int base_ms = g_mod.outMod ? g_mod.outMod->GetWrittenTime() : 0;
        if (base_ms < 0) base_ms = 0;
        g_play.out_time_base_ms.store(base_ms, std::memory_order_release);
    }

    g_play.bitrate = g_play.source.BitrateKbps();
    g_play.duration_ms.store(static_cast<int>(std::max<int64_t>(0, g_play.source.DurationMs())),
                             std::memory_order_release);
    g_play.current_audio_norm = NormalizePathForCompare(track->audio_file);
    g_play.current_end_frames = stop_at_pregap ? track->end_frames_excl_pregap : track->end_frames;
    g_play.paused.store(0, std::memory_order_release);
    g_play.seek_needed.store(-1, std::memory_order_release);
    g_play.active_seek_ms.store(-1, std::memory_order_release);
    InterlockedExchange(reinterpret_cast<volatile long*>(&g_play.kill_flag_raw), 0);
    g_play.kill_thread.store(0, std::memory_order_release);
    g_play.natural_eof.store(0, std::memory_order_release);
    g_play.decode_pos_ms.store(0, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(g_meta_mutex);
        g_play.current_uri = fn;
        g_play.current_title = FormatTrackDisplayTitle(*sheet, *track);
    }

    if (g_mod.SetInfo) {
        g_mod.SetInfo(g_play.bitrate, g_play.sample_rate / 1000, g_play.channels, 1);
    }
    if (gapless_hit && g_mod.SAVSADeInit) {
        g_mod.SAVSADeInit();
    }
    if (g_mod.SAVSAInit) {
        g_mod.SAVSAInit(maxlatency, g_play.sample_rate);
    }
#ifndef _WIN64
    if (g_mod.VSASetInfo) {
        g_mod.VSASetInfo(g_play.sample_rate, g_play.channels);
    }
#endif
    if (!gapless_hit && g_mod.outMod) {
        g_mod.outMod->SetVolume(-666);
    }

    DWORD tid = 0;
    g_play.thread = CreateThread(nullptr, 0, DecodeThreadProc, nullptr, 0, &tid);
    if (!g_play.thread) {
        if (g_mod.outMod) g_mod.outMod->Close();
        g_play.out_opened = false;
        if (g_mod.SAVSADeInit) g_mod.SAVSADeInit();
        g_play.source.Close();
        g_play.current_audio_norm.clear();
        g_play.current_end_frames = -1;
        return 1;
    }

    return 0;
}

void __cdecl Pause() {
    g_play.paused.store(1, std::memory_order_release);
    if (g_mod.outMod && g_play.out_opened) {
        g_mod.outMod->Pause(1);
    }
}

void __cdecl UnPause() {
    g_play.paused.store(0, std::memory_order_release);
    if (g_mod.outMod && g_play.out_opened) {
        g_mod.outMod->Pause(0);
    }
}

#ifdef _WIN64
void __cdecl PauseX64(int paused) {
    if (paused) {
        Pause();
    } else {
        UnPause();
    }
}
#endif

int __cdecl IsPaused() {
    return g_play.paused.load(std::memory_order_acquire);
}

void StopInternal(bool allow_defer) {
    if (g_play.deferred_stop) {
        FinalizeDeferredStop(false);
        return;
    }

    bool thread_exited = true;
    if (g_play.thread) {
        InterlockedExchange(reinterpret_cast<volatile long*>(&g_play.kill_flag_raw), 1);
        g_play.kill_thread.store(1, std::memory_order_release);
        DWORD wait_res = WaitForSingleObject(g_play.thread, 5000);
        if (wait_res == WAIT_TIMEOUT) {
            typedef BOOL (WINAPI *CancelSynchronousIoFn)(HANDLE);
            HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
            if (hKernel32) {
                auto fnCancelSyncIo = reinterpret_cast<CancelSynchronousIoFn>(
                    GetProcAddress(hKernel32, "CancelSynchronousIo"));
                if (fnCancelSyncIo) {
                    fnCancelSyncIo(g_play.thread);
                }
            }
            wait_res = WaitForSingleObject(g_play.thread, 5000);
        }
        if (wait_res == WAIT_OBJECT_0) {
            CloseHandle(g_play.thread);
            g_play.thread = nullptr;
        } else {
            thread_exited = false;
            DebugLog(L"StopInternal: decode thread timed out; skipping TerminateThread and source close");
        }
    }

    if (!thread_exited) {
        if (g_mod.hMainWindow && IsWindow(g_mod.hMainWindow)) {
            KillTimer(g_mod.hMainWindow, kTimerDeferredStop);
        }
        g_play.deferred_stop = false;
        g_play.natural_eof.store(0, std::memory_order_release);
        g_play.paused.store(0, std::memory_order_release);
        g_play.seek_needed.store(-1, std::memory_order_release);
        g_play.active_seek_ms.store(-1, std::memory_order_release);
        return;
    }

    if (allow_defer &&
        g_play.natural_eof.load(std::memory_order_acquire) == 1 &&
        g_play.out_opened && g_play.source.IsOpen() &&
        IsNextPlaylistTrackContiguous()) {
        if (SetTimer(g_mod.hMainWindow, kTimerDeferredStop, 200, DeferredStopTimerProc) != 0) {
            g_play.deferred_stop = true;
            DebugLog(L"Stop() deferred for sample-accurate gapless continuation");
            return;
        }
    }

    if (g_mod.hMainWindow && IsWindow(g_mod.hMainWindow)) {
        KillTimer(g_mod.hMainWindow, kTimerDeferredStop);
    }
    g_play.deferred_stop = false;
    if (g_play.out_opened && g_mod.outMod) {
        g_mod.outMod->Close();
        g_play.out_opened = false;
    }
    if (g_mod.SAVSADeInit) {
        g_mod.SAVSADeInit();
    }
    g_play.source.Close();
    g_play.current_audio_norm.clear();
    g_play.current_end_frames = -1;
    g_play.natural_eof.store(0, std::memory_order_release);
    g_play.out_time_base_ms.store(0, std::memory_order_release);
    g_play.paused.store(0, std::memory_order_release);
    g_play.seek_needed.store(-1, std::memory_order_release);
    g_play.active_seek_ms.store(-1, std::memory_order_release);
}

void __cdecl Stop() {
    StopInternal(true);
}

int __cdecl GetLength() {
    return g_play.duration_ms.load(std::memory_order_acquire);
}

int __cdecl GetOutputTime() {
    int pending = g_play.seek_needed.load(std::memory_order_acquire);
    if (pending != -1) {
        return pending;
    }
    int active_seek = g_play.active_seek_ms.load(std::memory_order_acquire);
    if (active_seek != -1) {
        return active_seek;
    }
    if (g_mod.outMod && g_play.out_opened) {
        int raw = g_mod.outMod->GetOutputTime();
        int base = g_play.out_time_base_ms.load(std::memory_order_acquire);
        int rel = raw - base;
        if (rel < 0) rel = 0;
        const int dur_ms = g_play.duration_ms.load(std::memory_order_acquire);
        if (dur_ms > 0 && rel > dur_ms) {
            rel = dur_ms;
        }
        return rel;
    }
    return g_play.decode_pos_ms.load(std::memory_order_acquire);
}

void __cdecl SetOutputTime(int time_in_ms) {
    if (time_in_ms < 0) time_in_ms = 0;
    const int dur_ms = g_play.duration_ms.load(std::memory_order_acquire);
    if (dur_ms > 0 && time_in_ms > dur_ms) {
        time_in_ms = dur_ms;
    }
    g_play.seek_needed.store(time_in_ms, std::memory_order_release);
}

void __cdecl SetVolume(int volume) {
    if (g_mod.outMod) {
        g_mod.outMod->SetVolume(volume);
    }
}

void __cdecl SetPan(int pan) {
    if (g_mod.outMod) {
        g_mod.outMod->SetPan(pan);
    }
}

#ifndef _WIN64
void __cdecl EQSet(int, char[10], int) {
    // Winamp/WACUP applies its native EQ because IN_MODULE_FLAG_EQ is not set.
}
#endif

struct ExtendedReadContext {
    AudioTrackSource source;
    bool as_float = false;
    std::vector<uint8_t> pcm_scratch;
};

bool IsLosslessCodecName(const std::wstring& codec) {
    if (codec.empty()) return false;
    std::wstring u = ToLowerUnicodeW(codec);
    return u == L"flac" || u == L"wav" || u == L"pcm" || u == L"tta" || u == L"tak" ||
           u == L"wv" || u == L"wavpack" || u == L"ape" || u == L"alac" || u == L"shn" ||
           u == L"aiff" || u == L"aif" || u == L"dsf" || u == L"dff" ||
           u.find(L"lossless") != std::wstring::npos;
}

intptr_t OpenExtendedReadInternal(const wchar_t* fn, intptr_t* size, int* bps, int* nch, int* srate, bool as_float) {
    if (!fn || !fn[0] || !IsAnyCueInput(fn)) {
        return 0;
    }

    std::shared_ptr<const CueSheet> sheet;
    const CueTrack* track = nullptr;
    bool is_virtual = false;
    if (!ResolveCueAndTrack(fn, sheet, track, is_virtual) || !track) {
        return 0;
    }
    if (!is_virtual && IsBareCueFile(fn)) {
        NotifyMediaLibraryBareCueQueried(fn);
    }

    int pref_bps = (!as_float && bps && (*bps == 16 || *bps == 24)) ? *bps : 0;
    auto* ctx = new ExtendedReadContext();
    ctx->as_float = as_float;
    if (!ctx->source.Open(*sheet, *track, GetSettings().stop_at_pregap, pref_bps)) {
        delete ctx;
        return 0;
    }

    const int out_bps = as_float ? 32 : static_cast<int>(ctx->source.BitsPerSample());
    if (bps) *bps = out_bps;
    if (nch) *nch = static_cast<int>(ctx->source.Channels());
    if (srate) *srate = static_cast<int>(ctx->source.SampleRate());
    if (size) {
        int64_t total_bytes = ctx->source.TotalTrackSamples() *
                              static_cast<int64_t>(ctx->source.Channels()) *
                              static_cast<int64_t>(out_bps / 8);
        if (total_bytes <= 0) {
            *size = -1;
        } else if (total_bytes > static_cast<int64_t>(INTPTR_MAX)) {
            *size = INTPTR_MAX;
        } else {
            *size = static_cast<intptr_t>(total_bytes);
        }
    }

    return reinterpret_cast<intptr_t>(ctx);
}

} // namespace

extern "C" {

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
        cuesheet::SetSelfPluginModule(hinstDLL);
    }
    return TRUE;
}

__declspec(dllexport) In_Module* __cdecl winampGetInModule2() {
    cuesheet::DebugLog(L"winampGetInModule2() called");
    return &g_mod;
}

__declspec(dllexport) int __cdecl winampUninstallPlugin(HINSTANCE, HWND, int) {
    // Subclassing hMainWindow requires restart for clean uninstall (see in2.h).
    return IN_PLUGIN_UNINSTALL_REBOOT;
}

__declspec(dllexport) int __cdecl winampGetExtendedFileInfoW(
    const wchar_t* fn, const char* data, wchar_t* dest, size_t destlen) {
    if (!data || !dest || destlen == 0) {
        return 0;
    }
    dest[0] = 0;

    if (_stricmp(data, "resetcache") == 0) {
        ClearCueCache();
        ClearCueAlbumArtCache();
        return 1;
    }

    if (!fn || !fn[0] || !IsAnyCueInput(fn)) {
        return 0;
    }

    if (_stricmp(data, "type") == 0 || _stricmp(data, "streamtype") == 0 ||
        _stricmp(data, "streammetadata") == 0) {
        CopyWideSafe(dest, destlen, L"0");
        return 1;
    }
    if (_stricmp(data, "family") == 0) {
        CopyWideSafe(dest, destlen, L"CUE Sheet Audio Track");
        return 1;
    }

    std::shared_ptr<const CueSheet> sheet;
    const CueTrack* track = nullptr;
    bool is_virtual = false;
    if (!ResolveCueAndTrack(fn, sheet, track, is_virtual) || !track) {
        return 0;
    }
    if (!is_virtual && IsBareCueFile(fn)) {
        NotifyMediaLibraryBareCueQueried(fn);
    }

    auto set_nonempty = [&](const std::wstring& val) -> int {
        if (val.empty()) return 0;
        CopyWideSafe(dest, destlen, val);
        return 1;
    };

    if (_stricmp(data, "title") == 0) {
        if (is_virtual) {
            return set_nonempty(track->title);
        }
        return set_nonempty(!sheet->title.empty() ? sheet->title : track->title);
    }
    if (_stricmp(data, "artist") == 0) {
        return set_nonempty(track->performer);
    }
    if (_stricmp(data, "album") == 0) {
        return set_nonempty(sheet->title);
    }
    if (_stricmp(data, "albumartist") == 0) {
        return set_nonempty(sheet->album_artist);
    }
    if (_stricmp(data, "year") == 0) {
        return set_nonempty(track->date);
    }
    if (_stricmp(data, "genre") == 0) {
        return set_nonempty(track->genre);
    }
    if (_stricmp(data, "comment") == 0) {
        return set_nonempty(track->comment);
    }
    if (_stricmp(data, "composer") == 0) {
        return set_nonempty(track->songwriter);
    }
    if (_stricmp(data, "isrc") == 0) {
        return set_nonempty(track->isrc);
    }
    if (_stricmp(data, "hasartwork") == 0) {
        const bool has_art = HasCueAlbumArt(*sheet, GetWacupIniDirectoryForArt());
        CopyWideSafe(dest, destlen, has_art ? L"1" : L"0");
        return 1;
    }
    if (_stricmp(data, "track") == 0 || _stricmp(data, "tracknumber") == 0) {
        if (!is_virtual) return 0;
        wchar_t buf[32];
        wsprintfW(buf, L"%d", track->number);
        CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "tracks") == 0 || _stricmp(data, "totaltracks") == 0) {
        wchar_t buf[32];
        wsprintfW(buf, L"%d", static_cast<int>(sheet->tracks.size()));
        CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "disc") == 0 || _stricmp(data, "discnumber") == 0) {
        return set_nonempty(sheet->discnumber);
    }
    if (_stricmp(data, "discs") == 0 || _stricmp(data, "totaldiscs") == 0) {
        return set_nonempty(sheet->totaldiscs);
    }
    if (_stricmp(data, "length") == 0 || _stricmp(data, "length_seconds") == 0) {
        int64_t ms = 0;
        if (is_virtual) {
            ms = ComputeTrackDurationMs(*sheet, *track, GetSettings().stop_at_pregap);
        } else {
            for (const auto& t : sheet->tracks) {
                int64_t tms = ComputeTrackDurationMs(*sheet, t, GetSettings().stop_at_pregap);
                if (tms < 0) {
                    ms = -1;
                    break;
                }
                ms += tms;
            }
        }
        if (ms < 0) return 0;
        int64_t out_val = (_stricmp(data, "length_seconds") == 0) ? ((ms + 500) / 1000) : ms;
        wchar_t buf[32];
        _i64tow_s(out_val, buf, 32, 10);
        CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "replaygain_track_gain") == 0) {
        return set_nonempty(track->replaygain_track_gain);
    }
    if (_stricmp(data, "replaygain_track_peak") == 0) {
        return set_nonempty(track->replaygain_track_peak);
    }
    if (_stricmp(data, "replaygain_album_gain") == 0) {
        if (!sheet->replaygain_album_gain.empty()) return set_nonempty(sheet->replaygain_album_gain);
        std::wstring v;
        if (QueryUnderlyingMetadata(track->audio_file, "replaygain_album_gain", v)) return set_nonempty(v);
        return 0;
    }
    if (_stricmp(data, "replaygain_album_peak") == 0) {
        if (!sheet->replaygain_album_peak.empty()) return set_nonempty(sheet->replaygain_album_peak);
        std::wstring v;
        if (QueryUnderlyingMetadata(track->audio_file, "replaygain_album_peak", v)) return set_nonempty(v);
        return 0;
    }

    // Audio stream technical properties
    if (_stricmp(data, "bitrate") == 0 ||
        _stricmp(data, "srate") == 0 || _stricmp(data, "samplerate") == 0 ||
        _stricmp(data, "nch") == 0 || _stricmp(data, "channels") == 0 ||
        _stricmp(data, "bps") == 0 || _stricmp(data, "bitdepth") == 0 ||
        _stricmp(data, "bitspersample") == 0 || _stricmp(data, "lossless") == 0 ||
        _stricmp(data, "formatinformation") == 0) {
        AudioFormatInfo fmt;
        if (!ProbeAudioFile(track->audio_file, fmt)) {
            return 0;
        }
        wchar_t buf[256] = {};
        if (_stricmp(data, "bitrate") == 0) {
            if (fmt.bitrate_kbps <= 0) return 0;
            wsprintfW(buf, L"%d", fmt.bitrate_kbps);
            CopyWideSafe(dest, destlen, buf);
            return 1;
        }
        if (_stricmp(data, "srate") == 0 || _stricmp(data, "samplerate") == 0) {
            if (fmt.sample_rate == 0) return 0;
            wsprintfW(buf, L"%u", fmt.sample_rate);
            CopyWideSafe(dest, destlen, buf);
            return 1;
        }
        if (_stricmp(data, "nch") == 0 || _stricmp(data, "channels") == 0) {
            if (fmt.channels == 0) return 0;
            wsprintfW(buf, L"%u", fmt.channels);
            CopyWideSafe(dest, destlen, buf);
            return 1;
        }
        if (_stricmp(data, "bps") == 0 || _stricmp(data, "bitdepth") == 0 ||
            _stricmp(data, "bitspersample") == 0) {
            if (fmt.bits_per_sample == 0) return 0;
            wsprintfW(buf, L"%u", fmt.bits_per_sample);
            CopyWideSafe(dest, destlen, buf);
            return 1;
        }
        if (_stricmp(data, "lossless") == 0) {
            CopyWideSafe(dest, destlen, IsLosslessCodecName(fmt.codec_name) ? L"1" : L"0");
            return 1;
        }
        if (_stricmp(data, "formatinformation") == 0) {
            _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                         L"CUE Track %02d/%02d (%ls) - %u Hz, %u-bit, %u ch",
                         track->number, static_cast<int>(sheet->tracks.size()),
                         fmt.codec_name.c_str(), fmt.sample_rate, fmt.bits_per_sample, fmt.channels);
            CopyWideSafe(dest, destlen, buf);
            return 1;
        }
    }

    return 0;
}

__declspec(dllexport) intptr_t __cdecl winampGetExtendedRead_openW(
    const wchar_t* fn, intptr_t* size, int* bps, int* nch, int* srate) {
    return OpenExtendedReadInternal(fn, size, bps, nch, srate, false);
}

__declspec(dllexport) intptr_t __cdecl winampGetExtendedRead_openW_float(
    const wchar_t* fn, intptr_t* size, int* bps, int* nch, int* srate) {
    return OpenExtendedReadInternal(fn, size, bps, nch, srate, true);
}

__declspec(dllexport) intptr_t __cdecl winampGetExtendedRead_getData(
    intptr_t handle, char* dest, size_t len, int* killswitch) {
    auto* ctx = reinterpret_cast<ExtendedReadContext*>(handle);
    if (!ctx || !dest || len == 0) {
        return 0;
    }
    if (killswitch && *killswitch) {
        return 0;
    }
    constexpr size_t kMaxReadBytes = 16u * 1024u * 1024u;
    if (len > kMaxReadBytes) {
        len = kMaxReadBytes;
    }
    if (!ctx->as_float) {
        return ctx->source.ReadPcm(reinterpret_cast<uint8_t*>(dest), len, killswitch);
    }

    const size_t nch = static_cast<size_t>(ctx->source.Channels());
    const uint32_t src_bps = ctx->source.BitsPerSample();
    if (nch == 0 || (src_bps != 8 && src_bps != 16 && src_bps != 24 && src_bps != 32)) {
        return -1;
    }

    const size_t out_frame_bytes = nch * sizeof(float);
    const size_t src_frame_bytes = nch * (src_bps / 8);
    const size_t max_frames = len / out_frame_bytes;
    if (max_frames == 0) {
        return 0;
    }

    const size_t src_bytes_needed = max_frames * src_frame_bytes;
    if (ctx->pcm_scratch.size() < src_bytes_needed) {
        ctx->pcm_scratch.resize(src_bytes_needed);
    }

    int got = ctx->source.ReadPcm(ctx->pcm_scratch.data(), src_bytes_needed, killswitch);
    if (got <= 0) {
        return got;
    }

    const size_t frames_got = static_cast<size_t>(got) / src_frame_bytes;
    const size_t total_samples = frames_got * nch;
    const uint8_t* src = ctx->pcm_scratch.data();
    char* out_bytes = dest;

    if (src_bps == 16) {
        constexpr float kScale16 = 1.0f / 32768.0f;
        for (size_t i = 0; i < total_samples; ++i) {
            int16_t s16 = static_cast<int16_t>(static_cast<uint16_t>(src[0]) |
                                               (static_cast<uint16_t>(src[1]) << 8));
            float fv = static_cast<float>(s16) * kScale16;
            std::memcpy(out_bytes, &fv, sizeof(float));
            out_bytes += sizeof(float);
            src += 2;
        }
    } else if (src_bps == 24) {
        constexpr float kScale24 = 1.0f / 8388608.0f;
        for (size_t i = 0; i < total_samples; ++i) {
            uint32_t u = static_cast<uint32_t>(src[0]) |
                         (static_cast<uint32_t>(src[1]) << 8) |
                         (static_cast<uint32_t>(src[2]) << 16);
            if (u & 0x800000u) u |= 0xFF000000u;
            int32_t s24 = static_cast<int32_t>(u);
            float fv = static_cast<float>(s24) * kScale24;
            std::memcpy(out_bytes, &fv, sizeof(float));
            out_bytes += sizeof(float);
            src += 3;
        }
    } else if (src_bps == 32) {
        constexpr double kScale32 = 1.0 / 2147483648.0;
        for (size_t i = 0; i < total_samples; ++i) {
            uint32_t u32 = static_cast<uint32_t>(src[0]) |
                           (static_cast<uint32_t>(src[1]) << 8) |
                           (static_cast<uint32_t>(src[2]) << 16) |
                           (static_cast<uint32_t>(src[3]) << 24);
            float fv = static_cast<float>(static_cast<double>(static_cast<int32_t>(u32)) * kScale32);
            std::memcpy(out_bytes, &fv, sizeof(float));
            out_bytes += sizeof(float);
            src += 4;
        }
    } else {
        constexpr float kScale8 = 1.0f / 128.0f;
        for (size_t i = 0; i < total_samples; ++i) {
            float fv = static_cast<float>(static_cast<int>(src[i]) - 128) * kScale8;
            std::memcpy(out_bytes, &fv, sizeof(float));
            out_bytes += sizeof(float);
        }
    }

    return static_cast<intptr_t>(frames_got * out_frame_bytes);
}

__declspec(dllexport) int __cdecl winampGetExtendedRead_setTime(
    intptr_t handle, int millisecs) {
    auto* ctx = reinterpret_cast<ExtendedReadContext*>(handle);
    if (!ctx) return 0;
    return ctx->source.SeekMs(millisecs) ? 1 : 0;
}

__declspec(dllexport) void __cdecl winampGetExtendedRead_close(intptr_t handle) {
    auto* ctx = reinterpret_cast<ExtendedReadContext*>(handle);
    delete ctx;
}

} // extern "C"
