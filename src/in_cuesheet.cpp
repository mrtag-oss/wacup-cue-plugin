#define UNICODE_INPUT_PLUGIN
#include "../sdk/Winamp/in2.h"
#include "../sdk/Winamp/wa_ipc.h"

#include "audio_source.h"
#include "cue_parser.h"
#include "debug_log.h"
#include "dialogs.h"
#include "flac_decoder.h"
#include "ml_integration.h"
#include "playlist_hook.h"
#include "wacup_decoder.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <climits>
#include <cstring>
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
static wchar_t g_plugin_desc[] = L"CUE Sheet Input Plug-in v1.0 (x64)";
#else
static wchar_t g_plugin_desc[] = L"CUE Sheet Input Plug-in v1.0 (x86)";
#endif
static char g_file_exts[] = "CUE\0CUE Sheet (*.CUE)\0";

// Playback state (guarded across UI and decode threads)
struct PlaybackState {
    AudioTrackSource source;
    std::wstring current_uri;
    std::wstring current_title;
    int duration_ms = 0;
    int sample_rate = 0;
    int channels = 0;
    int bps = 16;
    int bitrate = 0;

    HANDLE thread = nullptr;
    std::atomic<int> kill_thread{0};
    int kill_flag_raw = 0; // non-atomic mirror for Winamp ExtendedRead int* killswitch API
    std::atomic<int> seek_needed{-1};
    std::atomic<int> paused{0};
    std::atomic<int> decode_pos_ms{0};
    bool out_opened = false;
};

PlaybackState g_play;
std::mutex g_meta_mutex; // guards current_uri / current_title for GetFileInfo(NULL, ...)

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
int __cdecl IsPaused();
void __cdecl Stop();
int __cdecl GetLength();
int __cdecl GetOutputTime();
void __cdecl SetOutputTime(int time_in_ms);
void __cdecl SetVolume(int volume);
void __cdecl SetPan(int pan);
void __cdecl EQSet(int on, char data[10], int preamp);

In_Module g_mod = {
    static_cast<int>(IN_VER_RET),
    reinterpret_cast<char*>(g_plugin_desc),
    nullptr, // hMainWindow (filled by WACUP)
    nullptr, // hDllInstance (filled by WACUP)
    g_file_exts,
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
    constexpr int kChunkSamples = 576;
    const int nch = g_play.channels;
    const int bps = g_play.bps;
    const int srate = g_play.sample_rate;
    const int bytes_per_sample_frame = nch * (bps / 8);
    const int chunk_bytes = kChunkSamples * bytes_per_sample_frame;

    // Allocate 2x chunk size for DSP plugins that can double sample count
    std::vector<uint8_t> pcm_buf(static_cast<size_t>(chunk_bytes) * 2 + 64);

    bool eof_reached = false;

    while (!g_play.kill_thread.load(std::memory_order_acquire)) {
        // Handle seek requests
        int seek_ms = g_play.seek_needed.exchange(-1, std::memory_order_acq_rel);
        if (seek_ms != -1) {
            if (seek_ms < 0) seek_ms = 0;
            if (g_play.duration_ms > 0 && seek_ms > g_play.duration_ms) {
                seek_ms = g_play.duration_ms;
            }
            if (g_play.source.SeekMs(seek_ms, &g_play.kill_flag_raw)) {
                g_play.decode_pos_ms.store(seek_ms, std::memory_order_release);
                if (g_mod.outMod) {
                    g_mod.outMod->Flush(seek_ms);
                }
                eof_reached = false;
            }
        }

        if (eof_reached) {
            // Wait for output buffer to drain completely before signaling EOF
            if (g_mod.outMod && g_mod.outMod->IsPlaying()) {
                Sleep(10);
                continue;
            }
            if (!g_play.kill_thread.load(std::memory_order_acquire) &&
                g_play.seek_needed.load(std::memory_order_acquire) == -1) {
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
            Sleep(10);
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
        int vis_ts = (g_mod.outMod) ? g_mod.outMod->GetWrittenTime() : cur_pos_ms;

        if (g_mod.SAAddPCMData) {
            g_mod.SAAddPCMData(pcm_buf.data(), nch, bps, vis_ts);
        }
        if (g_mod.VSAAddPCMData) {
            g_mod.VSAAddPCMData(pcm_buf.data(), nch, bps, vis_ts);
        }

        int out_samples = num_samples;
        if (dsp_active && g_mod.dsp_dosamples) {
            out_samples = g_mod.dsp_dosamples(
                reinterpret_cast<short int*>(pcm_buf.data()), num_samples, bps, nch, srate);
        }

        int out_bytes = out_samples * bytes_per_sample_frame;
        if (out_bytes > 0 && g_mod.outMod) {
            // Write to output plugin (non-blocking API; retry briefly if needed)
            int written_res = g_mod.outMod->Write(reinterpret_cast<char*>(pcm_buf.data()), out_bytes);
            while (written_res != 0 && !g_play.kill_thread.load(std::memory_order_acquire) &&
                   g_play.seek_needed.load(std::memory_order_acquire) == -1) {
                Sleep(5);
                written_res = g_mod.outMod->Write(reinterpret_cast<char*>(pcm_buf.data()), out_bytes);
            }
        }

        int delta_ms = static_cast<int>((static_cast<int64_t>(num_samples) * 1000LL) / srate);
        g_play.decode_pos_ms.fetch_add(delta_ms, std::memory_order_relaxed);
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
    DebugLog(L"Init() hMainWindow=0x%p hDllInstance=0x%p", g_mod.hMainWindow, g_mod.hDllInstance);
    SetSelfPluginModule(g_mod.hDllInstance);
    EnsureLibFlacLoaded();
    LoadSettings(g_mod.hMainWindow);
    InstallPlaylistHook(g_mod.hMainWindow);
    InitMediaLibraryIntegration(g_mod.hMainWindow, g_mod.hDllInstance);
    return IN_INIT_SUCCESS;
}

void __cdecl Quit() {
    Stop();
    ShutdownMediaLibraryIntegration();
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
            *length_in_ms = g_play.duration_ms;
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
    if (r) DebugLog(L"IsOurFile(%ls) -> 1", fn ? fn : L"(null)");
    return r;
}

int __cdecl Play(const wchar_t* fn) {
    DebugLog(L"Play(%ls)", fn ? fn : L"(null)");
    if (!fn || !fn[0]) {
        return -1;
    }

    if (g_play.thread || g_play.out_opened || g_play.source.IsOpen()) {
        Stop();
    }

    // If a bare .cue file is played directly (e.g. wacup.exe "album.cue") while auto-expand
    // is enabled and the .cue is in the playlist, expand it into tracks and autoplay Track 01!
    if (IsBareCueFile(fn) && GetSettings().auto_expand) {
        auto sheet = GetCachedCueSheet(fn);
        if (sheet && !sheet->tracks.empty() && IsFileInWinampPlaylist(fn)) {
            ScheduleCuePlaylistExpansion(true);
            return 1; // stop cleanly; WM_APP_EXPAND_CUE will replace entry and trigger IPC_STARTPLAY
        }
    }

    std::shared_ptr<const CueSheet> sheet;
    const CueTrack* track = nullptr;
    bool is_virtual = false;
    if (!ResolveCueAndTrack(fn, sheet, track, is_virtual) || !track) {
        return -1;
    }

    if (!g_play.source.Open(*sheet, *track, GetSettings().stop_at_pregap, 0)) {
        return -1;
    }

    const int srate = static_cast<int>(g_play.source.SampleRate());
    const int nch = static_cast<int>(g_play.source.Channels());
    const int bps = static_cast<int>(g_play.source.BitsPerSample());
    const int bitrate = g_play.source.BitrateKbps();
    const int dur_ms = static_cast<int>(std::max<int64_t>(0, g_play.source.DurationMs()));

    if (srate <= 0 || nch <= 0 || bps <= 0 || !g_mod.outMod) {
        g_play.source.Close();
        return 1;
    }

    int maxlatency = g_mod.outMod->Open(srate, nch, bps, -1, -1);
    if (maxlatency < 0) {
        g_play.source.Close();
        return 1;
    }

    g_play.out_opened = true;
    g_play.sample_rate = srate;
    g_play.channels = nch;
    g_play.bps = bps;
    g_play.bitrate = bitrate;
    g_play.duration_ms = dur_ms;
    g_play.paused.store(0, std::memory_order_release);
    g_play.seek_needed.store(-1, std::memory_order_release);
    g_play.kill_flag_raw = 0;
    g_play.kill_thread.store(0, std::memory_order_release);
    g_play.decode_pos_ms.store(0, std::memory_order_release);

    {
        std::lock_guard<std::mutex> lock(g_meta_mutex);
        g_play.current_uri = fn;
        g_play.current_title = FormatTrackDisplayTitle(*sheet, *track);
    }

    if (g_mod.SetInfo) {
        g_mod.SetInfo(bitrate, srate / 1000, nch, 1);
    }
    if (g_mod.SAVSAInit) {
        g_mod.SAVSAInit(maxlatency, srate);
    }
    if (g_mod.VSASetInfo) {
        g_mod.VSASetInfo(srate, nch);
    }
    g_mod.outMod->SetVolume(-666);

    DWORD tid = 0;
    g_play.thread = CreateThread(nullptr, 0, DecodeThreadProc, nullptr, 0, &tid);
    if (!g_play.thread) {
        g_mod.outMod->Close();
        g_play.out_opened = false;
        if (g_mod.SAVSADeInit) g_mod.SAVSADeInit();
        g_play.source.Close();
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

int __cdecl IsPaused() {
    return g_play.paused.load(std::memory_order_acquire);
}

void __cdecl Stop() {
    if (g_play.thread) {
        g_play.kill_flag_raw = 1;
        g_play.kill_thread.store(1, std::memory_order_release);
        if (WaitForSingleObject(g_play.thread, 10000) == WAIT_TIMEOUT) {
            TerminateThread(g_play.thread, 0);
        }
        CloseHandle(g_play.thread);
        g_play.thread = nullptr;
    }
    if (g_play.out_opened && g_mod.outMod) {
        g_mod.outMod->Close();
        g_play.out_opened = false;
    }
    if (g_mod.SAVSADeInit) {
        g_mod.SAVSADeInit();
    }
    g_play.source.Close();
    g_play.paused.store(0, std::memory_order_release);
    g_play.seek_needed.store(-1, std::memory_order_release);
}

int __cdecl GetLength() {
    return g_play.duration_ms;
}

int __cdecl GetOutputTime() {
    int pending = g_play.seek_needed.load(std::memory_order_acquire);
    if (pending != -1) {
        return pending;
    }
    if (g_mod.outMod && g_play.out_opened) {
        return g_mod.outMod->GetOutputTime();
    }
    return g_play.decode_pos_ms.load(std::memory_order_acquire);
}

void __cdecl SetOutputTime(int time_in_ms) {
    if (time_in_ms < 0) time_in_ms = 0;
    if (g_play.duration_ms > 0 && time_in_ms > g_play.duration_ms) {
        time_in_ms = g_play.duration_ms;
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

void __cdecl EQSet(int, char[10], int) {
    // Winamp/WACUP applies its native EQ because IN_MODULE_FLAG_EQ is not set.
}

struct ExtendedReadContext {
    AudioTrackSource source;
};

} // namespace

extern "C" {

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID) {
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
        cuesheet::SetSelfPluginModule(hinstDLL);
        cuesheet::DebugLog(L"DllMain DLL_PROCESS_ATTACH hinst=0x%p", hinstDLL);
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
        return 1;
    }

    if (!fn || !fn[0] || !IsAnyCueInput(fn)) {
        return 0;
    }

    if (_stricmp(data, "type") == 0) {
        CopyWideSafe(dest, destlen, L"0"); // 0 = audio
        return 1;
    }
    if (_stricmp(data, "streamtype") == 0) {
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
    if (_stricmp(data, "track") == 0 || _stricmp(data, "tracknumber") == 0) {
        if (!is_virtual) return 0;
        wchar_t buf[32];
        wsprintfW(buf, L"%d", track->number);
        CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "totaltracks") == 0) {
        wchar_t buf[32];
        wsprintfW(buf, L"%d", static_cast<int>(sheet->tracks.size()));
        CopyWideSafe(dest, destlen, buf);
        return 1;
    }
    if (_stricmp(data, "disc") == 0) {
        return set_nonempty(sheet->discnumber);
    }
    if (_stricmp(data, "discs") == 0 || _stricmp(data, "totaldiscs") == 0) {
        return set_nonempty(sheet->totaldiscs);
    }
    if (_stricmp(data, "length") == 0) {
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
        wchar_t buf[32];
        _i64tow_s(ms, buf, 32, 10);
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
        if (_stricmp(data, "bps") == 0 || _stricmp(data, "bitdepth") == 0) {
            if (fmt.bits_per_sample == 0) return 0;
            wsprintfW(buf, L"%u", fmt.bits_per_sample);
            CopyWideSafe(dest, destlen, buf);
            return 1;
        }
        if (_stricmp(data, "formatinformation") == 0) {
            wsprintfW(buf, L"CUE Track %02d/%02d (%ls) - %u Hz, %u-bit, %u ch",
                      track->number, static_cast<int>(sheet->tracks.size()),
                      fmt.codec_name.c_str(), fmt.sample_rate, fmt.bits_per_sample, fmt.channels);
            CopyWideSafe(dest, destlen, buf);
            return 1;
        }
    }

    return 0;
}

__declspec(dllexport) intptr_t __cdecl winampGetExtendedRead_openW(
    const wchar_t* fn, int* size, int* bps, int* nch, int* srate) {
    if (!fn || !fn[0] || !IsAnyCueInput(fn)) {
        return 0;
    }

    std::shared_ptr<const CueSheet> sheet;
    const CueTrack* track = nullptr;
    bool is_virtual = false;
    if (!ResolveCueAndTrack(fn, sheet, track, is_virtual) || !track) {
        return 0;
    }

    int pref_bps = (bps && (*bps == 16 || *bps == 24)) ? *bps : 0;
    auto* ctx = new ExtendedReadContext();
    if (!ctx->source.Open(*sheet, *track, GetSettings().stop_at_pregap, pref_bps)) {
        delete ctx;
        return 0;
    }

    if (bps) *bps = static_cast<int>(ctx->source.BitsPerSample());
    if (nch) *nch = static_cast<int>(ctx->source.Channels());
    if (srate) *srate = static_cast<int>(ctx->source.SampleRate());
    if (size) {
        int64_t total_bytes = ctx->source.TotalTrackSamples() *
                              static_cast<int64_t>(ctx->source.Channels()) *
                              static_cast<int64_t>(ctx->source.BitsPerSample() / 8);
        if (total_bytes <= 0) {
            *size = -1;
        } else if (total_bytes > INT_MAX) {
            *size = INT_MAX;
        } else {
            *size = static_cast<int>(total_bytes);
        }
    }

    return reinterpret_cast<intptr_t>(ctx);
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
    return ctx->source.ReadPcm(reinterpret_cast<uint8_t*>(dest), len, killswitch);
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
