#define UNICODE_INPUT_PLUGIN
#include "../sdk/Winamp/in2.h"

#include "../src/audio_source.h"
#include "../src/cue_parser.h"
#include "../src/flac_decoder.h"
#include "../src/mp3_decoder.h"
#include "../src/ogg_decoder.h"
#include "../src/opus_decoder.h"

#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace cuesheet;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::printf("  [FAIL] %s (line %d)\n", (msg), __LINE__);               \
            ++g_failures;                                                          \
        }                                                                          \
    } while (0)

// Mock Winamp Out_Module to test live Play/Seek/Pause/EOF lifecycle of in_cuesheet.dll
struct MockOutput {
    std::atomic<int> opened{0};
    std::atomic<int> paused{0};
    std::atomic<int> srate{44100};
    std::atomic<int> nch{2};
    std::atomic<int> bps{16};
    std::atomic<int64_t> bytes_written{0};
    std::atomic<int> base_ms{0};
    std::atomic<int> volume{255};
    std::atomic<int> pan{0};
    std::atomic<int> flush_count{0};
    std::atomic<int> write_calls{0};
    std::atomic<int64_t> nonzero_samples{0};
    std::atomic<int> hold_after_initial{0};

    void Reset() {
        opened = 0;
        paused = 0;
        bytes_written = 0;
        base_ms = 0;
        flush_count = 0;
        write_calls = 0;
        nonzero_samples = 0;
        hold_after_initial = 0;
    }
};

MockOutput g_mock_out;

int __cdecl MockOpen(int sr, int ch, int bp, int, int) {
    g_mock_out.srate = sr;
    g_mock_out.nch = ch;
    g_mock_out.bps = bp;
    g_mock_out.bytes_written = 0;
    g_mock_out.base_ms = 0;
    g_mock_out.opened = 1;
    return 100;
}
void __cdecl MockClose() { g_mock_out.opened = 0; }
int __cdecl MockWrite(char* buf, int len) {
    g_mock_out.bytes_written += len;
    ++g_mock_out.write_calls;
    if (g_mock_out.bps == 16 && buf && len >= 2) {
        const int16_t* s = reinterpret_cast<const int16_t*>(buf);
        int cnt = len / 2;
        int64_t nz = 0;
        for (int i = 0; i < cnt; ++i) {
            if (s[i] != 0) ++nz;
        }
        g_mock_out.nonzero_samples += nz;
    }
    return 0;
}
int __cdecl MockCanWrite() {
    if (g_mock_out.hold_after_initial.load() && g_mock_out.write_calls.load() >= 40) {
        return 0;
    }
    return 65536;
}
int __cdecl MockIsPlaying() { return 0; }
int __cdecl MockPause(int p) {
    int prev = g_mock_out.paused.exchange(p);
    return prev;
}
void __cdecl MockSetVolume(int v) {
    if (v != -666) g_mock_out.volume = v;
}
void __cdecl MockSetPan(int p) { g_mock_out.pan = p; }
void __cdecl MockFlush(int t) {
    g_mock_out.base_ms = t;
    g_mock_out.bytes_written = 0;
    ++g_mock_out.flush_count;
}
int __cdecl MockGetWrittenTime() {
    int64_t bps_sec = static_cast<int64_t>(g_mock_out.srate) * g_mock_out.nch * (g_mock_out.bps / 8);
    if (bps_sec <= 0) return g_mock_out.base_ms;
    return g_mock_out.base_ms + static_cast<int>((g_mock_out.bytes_written * 1000LL) / bps_sec);
}
int __cdecl MockGetOutputTime() { return MockGetWrittenTime(); }

Out_Module g_out_mod = {
    OUT_VER,
    const_cast<char*>("Mock Output"),
    65536,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    nullptr,
    MockOpen,
    MockClose,
    MockWrite,
    MockCanWrite,
    MockIsPlaying,
    MockPause,
    MockSetVolume,
    MockSetPan,
    MockFlush,
    MockGetOutputTime,
    MockGetWrittenTime
};

void __cdecl StubSAVSAInit(int, int) {}
void __cdecl StubSAVSADeInit() {}
void __cdecl StubSAAddPCMData(void*, int, int, int) {}
void __cdecl StubVSAAddPCMData(void*, int, int, int) {}
void __cdecl StubVSASetInfo(int, int) {}
int __cdecl StubDspIsActive() { return 0; }
int __cdecl StubDspDoSamples(short int*, int n, int, int, int) { return n; }
void __cdecl StubSetInfo(int, int, int, int) {}

std::atomic<int> g_eof_received{0};

LRESULT CALLBACK MockMainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_USER + 2) { // WM_WA_MPEG_EOF
        ++g_eof_received;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void TestUnitParserAndUri() {
    std::printf("[Test 1] Unit tests: CUE parser & URI helpers...\n");

    const std::wstring sample_cue =
        L"REM GENRE \"Blues / Folk\"\r\n"
        L"REM DATE 1934\r\n"
        L"PERFORMER \"Various Artists\"\r\n"
        L"TITLE \"Test Album\"\r\n"
        L"FILE \"Disc  One.flac\" WAVE\r\n"
        L"  TRACK 01 AUDIO\r\n"
        L"    TITLE \"First Song\"\r\n"
        L"    PERFORMER \"Artist A\"\r\n"
        L"    INDEX 01 00:00:00\r\n"
        L"  TRACK 02 AUDIO\r\n"
        L"    TITLE \"Second Song\"\r\n"
        L"    INDEX 00 03:10:00\r\n"
        L"    INDEX 01 03:12:37\r\n"
        L"  TRACK 03 MODE1/2352\r\n"
        L"    TITLE \"Data Track\"\r\n"
        L"    INDEX 01 10:00:00\r\n";

    CueSheet sheet;
    CHECK(ParseCueText(sample_cue, L"C:\\Music\\Test.cue", sheet), "ParseCueText succeeds");
    CHECK(sheet.tracks.size() == 2, "Skips MODE1/2352 data track, keeps 2 audio tracks");
    CHECK(sheet.genre == L"Blues / Folk", "Quoted REM GENRE parsed");
    CHECK(sheet.date == L"1934", "REM DATE parsed");
    CHECK(sheet.tracks[0].raw_file == L"Disc  One.flac", "Double spaces inside quoted FILE preserved");
    CHECK(sheet.tracks[0].performer == L"Artist A", "Track 1 performer");
    CHECK(sheet.tracks[1].performer == L"Various Artists", "Track 2 inherits album performer");
    CHECK(sheet.tracks[0].end_frames == (3 * 60 + 12) * 75 + 37, "Track 1 end_frames == Track 2 INDEX 01");
    CHECK(sheet.tracks[0].end_frames_excl_pregap == (3 * 60 + 10) * 75, "Track 1 end_frames_excl_pregap == Track 2 INDEX 00");
    CHECK(sheet.tracks[1].end_frames == -1, "Track 2 end_frames == -1 (EOF)");

    std::wstring uri = MakeCueTrackUri(L"C:\\Music\\My Album.cue", 7);
    CHECK(uri == L"C:\\Music\\My Album.cue#07.cue", "MakeCueTrackUri format");
    CHECK(IsVirtualCueUri(uri.c_str()), "IsVirtualCueUri true");
    CHECK(!IsBareCueFile(uri.c_str()), "IsBareCueFile false for virtual URI");
    CHECK(IsBareCueFile(L"C:\\Music\\My Album.cue"), "IsBareCueFile true for .cue");
    CHECK(!IsAnyCueInput(L"C:\\Music\\My Album.flac"), "IsAnyCueInput false for .flac");
    CHECK(!IsAnyCueInput(L"http://example.com/a.cue"), "IsAnyCueInput false for http URL");

    std::wstring parsed_path;
    int trk = 0;
    bool is_virt = false;
    CHECK(ParseCueUri(uri.c_str(), parsed_path, trk, is_virt), "ParseCueUri primary format");
    CHECK(is_virt && trk == 7 && parsed_path == L"C:\\Music\\My Album.cue", "ParseCueUri values match");

    CHECK(ParseCueUri(L"cue://07|C:\\Music\\My Album.cue", parsed_path, trk, is_virt), "ParseCueUri legacy cue:// format");
    CHECK(is_virt && trk == 7 && parsed_path == L"C:\\Music\\My Album.cue", "ParseCueUri legacy values match");

    CHECK(ParseCueUri(L"cue://C:\\Music\\Alt.cue|12", parsed_path, trk, is_virt), "ParseCueUri legacy alt format");
    CHECK(is_virt && trk == 12 && parsed_path == L"C:\\Music\\Alt.cue", "ParseCueUri legacy alt values match");

    std::printf("  Done.\n");
}

void TestRealAlbumAndPlugin(const std::wstring& cue_path, const std::wstring& dll_path, const std::wstring& wacup_dir) {
    std::printf("[Test 2] Real album CUE + audio TOC verification...\n");

    SetDllDirectoryW(wacup_dir.c_str());

    CueSheet sheet;
    CHECK(ParseCueFile(cue_path, sheet), "Parse Big Brazos .cue");
    CHECK(sheet.tracks.size() == 20, "Big Brazos has exactly 20 tracks");
    CHECK(sheet.title == L"Deep River Of Song: Big Brazos - Texas Prison Recordings, 1933 & 1934", "Album title");
    CHECK(sheet.performer == L"Various", "Album performer");
    CHECK(sheet.genre == L"Folk", "Genre == Folk");
    CHECK(sheet.date == L"2000", "Date == 2000");
    CHECK(sheet.discid == L"F90D6814", "DiscID == F90D6814");
    CHECK(sheet.files.size() == 1 && FileExistsW(sheet.files[0]), "Resolved audio file exists");

    std::wstring audio_ext = GetFileExtensionLower(sheet.files[0]);
    bool is_mp3 = IsMp3Extension(audio_ext);
    bool is_ogg = IsOggExtension(audio_ext);
    bool is_opus = IsOpusExtension(audio_ext);
    bool is_wav = IsWavExtension(audio_ext);
    bool is_tta = IsTtaExtension(audio_ext);
    bool is_tak = IsTakExtension(audio_ext);
    bool is_lossy = is_mp3 || is_ogg || is_opus;
    if (is_mp3) {
        CHECK(EnsureMpg123Loaded(wacup_dir), "Load WACUP mpg123.dll");
    } else if (is_ogg) {
        CHECK(EnsureLibVorbisLoaded(wacup_dir), "Load WACUP libvorbis.dll");
    } else if (is_opus) {
        CHECK(EnsureLibOpusLoaded(wacup_dir), "Load WACUP libopus.dll");
    } else if (is_tak) {
        CHECK(EnsureTakDecoLibLoaded(GetDirectoryOfPath(dll_path)), "Load tak_deco_lib.dll");
    } else if (!is_wav && !is_tta) {
        CHECK(EnsureLibFlacLoaded(wacup_dir), "Load WACUP libflac.dll");
    }

    const uint32_t expected_srate = is_opus ? 48000u : 44100u;
    const int64_t samples_per_sector = is_opus ? 640LL : 588LL;

    AudioFormatInfo audio_info;
    CHECK(ProbeAudioFile(sheet.files[0], audio_info), "ProbeAudioFile succeeds");
    CHECK(audio_info.sample_rate == expected_srate, "Audio sample rate matches expected");
    CHECK(audio_info.channels == 2, "Audio channels == 2");
    CHECK(audio_info.bits_per_sample == 16, "Audio bits per sample == 16");
    if (!is_lossy) {
        CHECK(audio_info.total_samples == 257450LL * samples_per_sector, "FLAC total samples == 257450 sectors * 588");
    } else {
        int64_t expected_samples = 257450LL * samples_per_sector;
        int64_t diff_samples = std::llabs(audio_info.total_samples - expected_samples);
        CHECK(diff_samples <= static_cast<int64_t>(expected_srate), "Lossy total samples within 1s of CD TOC");
    }
    std::printf("  %ls: %u Hz, %u-bit, %u ch, %lld samples (%lld ms, ~%d kbps)\n",
                audio_info.codec_name.c_str(), audio_info.sample_rate, audio_info.bits_per_sample,
                audio_info.channels, static_cast<long long>(audio_info.total_samples),
                static_cast<long long>(audio_info.duration_ms), audio_info.bitrate_kbps);

    // Exact sector counts from the EAC rip log TOC!
    const int64_t expected_start_sector[20] = {
        0, 12755, 19320, 34570, 48855, 60650, 70807, 82542, 90235, 102432,
        116267, 132462, 144610, 152345, 160282, 172442, 187927, 201245, 228887, 245337
    };
    const int64_t expected_len_sectors[20] = {
        12755, 6565, 15250, 14285, 11795, 10157, 11735, 7693, 12197, 13835,
        16195, 12148, 7735, 7937, 12160, 15485, 13318, 27642, 16450, 12113
    };

    int64_t expected_track_samples[20] = {};
    for (int i = 0; i < 20; ++i) {
        if (i < 19 || !is_lossy) {
            expected_track_samples[i] = expected_len_sectors[i] * samples_per_sector;
        } else {
            expected_track_samples[i] = audio_info.total_samples - expected_start_sector[19] * samples_per_sector;
        }
    }

    for (int i = 0; i < 20; ++i) {
        const CueTrack& tr = sheet.tracks[static_cast<size_t>(i)];
        CHECK(tr.number == i + 1, "Track number sequential");
        CHECK(tr.index01_frames == expected_start_sector[i], "Track start sector matches EAC TOC");
        int64_t dur_ms = ComputeTrackDurationMs(sheet, tr, false);
        int64_t exp_ms = SamplesToMs(expected_track_samples[i], expected_srate);
        CHECK(dur_ms == exp_ms, "Track duration matches TOC exactly");
    }

    std::printf("[Test 3] Loading compiled in_cuesheet.dll and testing Winamp/WACUP exports...\n");
    HMODULE hDll = LoadLibraryW(dll_path.c_str());
    CHECK(hDll != nullptr, "LoadLibraryW(in_cuesheet.dll)");
    if (!hDll) return;

    typedef In_Module* (__cdecl *GetInModFn)();
    typedef int (__cdecl *GetExtInfoWFn)(const wchar_t*, const char*, wchar_t*, size_t);
    typedef intptr_t (__cdecl *ExtOpenWFn)(const wchar_t*, int*, int*, int*, int*);
    typedef intptr_t (__cdecl *ExtGetDataFn)(intptr_t, char*, size_t, int*);
    typedef int (__cdecl *ExtSetTimeFn)(intptr_t, int);
    typedef void (__cdecl *ExtCloseFn)(intptr_t);

    auto fn_getmod = reinterpret_cast<GetInModFn>(GetProcAddress(hDll, "winampGetInModule2"));
    auto fn_extinfo = reinterpret_cast<GetExtInfoWFn>(GetProcAddress(hDll, "winampGetExtendedFileInfoW"));
    auto fn_open = reinterpret_cast<ExtOpenWFn>(GetProcAddress(hDll, "winampGetExtendedRead_openW"));
    auto fn_getdata = reinterpret_cast<ExtGetDataFn>(GetProcAddress(hDll, "winampGetExtendedRead_getData"));
    auto fn_settime = reinterpret_cast<ExtSetTimeFn>(GetProcAddress(hDll, "winampGetExtendedRead_setTime"));
    auto fn_close = reinterpret_cast<ExtCloseFn>(GetProcAddress(hDll, "winampGetExtendedRead_close"));

    CHECK(fn_getmod != nullptr, "Export winampGetInModule2");
    CHECK(fn_extinfo != nullptr, "Export winampGetExtendedFileInfoW");
    CHECK(fn_open != nullptr, "Export winampGetExtendedRead_openW");
    CHECK(fn_getdata != nullptr, "Export winampGetExtendedRead_getData");
    CHECK(fn_settime != nullptr, "Export winampGetExtendedRead_setTime");
    CHECK(fn_close != nullptr, "Export winampGetExtendedRead_close");

    In_Module* mod = fn_getmod();
    CHECK(mod != nullptr, "winampGetInModule2() non-null");
    CHECK(mod->version == static_cast<int>(IN_VER_RET), "In_Module version == IN_VER_RET");
    CHECK(mod->is_seekable == 1, "is_seekable == 1");
    CHECK(mod->UsesOutputPlug == IN_MODULE_FLAG_USES_OUTPUT_PLUGIN, "UsesOutputPlug flag set");
    CHECK(std::strcmp(mod->FileExtensions, "CUE") == 0, "FileExtensions starts with narrow 'CUE'");

    // Create a hidden mock main window for Init/Play/EOF tests
    WNDCLASSW wc = {};
    wc.lpfnWndProc = MockMainWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"CuePluginTestWinampWnd";
    RegisterClassW(&wc);
    HWND hMockWnd = CreateWindowW(wc.lpszClassName, L"MockWinamp", 0, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);

    mod->hMainWindow = hMockWnd;
    mod->hDllInstance = hDll;
    mod->outMod = &g_out_mod;
    mod->SAVSAInit = StubSAVSAInit;
    mod->SAVSADeInit = StubSAVSADeInit;
    mod->SAAddPCMData = StubSAAddPCMData;
    mod->VSAAddPCMData = StubVSAAddPCMData;
    mod->VSASetInfo = StubVSASetInfo;
    mod->dsp_isactive = StubDspIsActive;
    mod->dsp_dosamples = StubDspDoSamples;
    mod->SetInfo = StubSetInfo;

    CHECK(mod->Init() == IN_INIT_SUCCESS, "mod->Init() returns IN_INIT_SUCCESS");

    // Verify IsOurFile, GetFileInfo, and winampGetExtendedFileInfoW across all 20 tracks
    for (int i = 0; i < 20; ++i) {
        std::wstring uri = MakeCueTrackUri(cue_path, i + 1);
        CHECK(mod->IsOurFile(uri.c_str()) == 1, "IsOurFile returns 1 for track URI");

        wchar_t title[GETFILEINFO_TITLE_LENGTH] = {};
        int len_ms = -1;
        mod->GetFileInfo(uri.c_str(), title, &len_ms);
        CHECK(wcslen(title) > 0, "GetFileInfo returns non-empty title");
        CHECK(len_ms == SamplesToMs(expected_track_samples[i], expected_srate), "GetFileInfo length matches TOC");

        wchar_t val[512] = {};
        CHECK(fn_extinfo(uri.c_str(), "title", val, 512) == 1 && wcslen(val) > 0, "ExtendedInfo title");
        CHECK(fn_extinfo(uri.c_str(), "artist", val, 512) == 1 && wcslen(val) > 0, "ExtendedInfo artist");
        CHECK(fn_extinfo(uri.c_str(), "album", val, 512) == 1 &&
              wcscmp(val, L"Deep River Of Song: Big Brazos - Texas Prison Recordings, 1933 & 1934") == 0,
              "ExtendedInfo album");
        CHECK(fn_extinfo(uri.c_str(), "year", val, 512) == 1 && wcscmp(val, L"2000") == 0, "ExtendedInfo year");
        CHECK(fn_extinfo(uri.c_str(), "genre", val, 512) == 1 && wcscmp(val, L"Folk") == 0, "ExtendedInfo genre");
        CHECK(fn_extinfo(uri.c_str(), "type", val, 512) == 1 && wcscmp(val, L"0") == 0, "ExtendedInfo type==0");
        CHECK(fn_extinfo(uri.c_str(), "track", val, 512) == 1 && _wtoi(val) == i + 1, "ExtendedInfo track#");
        CHECK(fn_extinfo(uri.c_str(), "totaltracks", val, 512) == 1 && wcscmp(val, L"20") == 0, "ExtendedInfo totaltracks==20");
    }

    // Verify sample-exact decoding via winampGetExtendedRead_* on Tracks 1, 2, 10, and 20 (last track!)
    std::printf("[Test 4] Sample-exact ExtendedRead decoding & seeking on Tracks 01, 02, 10, 20...\n");
    const int test_tracks[4] = {1, 2, 10, 20};
    std::vector<char> chunk(16384);

    for (int trk_num : test_tracks) {
        std::wstring uri = MakeCueTrackUri(cue_path, trk_num);
        int size = 0, bps = 16, nch = 0, srate = 0;
        intptr_t h = fn_open(uri.c_str(), &size, &bps, &nch, &srate);
        CHECK(h != 0, "ExtendedRead_openW succeeds");
        CHECK(static_cast<uint32_t>(srate) == expected_srate && nch == 2 && bps == 16, "ExtendedRead format matches expected");

        int64_t expected_bytes = expected_track_samples[trk_num - 1] * 4LL;
        CHECK(size == expected_bytes, "ExtendedRead reported exact PCM byte size");

        int64_t total_read = 0;
        double sum_sq = 0.0;
        int kill = 0;
        while (true) {
            intptr_t got = fn_getdata(h, chunk.data(), chunk.size(), &kill);
            if (got <= 0) break;
            total_read += got;
            const int16_t* s = reinterpret_cast<const int16_t*>(chunk.data());
            int cnt = static_cast<int>(got / 2);
            for (int k = 0; k < cnt; ++k) {
                double v = s[k] / 32768.0;
                sum_sq += v * v;
            }
        }
        double rms = std::sqrt(sum_sq / (total_read / 2.0));
        std::printf("  Track %02d: decoded %lld / %lld bytes (RMS=%.4f)\n",
                    trk_num, static_cast<long long>(total_read), static_cast<long long>(expected_bytes), rms);
        CHECK(total_read == expected_bytes, "Decoded byte count matches TOC to the EXACT sample");
        CHECK(rms > 0.005, "Decoded PCM contains real non-silent audio");

        // Test seeking to midpoint and reading remaining bytes
        int mid_ms = static_cast<int>(SamplesToMs(expected_track_samples[trk_num - 1], expected_srate) / 2);
        CHECK(fn_settime(h, mid_ms) == 1, "ExtendedRead_setTime(midpoint) succeeds");
        int64_t rem_read = 0;
        while (true) {
            intptr_t got = fn_getdata(h, chunk.data(), chunk.size(), &kill);
            if (got <= 0) break;
            rem_read += got;
        }
        int64_t expected_rem_bytes = (expected_track_samples[trk_num - 1] - MsToSamples(mid_ms, expected_srate)) * 4LL;
        std::printf("  Track %02d seek(%d ms): remaining %lld / %lld bytes\n",
                    trk_num, mid_ms, static_cast<long long>(rem_read), static_cast<long long>(expected_rem_bytes));
        CHECK(rem_read == expected_rem_bytes, "Post-seek remaining bytes exact to the single sample");

        fn_close(h);
    }

    // Test full live Play -> Seek -> Pause/UnPause -> EOF -> Stop cycle on Track 02 ("Black Betty")
    std::printf("[Test 5] Live Play/Seek/Pause/EOF lifecycle test on Track 02 (Black Betty)...\n");
    g_mock_out.Reset();
    g_mock_out.hold_after_initial = 1;
    g_eof_received = 0;
    std::wstring trk2_uri = MakeCueTrackUri(cue_path, 2);
    CHECK(mod->Play(trk2_uri.c_str()) == 0, "mod->Play(Track 02) returns 0");
    CHECK(mod->GetLength() == CueFramesToMs(expected_len_sectors[1]), "GetLength() == Track 02 duration");

    // Wait briefly for initial PCM writes, test Pause/UnPause, then seek near end (last 1.5s) and verify EOF!
    Sleep(50);
    mod->Pause();
    CHECK(mod->IsPaused() == 1, "IsPaused() == 1");
    mod->UnPause();
    CHECK(mod->IsPaused() == 0, "IsPaused() == 0");

    int seek_near_end = mod->GetLength() - 1500;
    mod->SetOutputTime(seek_near_end);
    g_mock_out.hold_after_initial = 0;
    CHECK(mod->GetOutputTime() >= seek_near_end - 10, "GetOutputTime reflects seek target");

    // Pump messages up to 5 seconds waiting for WM_WA_MPEG_EOF
    DWORD t0 = GetTickCount();
    while (g_eof_received.load() == 0 && (GetTickCount() - t0) < 5000) {
        MSG msg;
        while (PeekMessageW(&msg, hMockWnd, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        Sleep(10);
    }
    CHECK(g_eof_received.load() == 1, "WM_WA_MPEG_EOF posted cleanly at end of Track 02");
    CHECK(g_mock_out.flush_count.load() >= 1, "outMod->Flush called on seek");
    CHECK(g_mock_out.nonzero_samples.load() > 1000, "Real audio samples delivered to outMod->Write");
    std::printf("  Track 02 live playback: writes=%d, flushes=%d, nonzero_samples=%lld, eof=%d\n",
                g_mock_out.write_calls.load(), g_mock_out.flush_count.load(),
                static_cast<long long>(g_mock_out.nonzero_samples.load()), g_eof_received.load());

    mod->Stop();
    CHECK(g_mock_out.opened.load() == 0, "outMod->Close called on Stop");

    mod->Quit();
    DestroyWindow(hMockWnd);
    FreeLibrary(hDll);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring cue_path =
        L"C:\\Users\\selen\\Downloads\\Deep River of Song - Big Brazos-20260926T110045Z-1-001\\"
        L"Deep River of Song - Big Brazos\\"
        L"Various - Deep River Of Song  Big Brazos - Texas Prison Recordings, 1933 & 1934.cue";
#ifdef _WIN64
    std::wstring dll_path = L"build\\x64\\in_cuesheet.dll";
    std::wstring wacup_dir = L"C:\\Program Files\\WACUP";
#else
    std::wstring dll_path = L"build\\x86\\in_cuesheet.dll";
    std::wstring wacup_dir = L"C:\\Program Files (x86)\\WACUP";
#endif

    if (argc >= 2) cue_path = argv[1];
    if (argc >= 3) dll_path = argv[2];
    if (argc >= 4) wacup_dir = argv[3];

    TestUnitParserAndUri();
    if (FileExistsW(cue_path)) {
        TestRealAlbumAndPlugin(cue_path, dll_path, wacup_dir);
    } else {
        std::printf("[WARN] Test album CUE not accessible: %ls\n", cue_path.c_str());
        ++g_failures;
    }

    if (g_failures == 0) {
        std::printf("\n=== ALL TESTS PASSED (0 failures) ===\n");
        return 0;
    } else {
        std::printf("\n=== TESTS FAILED (%d failures) ===\n", g_failures);
        return 1;
    }
}
