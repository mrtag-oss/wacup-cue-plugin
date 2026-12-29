#define UNICODE_INPUT_PLUGIN
#include "../sdk/Winamp/in2.h"
#include "../sdk/Winamp/wa_ipc.h"

#include "../src/album_art_core.h"
#include "../src/album_sync.h"
#include "../src/audio_source.h"
#include "../src/cue_album_art.h"
#include "../src/cue_parser.h"
#include "../src/wasabi_albumart.h"
#include "../src/flac_decoder.h"
#include "../src/mp3_decoder.h"
#include "../src/ogg_decoder.h"
#include "../src/opus_decoder.h"
#include "../src/wma_decoder.h"
#include "../src/wv_decoder.h"

#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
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
    std::atomic<int> open_calls{0};
    std::atomic<int> close_calls{0};
    std::atomic<int> write_calls{0};
    std::atomic<int64_t> nonzero_samples{0};
    std::atomic<int> hold_after_initial{0};

    void Reset() {
        opened = 0;
        paused = 0;
        bytes_written = 0;
        base_ms = 0;
        flush_count = 0;
        open_calls = 0;
        close_calls = 0;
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
    ++g_mock_out.open_calls;
    return 100;
}
void __cdecl MockClose() {
    g_mock_out.opened = 0;
    ++g_mock_out.close_calls;
}
int __cdecl MockWrite(char* buf, int len) {
    g_mock_out.bytes_written += len;
    ++g_mock_out.write_calls;
    if (buf && g_mock_out.bps == 16 && len >= 2) {
        const int16_t* s = reinterpret_cast<const int16_t*>(buf);
        int cnt = len / 2;
        int64_t nz = 0;
        for (int i = 0; i < cnt; ++i) {
            if (s[i] != 0) ++nz;
        }
        g_mock_out.nonzero_samples += nz;
    } else if (buf && g_mock_out.bps == 24 && len >= 3) {
        const uint8_t* p = reinterpret_cast<const uint8_t*>(buf);
        int cnt = len / 3;
        int64_t nz = 0;
        for (int i = 0; i < cnt; ++i) {
            if (p[0] | p[1] | p[2]) ++nz;
            p += 3;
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
#ifndef _WIN64
void __cdecl StubVSAAddPCMData(void*, int, int, int) {}
void __cdecl StubVSASetInfo(int, int) {}
#endif
int __cdecl StubDspIsActive() { return 0; }
int __cdecl StubDspDoSamples(short int*, int n, int, int, int) { return n; }
void __cdecl StubSetInfo(int, int, int, int) {}

std::atomic<int> g_eof_received{0};
std::vector<std::wstring> g_mock_playlist;
int g_mock_list_pos = 0;
int g_mock_shuffle = 0;
int g_mock_manual_advance = 0;
int g_mock_is_playing = 0;

LRESULT CALLBACK MockMainWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_USER + 2) { // WM_WA_MPEG_EOF
        ++g_eof_received;
        return 0;
    }
    if (msg == WM_WA_IPC) {
        switch (lParam) {
        case IPC_ISPLAYING:
            return g_mock_is_playing;
        case IPC_GETLISTLENGTH:
            return static_cast<LRESULT>(g_mock_playlist.size());
        case IPC_GETLISTPOS:
            return g_mock_list_pos;
        case IPC_GET_SHUFFLE:
            return g_mock_shuffle;
        case IPC_GET_MANUALPLADVANCE:
            return g_mock_manual_advance;
        case IPC_GETPLAYLISTFILEW: {
            int idx = static_cast<int>(wParam);
            if (idx >= 0 && idx < static_cast<int>(g_mock_playlist.size())) {
                return reinterpret_cast<LRESULT>(g_mock_playlist[static_cast<size_t>(idx)].c_str());
            }
            return 0;
        }
        default:
            break;
        }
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

    // Inner quotes & unquoted multi-word values in TITLE / PERFORMER / SONGWRITER
    const std::wstring quotes_cue =
        L"PERFORMER \"James \"Iron Head\" Baker\"\r\n"
        L"TITLE Unquoted Multi Word Album\r\n"
        L"SONGWRITER John \"The Boss\" Doe\r\n"
        L"FILE \"image.wav\" WAVE\r\n"
        L"  TRACK 01 AUDIO\r\n"
        L"    TITLE \"Ain't \"That\" 100%\"\r\n"
        L"    PERFORMER \"James \"Iron Head\" Baker\"\r\n"
        L"    INDEX 01 00:00:00\r\n"
        L"  TRACK 02 AUDIO\r\n"
        L"    TITLE Unquoted Second Track\r\n"
        L"    PERFORMER Pink Floyd Tribute\r\n"
        L"    INDEX 01 01:00:00\r\n";
    CueSheet qsheet;
    CHECK(ParseCueText(quotes_cue, L"C:\\Music\\Quotes.cue", qsheet), "ParseCueText with inner quotes & unquoted multi-word");
    CHECK(qsheet.title == L"Unquoted Multi Word Album", "Unquoted multi-word album TITLE preserved");
    CHECK(qsheet.performer == L"James \"Iron Head\" Baker", "Inner-quoted album PERFORMER preserved");
    CHECK(qsheet.songwriter == L"John \"The Boss\" Doe", "Unquoted multi-word SONGWRITER preserved");
    CHECK(qsheet.tracks.size() == 2, "Quotes CUE has 2 tracks");
    if (qsheet.tracks.size() == 2) {
        CHECK(qsheet.tracks[0].title == L"Ain't \"That\" 100%", "Inner-quoted track TITLE preserved");
        CHECK(qsheet.tracks[0].performer == L"James \"Iron Head\" Baker", "Inner-quoted track PERFORMER preserved");
        CHECK(qsheet.tracks[1].title == L"Unquoted Second Track", "Unquoted multi-word track TITLE preserved");
        CHECK(qsheet.tracks[1].performer == L"Pink Floyd Tribute", "Unquoted multi-word track PERFORMER preserved");
    }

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
    bool is_wma = IsWmaExtension(audio_ext);
    bool is_wv = IsWvExtension(audio_ext);
    bool is_lossy = is_mp3 || is_ogg || is_opus || is_wma;
    if (is_mp3) {
        CHECK(EnsureMpg123Loaded(wacup_dir), "Load WACUP mpg123.dll");
    } else if (is_ogg) {
        CHECK(EnsureLibVorbisLoaded(wacup_dir), "Load WACUP libvorbis.dll");
    } else if (is_opus) {
        CHECK(EnsureLibOpusLoaded(wacup_dir), "Load WACUP libopus.dll");
    } else if (is_tak) {
        CHECK(EnsureTakDecoLibLoaded(GetDirectoryOfPath(dll_path)), "Load tak_deco_lib.dll");
    } else if (is_wma) {
        CHECK(EnsureMfLoaded(), "Load Windows Media Foundation");
    } else if (!is_wav && !is_tta && !is_wv) {
        CHECK(EnsureLibFlacLoaded(wacup_dir), "Load WACUP libflac.dll");
    }

    const uint32_t expected_srate = is_opus ? 48000u : 44100u;
    const int64_t samples_per_sector = is_opus ? 640LL : 588LL;

    AudioFormatInfo audio_info;
    CHECK(ProbeAudioFile(sheet.files[0], audio_info), "ProbeAudioFile succeeds");
    CHECK(audio_info.sample_rate == expected_srate, "Audio sample rate matches expected");
    CHECK(audio_info.channels == 2, "Audio channels == 2");
    CHECK(audio_info.bits_per_sample == 16 || (is_wma && audio_info.bits_per_sample == 24),
          "Audio bits per sample == 16 (or 24 for WMA Pro)");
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
    typedef intptr_t (__cdecl *ExtOpenWFn)(const wchar_t*, intptr_t*, int*, int*, int*);
    typedef intptr_t (__cdecl *ExtGetDataFn)(intptr_t, char*, size_t, int*);
    typedef int (__cdecl *ExtSetTimeFn)(intptr_t, int);
    typedef void (__cdecl *ExtCloseFn)(intptr_t);

    auto fn_getmod = reinterpret_cast<GetInModFn>(GetProcAddress(hDll, "winampGetInModule2"));
    auto fn_extinfo = reinterpret_cast<GetExtInfoWFn>(GetProcAddress(hDll, "winampGetExtendedFileInfoW"));
    auto fn_open = reinterpret_cast<ExtOpenWFn>(GetProcAddress(hDll, "winampGetExtendedRead_openW"));
    auto fn_open_float = reinterpret_cast<ExtOpenWFn>(GetProcAddress(hDll, "winampGetExtendedRead_openW_float"));
    auto fn_getdata = reinterpret_cast<ExtGetDataFn>(GetProcAddress(hDll, "winampGetExtendedRead_getData"));
    auto fn_settime = reinterpret_cast<ExtSetTimeFn>(GetProcAddress(hDll, "winampGetExtendedRead_setTime"));
    auto fn_close = reinterpret_cast<ExtCloseFn>(GetProcAddress(hDll, "winampGetExtendedRead_close"));

    CHECK(fn_getmod != nullptr, "Export winampGetInModule2");
    CHECK(fn_extinfo != nullptr, "Export winampGetExtendedFileInfoW");
    CHECK(fn_open != nullptr, "Export winampGetExtendedRead_openW");
    CHECK(fn_open_float != nullptr, "Export winampGetExtendedRead_openW_float");
    CHECK(fn_getdata != nullptr, "Export winampGetExtendedRead_getData");
    CHECK(fn_settime != nullptr, "Export winampGetExtendedRead_setTime");
    CHECK(fn_close != nullptr, "Export winampGetExtendedRead_close");

    In_Module* mod = fn_getmod();
    CHECK(mod != nullptr, "winampGetInModule2() non-null");
    CHECK(mod->version == static_cast<int>(IN_VER_RET), "In_Module version == IN_VER_RET");
    CHECK(mod->is_seekable == 1, "is_seekable == 1");
    CHECK(mod->UsesOutputPlug == IN_MODULE_FLAG_USES_OUTPUT_PLUGIN, "UsesOutputPlug flag set");
#ifdef _WIN64
    CHECK(std::wcscmp(reinterpret_cast<const wchar_t*>(mod->FileExtensions), L"CUE") == 0,
          "FileExtensions starts with UTF-16LE 'CUE' on WACUP x64");
#else
    CHECK(std::strcmp(mod->FileExtensions, "CUE") == 0, "FileExtensions starts with narrow 'CUE'");
#endif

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
#ifndef _WIN64
    mod->VSAAddPCMData = StubVSAAddPCMData;
    mod->VSASetInfo = StubVSASetInfo;
#endif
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
        intptr_t size = -1;
        int bps = 16, nch = 0, srate = 0;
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
        if (is_wma && trk_num == 20) {
            // ASF MF_PD_DURATION has 1 ms header precision while actual stream decodes to true EOF.
            CHECK(std::llabs(total_read - expected_bytes) <= static_cast<int64_t>(expected_srate / 10) * 4LL,
                  "WMA last track decoded byte count within 100ms of ASF header duration");
        } else {
            CHECK(total_read == expected_bytes, "Decoded byte count matches TOC to the EXACT sample");
        }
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
        if (is_wma && trk_num == 20) {
            CHECK(std::llabs(rem_read - expected_rem_bytes) <= static_cast<int64_t>(expected_srate / 10) * 4LL,
                  "WMA last track post-seek remaining bytes within 100ms of ASF header");
        } else {
            CHECK(rem_read == expected_rem_bytes, "Post-seek remaining bytes exact to the single sample");
        }

        fn_close(h);
    }

    // [Test 4b] Verify winampGetExtendedRead_openW_float matches int16 PCM sample-for-sample
    std::printf("[Test 4b] Verifying winampGetExtendedRead_openW_float on Track 02...\n");
    if (fn_open_float) {
        std::wstring trk2_uri_f = MakeCueTrackUri(cue_path, 2);
        intptr_t fsize = -1;
        int fbps = 0, fnch = 0, fsrate = 0;
        intptr_t hf = fn_open_float(trk2_uri_f.c_str(), &fsize, &fbps, &fnch, &fsrate);
        CHECK(hf != 0, "ExtendedRead_openW_float succeeds");
        CHECK(fbps == 32 && fnch == 2 && static_cast<uint32_t>(fsrate) == expected_srate,
              "ExtendedRead_openW_float returns 32-bit float format");
        int64_t exp_float_bytes = expected_track_samples[1] * 8LL;
        CHECK(fsize == exp_float_bytes, "ExtendedRead_openW_float reported exact float32 byte size");

        intptr_t isize = -1;
        int ibps = 16, inch = 0, israte = 0;
        intptr_t hi = fn_open(trk2_uri_f.c_str(), &isize, &ibps, &inch, &israte);
        CHECK(hi != 0, "ExtendedRead_openW companion succeeds");

        std::vector<char> fbuf(16384), ibuf(8192);
        int kill = 0;
        int64_t total_fbytes = 0;
        double max_abs_diff = 0.0;
        double f_sum_sq = 0.0;
        bool out_of_range = false;
        while (true) {
            intptr_t fg = fn_getdata(hf, fbuf.data(), fbuf.size(), &kill);
            if (fg <= 0) break;
            size_t samples_read = static_cast<size_t>(fg) / sizeof(float);
            size_t need_ibytes = samples_read * sizeof(int16_t);
            size_t ig_total = 0;
            while (ig_total < need_ibytes) {
                intptr_t ig = fn_getdata(hi, ibuf.data() + ig_total, need_ibytes - ig_total, &kill);
                if (ig <= 0) break;
                ig_total += static_cast<size_t>(ig);
            }
            CHECK(ig_total == need_ibytes, "Float and int16 chunks stay aligned");
            for (size_t s = 0; s < samples_read && (s * 2 + 1) < ig_total; ++s) {
                float fv = 0.0f;
                std::memcpy(&fv, fbuf.data() + s * sizeof(float), sizeof(float));
                if (fv < -1.0001f || fv > 1.0001f) out_of_range = true;
                int16_t iv = 0;
                std::memcpy(&iv, ibuf.data() + s * sizeof(int16_t), sizeof(int16_t));
                double diff = std::fabs(static_cast<double>(fv) - (static_cast<double>(iv) / 32768.0));
                if (diff > max_abs_diff) max_abs_diff = diff;
                f_sum_sq += static_cast<double>(fv) * static_cast<double>(fv);
            }
            total_fbytes += fg;
        }
        double f_rms = std::sqrt(f_sum_sq / (total_fbytes / 4.0));
        std::printf("  Track 02 float32: %lld / %lld bytes, RMS=%.4f, max_diff=%.2e\n",
                    static_cast<long long>(total_fbytes), static_cast<long long>(exp_float_bytes), f_rms, max_abs_diff);
        CHECK(total_fbytes == exp_float_bytes, "ExtendedRead_openW_float decoded exact byte count");
        CHECK(!out_of_range, "All float32 samples within [-1.0, 1.0]");
        const double float_tol = (audio_info.bits_per_sample > 16) ? (1.0 / 32768.0 + 1e-6) : 1e-6;
        CHECK(max_abs_diff < float_tol, "Float32 samples match int16/32768.0 within tolerance");

        int mid_ms = static_cast<int>(SamplesToMs(expected_track_samples[1], expected_srate) / 2);
        CHECK(fn_settime(hf, mid_ms) == 1, "ExtendedRead_openW_float setTime(midpoint) succeeds");
        int64_t rem_fbytes = 0;
        while (true) {
            intptr_t fg = fn_getdata(hf, fbuf.data(), fbuf.size(), &kill);
            if (fg <= 0) break;
            rem_fbytes += fg;
        }
        int64_t exp_rem_fbytes = (expected_track_samples[1] - MsToSamples(mid_ms, expected_srate)) * 8LL;
        CHECK(rem_fbytes == exp_rem_fbytes, "ExtendedRead_openW_float post-seek remaining bytes exact");

        fn_close(hi);
        fn_close(hf);
    }

    // [Test 4c] Verify AudioTrackSource::ContinueTrack sample-exact gapless continuation (Track 01 -> Track 02)
    std::printf("[Test 4c] Verifying AudioTrackSource::ContinueTrack gapless boundary (Track 01 -> Track 02)...\n");
    {
        AudioTrackSource cont_src;
        CHECK(cont_src.Open(sheet, sheet.tracks[0], false, 16), "Open Track 01 for gapless test");
        std::vector<uint8_t> tmp_buf(16384);
        int64_t t1_bytes = 0;
        while (true) {
            int g = cont_src.ReadPcm(tmp_buf.data(), tmp_buf.size());
            if (g <= 0) break;
            t1_bytes += g;
        }
        CHECK(t1_bytes == expected_track_samples[0] * 4LL, "Track 01 decoded exact samples before ContinueTrack");
        CHECK(!cont_src.ContinueTrack(sheet, sheet.tracks[4], false),
              "ContinueTrack rejects non-contiguous Track 05");
        CHECK(cont_src.ContinueTrack(sheet, sheet.tracks[1], false),
              "ContinueTrack succeeds for contiguous Track 01 -> Track 02");
        CHECK(cont_src.TotalTrackSamples() == expected_track_samples[1],
              "ContinueTrack updated TrackSamples to Track 02");

        std::vector<uint8_t> gapless_t2;
        gapless_t2.reserve(static_cast<size_t>(expected_track_samples[1] * 4LL));
        while (true) {
            int g = cont_src.ReadPcm(tmp_buf.data(), tmp_buf.size());
            if (g <= 0) break;
            gapless_t2.insert(gapless_t2.end(), tmp_buf.data(), tmp_buf.data() + g);
        }
        CHECK(static_cast<int64_t>(gapless_t2.size()) == expected_track_samples[1] * 4LL,
              "Gapless-continued Track 02 decoded exact byte count");

        // Compare against freshly opened Track 02
        AudioTrackSource fresh_src;
        CHECK(fresh_src.Open(sheet, sheet.tracks[1], false, 16), "Open Track 02 freshly for comparison");
        std::vector<uint8_t> fresh_t2;
        fresh_t2.reserve(static_cast<size_t>(expected_track_samples[1] * 4LL));
        while (true) {
            int g = fresh_src.ReadPcm(tmp_buf.data(), tmp_buf.size());
            if (g <= 0) break;
            fresh_t2.insert(fresh_t2.end(), tmp_buf.data(), tmp_buf.data() + g);
        }
        CHECK(gapless_t2.size() == fresh_t2.size(), "Gapless vs fresh Track 02 have identical byte length");
        if (!is_lossy) {
            bool exact_match = (gapless_t2 == fresh_t2);
            CHECK(exact_match, "Lossless gapless Track 02 is 100% BIT-FOR-BIT identical to fresh Track 02");
        } else {
            // Lossy formats (MP3/OGG/Opus) preserve continuous MDCT state across gapless boundary;
            // verify RMS matches closely and audio is non-silent.
            auto calc_rms = [](const std::vector<uint8_t>& b) {
                const int16_t* s = reinterpret_cast<const int16_t*>(b.data());
                size_t n = b.size() / 2;
                double sq = 0.0;
                for (size_t i = 0; i < n; ++i) {
                    double v = s[i] / 32768.0;
                    sq += v * v;
                }
                return n ? std::sqrt(sq / static_cast<double>(n)) : 0.0;
            };
            double r_gap = calc_rms(gapless_t2);
            double r_fresh = calc_rms(fresh_t2);
            std::printf("  Lossy gapless Track 02 RMS=%.5f vs fresh RMS=%.5f\n", r_gap, r_fresh);
            CHECK(std::fabs(r_gap - r_fresh) < 0.002 && r_gap > 0.005,
                  "Lossy gapless Track 02 RMS matches fresh decode");
        }
        cont_src.Close();
        fresh_src.Close();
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
#ifdef _WIN64
    mod->Pause(1);
    CHECK(mod->IsPaused() == 1, "IsPaused() == 1");
    mod->Pause(0);
    CHECK(mod->IsPaused() == 0, "IsPaused() == 0");
#else
    mod->Pause();
    CHECK(mod->IsPaused() == 1, "IsPaused() == 1");
    mod->UnPause();
    CHECK(mod->IsPaused() == 0, "IsPaused() == 0");
#endif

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

    // [Test 5b] End-to-end In_Module gapless handoff: Track 01 natural EOF -> Stop() -> Play(Track 02)
    std::printf("[Test 5b] End-to-end In_Module gapless handoff (Track 01 -> Track 02) & safety guards...\n");
    {
        auto pump_until = [&](DWORD max_ms, auto&& pred) {
            DWORD t_start = GetTickCount();
            while (!pred() && (GetTickCount() - t_start) < max_ms) {
                MSG msg;
                while (PeekMessageW(&msg, hMockWnd, 0, 0, PM_REMOVE)) {
                    TranslateMessage(&msg);
                    DispatchMessageW(&msg);
                }
                Sleep(10);
            }
        };

        std::wstring trk1_uri = MakeCueTrackUri(cue_path, 1);
        std::wstring trk2_uri_g = MakeCueTrackUri(cue_path, 2);

        // Scenario A: contiguous Track 01 -> Track 02 in playlist -> outMod kept open, zero reopen!
        g_mock_playlist = {trk1_uri, trk2_uri_g};
        g_mock_list_pos = 0;
        g_mock_shuffle = 0;
        g_mock_manual_advance = 0;
        g_mock_is_playing = 1;
        g_mock_out.Reset();
        g_eof_received = 0;

        CHECK(mod->Play(trk1_uri.c_str()) == 0, "Gapless Play(Track 01) returns 0");
        CHECK(g_mock_out.open_calls.load() == 1, "Initial open_calls == 1");
        mod->SetOutputTime(mod->GetLength() - 400);
        pump_until(5000, [&] { return g_eof_received.load() >= 1; });
        CHECK(g_eof_received.load() == 1, "Track 01 reached natural WM_WA_MPEG_EOF");

        mod->Stop();
        CHECK(g_mock_out.opened.load() == 1 && g_mock_out.close_calls.load() == 0,
              "Stop() deferred outMod->Close() for contiguous Track 02");

        g_mock_list_pos = 1;
        g_eof_received = 0;
        g_mock_out.write_calls = 0;
        g_mock_out.hold_after_initial = 1;
        CHECK(mod->Play(trk2_uri_g.c_str()) == 0, "Gapless Play(Track 02) returns 0");
        CHECK(g_mock_out.open_calls.load() == 1 && g_mock_out.close_calls.load() == 0,
              "Gapless handoff reused open outMod (open_calls == 1, close_calls == 0)");
        CHECK(mod->GetLength() == CueFramesToMs(expected_len_sectors[1]),
              "Gapless Track 02 GetLength() matches Track 02 duration");

        // Verify relative GetOutputTime() starts near 0 on Track 02 even though outMod kept running,
        // and verify seeking during gapless Track 02 resets base offset cleanly.
        Sleep(40);
        int rel_t2 = mod->GetOutputTime();
        CHECK(rel_t2 >= 0 && rel_t2 <= 2000, "Gapless Track 02 GetOutputTime() starts near 0");

        int prev_flushes = g_mock_out.flush_count.load();
        mod->SetOutputTime(10000);
        pump_until(1000, [&] { return g_mock_out.flush_count.load() > prev_flushes; });
        CHECK(g_mock_out.flush_count.load() > prev_flushes, "Seek during gapless Track 02 flushed outMod");
        CHECK(mod->GetOutputTime() >= 9900, "Seek during gapless Track 02 landed >= 10000 ms");
        g_mock_out.hold_after_initial = 0;

        // Manual stop while playing must close outMod IMMEDIATELY
        g_mock_is_playing = 0;
        mod->Stop();
        CHECK(g_mock_out.opened.load() == 0 && g_mock_out.close_calls.load() == 1,
              "Manual Stop() closed outMod immediately");

        // Scenario B: deferred stop safety timer closes outMod automatically if no Play() follows
        g_mock_playlist = {trk1_uri, trk2_uri_g};
        g_mock_list_pos = 0;
        g_mock_is_playing = 1;
        g_mock_out.Reset();
        g_eof_received = 0;
        CHECK(mod->Play(trk1_uri.c_str()) == 0, "Timer test Play(Track 01) returns 0");
        mod->SetOutputTime(mod->GetLength() - 300);
        pump_until(5000, [&] { return g_eof_received.load() >= 1; });
        g_mock_is_playing = 0;
        mod->Stop();
        CHECK(g_mock_out.opened.load() == 1, "Deferred stop armed before timer");
        pump_until(1000, [&] { return g_mock_out.opened.load() == 0; });
        CHECK(g_mock_out.opened.load() == 0 && g_mock_out.close_calls.load() == 1,
              "Deferred stop fallback timer closed outMod cleanly");

        // Scenario C: next track is a non-CUE file -> Stop() closes outMod IMMEDIATELY (never defers!)
        g_mock_playlist = {trk1_uri, L"C:\\Music\\other_song.mp3"};
        g_mock_list_pos = 0;
        g_mock_is_playing = 1;
        g_mock_out.Reset();
        g_eof_received = 0;
        CHECK(mod->Play(trk1_uri.c_str()) == 0, "Non-CUE next test Play(Track 01) returns 0");
        mod->SetOutputTime(mod->GetLength() - 300);
        pump_until(5000, [&] { return g_eof_received.load() >= 1; });
        mod->Stop();
        CHECK(g_mock_out.opened.load() == 0 && g_mock_out.close_calls.load() == 1,
              "Non-CUE next track closed outMod immediately without deferral");

        g_mock_playlist.clear();
    }

    mod->Quit();
    DestroyWindow(hMockWnd);
    FreeLibrary(hDll);
}

void TestAlbumDedupAndSync() {
    std::printf("[Test 1b] Standalone album track cross-format dedup & sorting...\n");

    auto make_rec = [](const wchar_t* fn, const wchar_t* title, const wchar_t* artist,
                       const wchar_t* album, const wchar_t* aa, int disc, int track, int len,
                       int64_t lastplay, size_t idx) {
        LibraryTrackMeta m;
        m.filename = fn;
        m.filename_norm = NormalizePathForCompare(fn);
        m.title = title;
        m.artist = artist;
        m.album = album;
        m.albumartist = aa;
        m.disc = disc;
        m.track = track;
        m.length = len;
        m.type = 0;
        m.lastplay = lastplay;
        m.lastupd = lastplay;
        m.filetime = lastplay;
        m.original_index = idx;
        return m;
    };

    const wchar_t* kAlb = L"Deep River of Song: Big Brazos: Texas Prison Recordings, 1933 and 1934";
    std::vector<LibraryTrackMeta> recs = {
        make_rec(L"C:\\Music\\Flac\\01. Cane.flac", L"Ain't No More Cane on the Brazos",
                 L"Ernest Williams and Group", kAlb, L"Various Artists", 1, 1, 170, 1000, 0),
        make_rec(L"C:\\Music\\Mp3\\01. Cane.mp3", L"Ain't No More Cane on the Brazos",
                 L"Ernest Williams and Group", kAlb, L"Various Artists", 1, 1, 170, 2000, 1),
        make_rec(L"C:\\Music\\Mp3\\02. Black Betty.mp3", L"Black Betty",
                 L"James \u201CIron Head\u201D Baker", kAlb, L"Various Artists", 1, 2, 87, 1500, 2),
        make_rec(L"C:\\Music\\Flac\\02. Black Betty.flac", L"Black Betty",
                 L"James \"Iron Head\" Baker", kAlb, L"Various Artists", 1, 2, 87, 1200, 3),
        // Multi-disc same title/track must NEVER collide
        make_rec(L"C:\\Music\\Disc1\\01. Intro.flac", L"Intro", L"Artist A", L"Double Album", L"Artist A", 1, 1, 60, 100, 4),
        make_rec(L"C:\\Music\\Disc2\\01. Intro.mp3", L"Intro", L"Artist A", L"Double Album", L"Artist A", 2, 1, 60, 200, 5),
        // Different track numbers with same title must NEVER collide
        make_rec(L"C:\\Music\\Single\\01. Interlude.flac", L"Interlude", L"Artist B", L"One Album", L"Artist B", 1, 1, 30, 100, 6),
        make_rec(L"C:\\Music\\Single\\09. Interlude.mp3", L"Interlude", L"Artist B", L"One Album", L"Artist B", 1, 9, 30, 200, 7),
        // Unrelated artists sharing generic album title must NEVER collide
        make_rec(L"C:\\Music\\Queen\\01. Track.flac", L"Same Name", L"Queen", L"Greatest Hits", L"", 1, 1, 200, 100, 8),
        make_rec(L"C:\\Music\\ABBA\\01. Track.mp3", L"Same Name", L"ABBA", L"Greatest Hits", L"", 1, 1, 200, 200, 9),
        // WAV with missing track/disc tag matches FLAC by title+album+duration across formats
        make_rec(L"C:\\Music\\Wav\\03. Rattler.wav", L"Old Rattler", L"Moses Platt", kAlb, L"", -1, -1, 203, 3000, 10),
        make_rec(L"C:\\Music\\Flac\\03. Rattler.flac", L"Old Rattler", L"Moses Platt", kAlb, L"Various Artists", 1, 3, 204, 2500, 11),
        // Single-file full-album image carrying a track tag (57 min) must NEVER collide with a 2-min split track
        make_rec(L"C:\\Music\\FullImg\\FullAlbum.flac", L"Black Betty", L"James \"Iron Head\" Baker", kAlb, L"Various Artists", 1, 2, 3432, 9999, 12),
    };

    // Case 1: Startup reconcile (no preferred path) -> higher lastplay wins in every duplicate cluster
    auto d1 = FindDuplicateStandaloneTracksToRemove(recs, L"");
    CHECK(d1.filenames_to_remove.size() == 3, "Startup dedup finds exactly 3 cross-format duplicates");
    CHECK(d1.removed_norm_set.count(NormalizePathForCompare(L"C:\\Music\\FullImg\\FullAlbum.flac")) == 0,
          "57-min single-file album image with track=2 is NOT collided with 87-sec split track");
    CHECK(d1.removed_norm_set.count(NormalizePathForCompare(L"C:\\Music\\Flac\\01. Cane.flac")) == 1,
          "Older lastplay 01.flac removed");
    CHECK(d1.removed_norm_set.count(NormalizePathForCompare(L"C:\\Music\\Flac\\02. Black Betty.flac")) == 1,
          "Smart-quote artist 02.flac removed in favor of newer 02.mp3");
    CHECK(d1.removed_norm_set.count(NormalizePathForCompare(L"C:\\Music\\Flac\\03. Rattler.flac")) == 1,
          "Untagged-trackno WAV with newer lastplay supersedes older FLAC");
    CHECK(d1.removed_norm_set.count(NormalizePathForCompare(L"C:\\Music\\Disc1\\01. Intro.flac")) == 0,
          "Disc 1 vs Disc 2 preserved");
    CHECK(d1.removed_norm_set.count(NormalizePathForCompare(L"C:\\Music\\Single\\01. Interlude.flac")) == 0,
          "Track 1 vs Track 9 preserved");
    CHECK(d1.removed_norm_set.count(NormalizePathForCompare(L"C:\\Music\\Queen\\01. Track.flac")) == 0,
          "Different artists with same album name preserved");

    // Case 2: Preferred just-played path overrides older lastplay
    std::wstring pref = NormalizePathForCompare(L"C:\\Music\\Flac\\01. Cane.flac");
    auto d2 = FindDuplicateStandaloneTracksToRemove(recs, pref);
    CHECK(d2.removed_norm_set.count(NormalizePathForCompare(L"C:\\Music\\Mp3\\01. Cane.mp3")) == 1,
          "Preferred just-played 01.flac supersedes newer-lastplay 01.mp3");
    CHECK(d2.removed_norm_set.count(pref) == 0, "Preferred 01.flac is preserved");

    // Case 3: CollectSortedAlbumTracks excludes removed duplicates & sorts cleanly
    auto sorted = CollectSortedAlbumTracks(recs, recs[1], d1.removed_norm_set);
    CHECK(sorted.size() == 4, "Album Big Brazos has 4 unique tracks after dedup (3 split + 1 full-image)");
    if (sorted.size() == 4) {
        CHECK(sorted[0].track == 1 && sorted[1].track == 2 && sorted[3].filename == L"C:\\Music\\Wav\\03. Rattler.wav",
              "Disc-1 tracks sort before untagged trackno and strictly in track order");
    }
    // Check explicit numbered multi-format album sorting
    std::vector<LibraryTrackMeta> numbered = {
        make_rec(L"C:\\Alb\\03. C.mp3", L"C", L"Art", kAlb, L"Various Artists", 1, 3, 120, 10, 0),
        make_rec(L"C:\\Alb\\01. A.flac", L"A", L"Art", kAlb, L"Various Artists", 1, 1, 170, 20, 1),
        make_rec(L"C:\\Alb\\02. B.mp3", L"B", L"Art", kAlb, L"Various Artists", 1, 2, 87, 30, 2),
        make_rec(L"C:\\Other\\01. X.mp3", L"X", L"Other", L"Other Album", L"Other", 1, 1, 90, 40, 3),
    };
    auto s2 = CollectSortedAlbumTracks(numbered, numbered[2], {});
    CHECK(s2.size() == 3, "CollectSortedAlbumTracks collects only matching album tracks");
    if (s2.size() == 3) {
        CHECK(s2[0].track == 1 && s2[1].track == 2 && s2[2].track == 3,
              "Album tracks sorted strictly by track number across mixed formats");
    }
}

void TestLegacyCodepageDetection() {
    std::printf("[Test 1b] Legacy CUE codepage auto-detection (CP1251, KOI8-R, CP866, CP1252, UTF-8, UTF-16)...\n");

    auto encode_cp = [](UINT cp, const std::wstring& w) -> std::vector<uint8_t> {
        int n = WideCharToMultiByte(cp, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        if (n <= 0) return {};
        std::vector<uint8_t> out(static_cast<size_t>(n));
        WideCharToMultiByte(cp, 0, w.data(), static_cast<int>(w.size()),
                            reinterpret_cast<char*>(out.data()), n, nullptr, nullptr);
        return out;
    };
    auto write_file = [](const std::wstring& path, const std::vector<uint8_t>& b) -> bool {
        HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        DWORD wr = 0;
        BOOL ok = WriteFile(h, b.data(), static_cast<DWORD>(b.size()), &wr, nullptr);
        CloseHandle(h);
        return ok && wr == b.size();
    };

    wchar_t tmp_dir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp_dir);
    std::wstring base = std::wstring(tmp_dir) + L"wacup_enc_test_";

    // 1. CP1251 CUE with pure-ASCII FILE name and pure-ASCII CUE path (tests pure statistical detection!)
    const std::wstring ru_cue_text =
        L"REM GENRE Pop\r\n"
        L"REM DATE 2011\r\n"
        L"PERFORMER \"\u0414\u0435\u043D\u0438\u0441 \u041C\u0430\u0439\u0434\u0430\u043D\u043E\u0432\"\r\n"
        L"TITLE \"\u0410\u0440\u0435\u043D\u0434\u043E\u0432\u0430\u043D\u043D\u044B\u0439 \u043C\u0438\u0440\"\r\n"
        L"FILE \"CDImage.flac\" WAVE\r\n"
        L"  TRACK 01 AUDIO\r\n"
        L"    TITLE \"\u041F\u0443\u043B\u044F\"\r\n"
        L"    PERFORMER \"\u0414\u0435\u043D\u0438\u0441 \u041C\u0430\u0439\u0434\u0430\u043D\u043E\u0432\"\r\n"
        L"    INDEX 01 00:00:00\r\n"
        L"  TRACK 02 AUDIO\r\n"
        L"    TITLE \"\u041D\u0438\u0447\u0435\u0433\u043E \u043D\u0435 \u0436\u0430\u043B\u044C\"\r\n"
        L"    INDEX 01 04:24:62\r\n";

    SetPreferredCueCodepage(0);
    std::wstring p1251 = base + L"cp1251.cue";
    CHECK(write_file(p1251, encode_cp(1251, ru_cue_text)), "Write CP1251 test CUE");
    CueSheet s1251;
    CHECK(ParseCueFile(p1251, s1251), "ParseCueFile(CP1251)");
    CHECK(s1251.performer == L"\u0414\u0435\u043D\u0438\u0441 \u041C\u0430\u0439\u0434\u0430\u043D\u043E\u0432",
          "CP1251 performer decoded as Cyrillic");
    CHECK(s1251.title == L"\u0410\u0440\u0435\u043D\u0434\u043E\u0432\u0430\u043D\u043D\u044B\u0439 \u043C\u0438\u0440",
          "CP1251 album title decoded as Cyrillic");
    CHECK(s1251.tracks.size() == 2 && s1251.tracks[0].title == L"\u041F\u0443\u043B\u044F",
          "CP1251 track 1 decoded as Cyrillic");
    DeleteFileW(p1251.c_str());

    // 2. KOI8-R CUE
    std::wstring pkoi = base + L"koi8r.cue";
    CHECK(write_file(pkoi, encode_cp(20866, ru_cue_text)), "Write KOI8-R test CUE");
    CueSheet skoi;
    CHECK(ParseCueFile(pkoi, skoi), "ParseCueFile(KOI8-R)");
    CHECK(skoi.performer == L"\u0414\u0435\u043D\u0438\u0441 \u041C\u0430\u0439\u0434\u0430\u043D\u043E\u0432",
          "KOI8-R performer decoded cleanly");
    DeleteFileW(pkoi.c_str());

    // 3. CP866 (DOS Cyrillic) CUE
    std::wstring p866 = base + L"cp866.cue";
    CHECK(write_file(p866, encode_cp(866, ru_cue_text)), "Write CP866 test CUE");
    CueSheet s866;
    CHECK(ParseCueFile(p866, s866), "ParseCueFile(CP866)");
    CHECK(s866.performer == L"\u0414\u0435\u043D\u0438\u0441 \u041C\u0430\u0439\u0434\u0430\u043D\u043E\u0432",
          "CP866 performer decoded cleanly");
    DeleteFileW(p866.c_str());

    // 4. CP1252 Western European CUE (must NOT false-positive as Cyrillic!)
    const std::wstring w1252_text =
        L"PERFORMER \"Bj\u00F6rk & \u00C9dith Piaf\"\r\n"
        L"TITLE \"Mot\u00F6rhead Caf\u00E9 \u2014 Se\u00F1or\"\r\n"
        L"FILE \"image.flac\" WAVE\r\n"
        L"  TRACK 01 AUDIO\r\n"
        L"    TITLE \"\u00DCber Gr\u00F6\u00DFe Na\u00EFve\"\r\n"
        L"    INDEX 01 00:00:00\r\n";
    std::wstring p1252 = base + L"cp1252.cue";
    CHECK(write_file(p1252, encode_cp(1252, w1252_text)), "Write CP1252 test CUE");
    CueSheet s1252;
    CHECK(ParseCueFile(p1252, s1252), "ParseCueFile(CP1252)");
    CHECK(s1252.performer == L"Bj\u00F6rk & \u00C9dith Piaf",
          "CP1252 Western European performer preserved accurately");
    CHECK(s1252.title == L"Mot\u00F6rhead Caf\u00E9 \u2014 Se\u00F1or",
          "CP1252 Western European title preserved accurately");
    DeleteFileW(p1252.c_str());

    // 5. UTF-8 without BOM
    std::wstring pu8 = base + L"utf8.cue";
    CHECK(write_file(pu8, encode_cp(CP_UTF8, ru_cue_text)), "Write UTF-8 test CUE");
    CueSheet su8;
    CHECK(ParseCueFile(pu8, su8), "ParseCueFile(UTF-8)");
    CHECK(su8.performer == L"\u0414\u0435\u043D\u0438\u0441 \u041C\u0430\u0439\u0434\u0430\u043D\u043E\u0432",
          "UTF-8 without BOM decoded cleanly");
    DeleteFileW(pu8.c_str());
}

std::vector<uint8_t> MakeTinyPng(uint32_t w, uint32_t h) {
    std::vector<uint8_t> p = {
        0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A,
        0x00, 0x00, 0x00, 0x0D, 'I', 'H', 'D', 'R',
        static_cast<uint8_t>((w >> 24) & 0xFF), static_cast<uint8_t>((w >> 16) & 0xFF),
        static_cast<uint8_t>((w >> 8) & 0xFF), static_cast<uint8_t>(w & 0xFF),
        static_cast<uint8_t>((h >> 24) & 0xFF), static_cast<uint8_t>((h >> 16) & 0xFF),
        static_cast<uint8_t>((h >> 8) & 0xFF), static_cast<uint8_t>(h & 0xFF),
        8, 2, 0, 0, 0, 0, 0, 0, 0
    };
    return p;
}

std::vector<uint8_t> MakeTinyJpeg(uint16_t w, uint16_t h) {
    return {
        0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x04, 0x00, 0x00,
        0xFF, 0xC0, 0x00, 0x0B, 0x08,
        static_cast<uint8_t>(h >> 8), static_cast<uint8_t>(h & 0xFF),
        static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(w & 0xFF),
        0x03, 0x01, 0x11, 0x00,
        0xFF, 0xD9
    };
}

std::string Base64EncodeTest(const std::vector<uint8_t>& in) {
    static constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < in.size(); i += 3) {
        uint32_t v = static_cast<uint32_t>(in[i]) << 16;
        if (i + 1 < in.size()) v |= static_cast<uint32_t>(in[i + 1]) << 8;
        if (i + 2 < in.size()) v |= static_cast<uint32_t>(in[i + 2]);
        out.push_back(kB64[(v >> 18) & 63]);
        out.push_back(kB64[(v >> 12) & 63]);
        out.push_back((i + 1 < in.size()) ? kB64[(v >> 6) & 63] : '=');
        out.push_back((i + 2 < in.size()) ? kB64[v & 63] : '=');
    }
    return out;
}

bool WriteBinaryFileTest(const std::wstring& path, const std::vector<uint8_t>& bytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    BOOL ok = bytes.empty() ? TRUE : WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &wr, nullptr);
    CloseHandle(h);
    return ok && wr == bytes.size();
}

void AppendBE32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>(x & 0xFF));
}

void AppendLE16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
}

void AppendLE32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
}

void AppendLE64(std::vector<uint8_t>& v, uint64_t x) {
    AppendLE32(v, static_cast<uint32_t>(x & 0xFFFFFFFFu));
    AppendLE32(v, static_cast<uint32_t>((x >> 32) & 0xFFFFFFFFu));
}

std::vector<uint8_t> BuildFlacPicturePayload(uint32_t pic_type, const std::string& mime,
                                             const std::vector<uint8_t>& img) {
    std::vector<uint8_t> p;
    AppendBE32(p, pic_type);
    AppendBE32(p, static_cast<uint32_t>(mime.size()));
    p.insert(p.end(), mime.begin(), mime.end());
    AppendBE32(p, 0); // desc len
    AppendBE32(p, 0); AppendBE32(p, 0); AppendBE32(p, 0); AppendBE32(p, 0);
    AppendBE32(p, static_cast<uint32_t>(img.size()));
    p.insert(p.end(), img.begin(), img.end());
    return p;
}

void TestAlbumArtAndWasabiAbi() {
    std::printf("\n[Test 5] Album art extraction, ranking, artcache SHA-1 & Wasabi ABI\n");

    // 1. Image format & dimension detection
    auto png_sq = MakeTinyPng(600, 600);
    auto jpg_sq = MakeTinyJpeg(1636, 1465);
    auto png_spread = MakeTinyPng(1446, 2869);
    albumart::ArtImageInfo info;
    CHECK(albumart::DetectImageFormatAndSize(png_sq.data(), png_sq.size(), info) &&
              info.ext == L"png" && info.width == 600 && info.height == 600 && info.IsNearSquare(),
          "PNG header & dimensions parsed");
    CHECK(albumart::DetectImageFormatAndSize(jpg_sq.data(), jpg_sq.size(), info) &&
              info.ext == L"jpg" && info.width == 1636 && info.height == 1465 && info.IsNearSquare(),
          "JPEG SOF0 header & dimensions parsed");
    CHECK(albumart::DetectImageFormatAndSize(png_spread.data(), png_spread.size(), info) &&
              info.ext == L"png" && info.width == 1446 && info.height == 2869 && !info.IsNearSquare(),
          "Booklet spread detected as non-square");

    // 2. Exact WACUP Plugins\artcache SHA-1 hash verification against live WACUP cache key
    const std::wstring ru_artist = L"\u0414\u0435\u043D\u0438\u0441 \u041C\u0430\u0439\u0434\u0430\u043D\u043E\u0432";
    const std::wstring ru_album = L"\u0410\u0440\u0435\u043D\u0434\u043E\u0432\u0430\u043D\u043D\u044B\u0439 \u043C\u0438\u0440";
    std::wstring hash = albumart::ComputeWacupArtCacheHash(ru_artist, ru_album);
    CHECK(hash == L"84b8c86f539602ea55d2ba494a93a1fbbbfd64fd",
          "WACUP artcache SHA-1(UTF16LE(artist+album)) matches live WACUP cache hash");

    // Setup temporary directory for synthetic tests
    wchar_t tmp_dir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp_dir);
    std::wstring root = std::wstring(tmp_dir) + L"wacup_art_unit_test_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(root.c_str(), nullptr);

    // 3a. Embedded FLAC PICTURE (back cover first, front cover second -> must pick front!)
    {
        std::vector<uint8_t> flac = {'f', 'L', 'a', 'C'};
        auto back_blk = BuildFlacPicturePayload(4, "image/png", png_spread);
        auto front_blk = BuildFlacPicturePayload(3, "image/jpeg", jpg_sq);
        flac.push_back(6); // non-last PICTURE
        flac.push_back(static_cast<uint8_t>((back_blk.size() >> 16) & 0xFF));
        flac.push_back(static_cast<uint8_t>((back_blk.size() >> 8) & 0xFF));
        flac.push_back(static_cast<uint8_t>(back_blk.size() & 0xFF));
        flac.insert(flac.end(), back_blk.begin(), back_blk.end());
        flac.push_back(0x80 | 6); // last PICTURE
        flac.push_back(static_cast<uint8_t>((front_blk.size() >> 16) & 0xFF));
        flac.push_back(static_cast<uint8_t>((front_blk.size() >> 8) & 0xFF));
        flac.push_back(static_cast<uint8_t>(front_blk.size() & 0xFF));
        flac.insert(flac.end(), front_blk.begin(), front_blk.end());
        std::wstring p = root + L"\\emb.flac";
        CHECK(WriteBinaryFileTest(p, flac), "Write synthetic FLAC");
        std::vector<uint8_t> out;
        albumart::ArtImageInfo oi;
        CHECK(albumart::ExtractEmbeddedArtwork(p, out, oi) && oi.ext == L"jpg" && out == jpg_sq,
              "FLAC embedded front cover extracted over back cover");
        DeleteFileW(p.c_str());
    }

    // 3b. Embedded ID3v2.3 APIC
    {
        std::vector<uint8_t> apic;
        apic.push_back(0); // ISO-8859-1
        const char* mime = "image/png";
        apic.insert(apic.end(), mime, mime + strlen(mime) + 1);
        apic.push_back(3); // Front cover
        apic.push_back(0); // empty description
        apic.insert(apic.end(), png_sq.begin(), png_sq.end());

        uint32_t tag_sz = 10u + static_cast<uint32_t>(apic.size());
        std::vector<uint8_t> mp3 = {'I', 'D', '3', 3, 0, 0,
            static_cast<uint8_t>((tag_sz >> 21) & 0x7F),
            static_cast<uint8_t>((tag_sz >> 14) & 0x7F),
            static_cast<uint8_t>((tag_sz >> 7) & 0x7F),
            static_cast<uint8_t>(tag_sz & 0x7F),
            'A', 'P', 'I', 'C'};
        AppendBE32(mp3, static_cast<uint32_t>(apic.size()));
        mp3.push_back(0); mp3.push_back(0);
        mp3.insert(mp3.end(), apic.begin(), apic.end());
        std::wstring p = root + L"\\emb.mp3";
        CHECK(WriteBinaryFileTest(p, mp3), "Write synthetic MP3");
        std::vector<uint8_t> out;
        albumart::ArtImageInfo oi;
        CHECK(albumart::ExtractEmbeddedArtwork(p, out, oi) && oi.ext == L"png" && out == png_sq,
              "ID3v2.3 APIC embedded artwork extracted");
        DeleteFileW(p.c_str());
    }

    // 3c. Embedded APEv2 Cover Art (Front) on .tak
    {
        std::vector<uint8_t> item_val;
        const char* desc = "cover.jpg";
        item_val.insert(item_val.end(), desc, desc + strlen(desc) + 1);
        item_val.insert(item_val.end(), jpg_sq.begin(), jpg_sq.end());

        std::vector<uint8_t> items;
        AppendLE32(items, static_cast<uint32_t>(item_val.size()));
        AppendLE32(items, 2u); // binary flag
        const char* key = "Cover Art (Front)";
        items.insert(items.end(), key, key + strlen(key) + 1);
        items.insert(items.end(), item_val.begin(), item_val.end());

        std::vector<uint8_t> tak = {'t', 'B', 'a', 'K', 0, 0, 0, 0};
        tak.insert(tak.end(), items.begin(), items.end());
        const char* sig = "APETAGEX";
        tak.insert(tak.end(), sig, sig + 8);
        AppendLE32(tak, 2000);
        AppendLE32(tak, static_cast<uint32_t>(items.size() + 32));
        AppendLE32(tak, 1);
        AppendLE32(tak, 0);
        AppendLE64(tak, 0);

        std::wstring p = root + L"\\emb.tak";
        CHECK(WriteBinaryFileTest(p, tak), "Write synthetic TAK");
        std::vector<uint8_t> out;
        albumart::ArtImageInfo oi;
        CHECK(albumart::ExtractEmbeddedArtwork(p, out, oi) && oi.ext == L"jpg" && out == jpg_sq,
              "APEv2 TAK embedded Cover Art (Front) extracted");
        DeleteFileW(p.c_str());
    }

    // 3d. Embedded Ogg Opus METADATA_BLOCK_PICTURE
    {
        auto pic_raw = BuildFlacPicturePayload(3, "image/png", png_sq);
        std::string comment = "METADATA_BLOCK_PICTURE=" + Base64EncodeTest(pic_raw);
        std::vector<uint8_t> pkt2 = {'O', 'p', 'u', 's', 'T', 'a', 'g', 's'};
        AppendLE32(pkt2, 4);
        pkt2.insert(pkt2.end(), {'t', 'e', 's', 't'});
        AppendLE32(pkt2, 1);
        AppendLE32(pkt2, static_cast<uint32_t>(comment.size()));
        pkt2.insert(pkt2.end(), comment.begin(), comment.end());

        std::vector<uint8_t> ogg;
        auto push_page = [&](const std::vector<uint8_t>& pkt) {
            ogg.insert(ogg.end(), {'O', 'g', 'g', 'S', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                                   1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
            std::vector<uint8_t> segs;
            size_t rem = pkt.size();
            while (rem >= 255) { segs.push_back(255); rem -= 255; }
            segs.push_back(static_cast<uint8_t>(rem));
            ogg.push_back(static_cast<uint8_t>(segs.size()));
            ogg.insert(ogg.end(), segs.begin(), segs.end());
            ogg.insert(ogg.end(), pkt.begin(), pkt.end());
        };
        push_page({'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 2});
        push_page(pkt2);

        std::wstring p = root + L"\\emb.opus";
        CHECK(WriteBinaryFileTest(p, ogg), "Write synthetic Opus");
        std::vector<uint8_t> out;
        albumart::ArtImageInfo oi;
        CHECK(albumart::ExtractEmbeddedArtwork(p, out, oi) && oi.ext == L"png" && out == png_sq,
              "Ogg Opus METADATA_BLOCK_PICTURE extracted");
        DeleteFileW(p.c_str());
    }

    // 3e. Embedded MP4 covr atom
    {
        auto wrap_atom = [](const char id[4], const std::vector<uint8_t>& payload) {
            std::vector<uint8_t> a;
            AppendBE32(a, static_cast<uint32_t>(8 + payload.size()));
            a.insert(a.end(), id, id + 4);
            a.insert(a.end(), payload.begin(), payload.end());
            return a;
        };
        std::vector<uint8_t> data_pay(8, 0);
        data_pay[3] = 13; // JPEG
        data_pay.insert(data_pay.end(), jpg_sq.begin(), jpg_sq.end());
        auto covr = wrap_atom("covr", wrap_atom("data", data_pay));
        auto ilst = wrap_atom("ilst", covr);
        std::vector<uint8_t> meta_pay(4, 0);
        meta_pay.insert(meta_pay.end(), ilst.begin(), ilst.end());
        auto mp4 = wrap_atom("moov", wrap_atom("udta", wrap_atom("meta", meta_pay)));

        std::wstring p = root + L"\\emb.m4a";
        CHECK(WriteBinaryFileTest(p, mp4), "Write synthetic M4A");
        std::vector<uint8_t> out;
        albumart::ArtImageInfo oi;
        CHECK(albumart::ExtractEmbeddedArtwork(p, out, oi) && oi.ext == L"jpg" && out == jpg_sq,
              "MP4/M4A covr atom extracted");
        DeleteFileW(p.c_str());
    }

    // 3f. Embedded ASF/WMA WM/Picture
    {
        std::vector<uint8_t> pic;
        pic.push_back(3); // Front cover
        AppendLE32(pic, static_cast<uint32_t>(png_sq.size()));
        const wchar_t* mime = L"image/png";
        for (size_t i = 0; i <= wcslen(mime); ++i) AppendLE16(pic, static_cast<uint16_t>(mime[i]));
        AppendLE16(pic, 0); // empty desc
        pic.insert(pic.end(), png_sq.begin(), png_sq.end());

        std::vector<uint8_t> ext_body;
        AppendLE16(ext_body, 1); // count
        const wchar_t* wname = L"WM/Picture";
        uint16_t name_bytes = static_cast<uint16_t>((wcslen(wname) + 1) * 2);
        AppendLE16(ext_body, name_bytes);
        for (size_t i = 0; i <= wcslen(wname); ++i) AppendLE16(ext_body, static_cast<uint16_t>(wname[i]));
        AppendLE16(ext_body, 1); // BYTE array
        AppendLE16(ext_body, static_cast<uint16_t>(pic.size()));
        ext_body.insert(ext_body.end(), pic.begin(), pic.end());

        static const uint8_t kGuidHdr[16] = {
            0x30,0x26,0xB2,0x75,0x8E,0x66,0xCF,0x11,0xA6,0xD9,0x00,0xAA,0x00,0x62,0xCE,0x6C};
        static const uint8_t kGuidExt[16] = {
            0x40,0xA4,0xD0,0xD2,0x07,0xE3,0xD2,0x11,0x97,0xF0,0x00,0xA0,0xC9,0x5E,0xA8,0x50};

        std::vector<uint8_t> wma;
        wma.insert(wma.end(), kGuidHdr, kGuidHdr + 16);
        AppendLE64(wma, 30 + 24 + ext_body.size());
        AppendLE32(wma, 1);
        wma.push_back(1); wma.push_back(2);
        wma.insert(wma.end(), kGuidExt, kGuidExt + 16);
        AppendLE64(wma, 24 + ext_body.size());
        wma.insert(wma.end(), ext_body.begin(), ext_body.end());

        std::wstring p = root + L"\\emb.wma";
        CHECK(WriteBinaryFileTest(p, wma), "Write synthetic WMA");
        std::vector<uint8_t> out;
        albumart::ArtImageInfo oi;
        CHECK(albumart::ExtractEmbeddedArtwork(p, out, oi) && oi.ext == L"png" && out == png_sq,
              "ASF/WMA WM/Picture extracted");
        DeleteFileW(p.c_str());
    }

    // 4. Subfolder + artcache priority (Tier A Cover\image01.jpg > Tier B artcache > Tier C Covers\booklet 1-40.png)
    {
        std::wstring ini_dir = root + L"\\ini";
        std::wstring artcache = ini_dir + L"\\Plugins\\artcache";
        CreateDirectoryW(ini_dir.c_str(), nullptr);
        CreateDirectoryW((ini_dir + L"\\Plugins").c_str(), nullptr);
        CreateDirectoryW(artcache.c_str(), nullptr);

        // Album A: Cover\image01.jpg (Tier A) vs artcache (Tier B) -> must pick Cover\image01.jpg!
        std::wstring alb_a = root + L"\\album_a";
        CreateDirectoryW(alb_a.c_str(), nullptr);
        CreateDirectoryW((alb_a + L"\\Cover").c_str(), nullptr);
        CHECK(WriteBinaryFileTest(alb_a + L"\\Cover\\image01.jpg", jpg_sq), "Write Cover\\image01.jpg");
        CHECK(WriteBinaryFileTest(artcache + L"\\" + hash + L".png", png_sq), "Write artcache entry");

        CueSheet sa;
        sa.cue_path = alb_a + L"\\album.cue";
        sa.performer = ru_artist;
        sa.album_artist = ru_artist;
        sa.title = ru_album;
        CueTrack ta; ta.number = 1; ta.performer = ru_artist; ta.audio_file = alb_a + L"\\missing.flac";
        sa.tracks.push_back(ta);

        ClearCueAlbumArtCache();
        std::vector<uint8_t> out;
        albumart::ArtImageInfo oi;
        CHECK(ResolveCueAlbumArt(sa, &sa.tracks[0], ini_dir, out, oi) && oi.ext == L"jpg" && out == jpg_sq,
              "Tier A Cover\\image01.jpg selected ahead of artcache");

        // Album B: Covers\booklet 1-40.png + CD.png + back.png + 0-byte negative artcache -> must pick booklet 1-40.png!
        std::wstring alb_b = root + L"\\album_b";
        CreateDirectoryW(alb_b.c_str(), nullptr);
        CreateDirectoryW((alb_b + L"\\Covers").c_str(), nullptr);
        CHECK(WriteBinaryFileTest(alb_b + L"\\Covers\\back.png", png_sq), "Write Covers\\back.png");
        CHECK(WriteBinaryFileTest(alb_b + L"\\Covers\\CD.png", png_sq), "Write Covers\\CD.png");
        CHECK(WriteBinaryFileTest(alb_b + L"\\Covers\\booklet 1-40.png", png_spread), "Write Covers\\booklet 1-40.png");
        std::wstring neg_hash = albumart::ComputeWacupArtCacheHash(L"Various", L"Big Brazos");
        CHECK(WriteBinaryFileTest(artcache + L"\\" + neg_hash + L".jpg", {}), "Write 0-byte negative artcache file");

        CueSheet sb;
        sb.cue_path = alb_b + L"\\album.cue";
        sb.performer = L"Various";
        sb.album_artist = L"Various";
        sb.title = L"Big Brazos";
        CueTrack tb; tb.number = 1; tb.performer = L"Various"; tb.audio_file = alb_b + L"\\missing.flac";
        sb.tracks.push_back(tb);

        ClearCueAlbumArtCache();
        CHECK(ResolveCueAlbumArt(sb, &sb.tracks[0], ini_dir, out, oi) && out == png_spread,
              "Tier C Covers\\booklet 1-40.png selected over CD/back and skips 0-byte artcache");

        // Now populate valid artcache for Album B -> Tier B artcache beats Tier C non-square spread!
        CHECK(WriteBinaryFileTest(artcache + L"\\" + neg_hash + L".jpg", jpg_sq), "Populate valid artcache");
        ClearCueAlbumArtCache();
        CHECK(ResolveCueAlbumArt(sb, &sb.tracks[0], ini_dir, out, oi) && out == jpg_sq,
              "Tier B artcache selected ahead of Tier C booklet spread");

        DeleteFileW((alb_a + L"\\Cover\\image01.jpg").c_str());
        RemoveDirectoryW((alb_a + L"\\Cover").c_str());
        RemoveDirectoryW(alb_a.c_str());
        DeleteFileW((alb_b + L"\\Covers\\back.png").c_str());
        DeleteFileW((alb_b + L"\\Covers\\CD.png").c_str());
        DeleteFileW((alb_b + L"\\Covers\\booklet 1-40.png").c_str());
        RemoveDirectoryW((alb_b + L"\\Covers").c_str());
        RemoveDirectoryW(alb_b.c_str());
        DeleteFileW((artcache + L"\\" + hash + L".png").c_str());
        DeleteFileW((artcache + L"\\" + neg_hash + L".jpg").c_str());
        RemoveDirectoryW(artcache.c_str());
        RemoveDirectoryW((ini_dir + L"\\Plugins").c_str());
        RemoveDirectoryW(ini_dir.c_str());
    }

    // 5. Raw Wasabi Dispatchable ABI verification (x86 __thiscall & x64)
    {
        struct MockMemMgr final : public albumart::WasabiApiMemMgr {
            int allocs = 0;
            int frees = 0;
            int WASABI_THISCALL _dispatch(int msg, void* retval, void** params, int nparam) override {
                if (msg == 0 && retval && nparam >= 1 && params && params[0]) {
                    size_t sz = *reinterpret_cast<size_t*>(params[0]);
                    *reinterpret_cast<void**>(retval) = std::malloc(sz);
                    ++allocs;
                    return 1;
                }
                if (msg == 10 && nparam >= 1 && params && params[0]) {
                    void* ptr = *reinterpret_cast<void**>(params[0]);
                    std::free(ptr);
                    ++frees;
                    return 1;
                }
                return 0;
            }
        } mock_mm;

        static const GUID kTestGuid = {0x11223344, 0x5566, 0x7788, {1, 2, 3, 4, 5, 6, 7, 8}};
        auto is_mine = [](const wchar_t* fn) -> bool { return fn && IsAnyCueInput(fn); };
        auto get_art = [](const wchar_t*, const wchar_t*, std::vector<uint8_t>& bytes, std::wstring& ext) -> bool {
            bytes = MakeTinyJpeg(500, 500);
            ext = L"jpg";
            return true;
        };

        albumart::WasabiAlbumArtHost host(kTestGuid, "Test CUE Art", is_mine, get_art);
        host.SetMemMgrForTest(&mock_mm);
        auto* fac = host.GetFactoryForTest();

        uint32_t svc_type = 0;
        CHECK(fac->_dispatch(100, &svc_type, nullptr, 0) == 1 && svc_type == albumart::kWaSvcAlbumArtProvider,
              "waServiceFactory::getServiceType == WaSvc::ALBUMARTPROVIDER (0x00616170)");
        GUID got_guid = {};
        CHECK(fac->_dispatch(210, &got_guid, nullptr, 0) == 1 &&
                  std::memcmp(&got_guid, &kTestGuid, sizeof(GUID)) == 0,
              "waServiceFactory::getGuid returns exact GUID");
        albumart::WasabiDispatchable* prov = nullptr;
        CHECK(fac->_dispatch(300, &prov, nullptr, 0) == 1 && prov != nullptr,
              "waServiceFactory::getInterface(nparam=0) returns provider");

        int ptype = -1;
        CHECK(prov->_dispatch(0, &ptype, nullptr, 0) == 1 && ptype == 0,
              "svc_albumArtProvider::ProviderType() == 0 (EMBEDDED)");

        const wchar_t* cue_fn = L"C:\\Music\\album.cue#01.cue";
        const wchar_t* flac_fn = L"C:\\Music\\track.flac";
        void* p_cue[1] = {&cue_fn};
        void* p_flac[1] = {&flac_fn};
        uint8_t mine_cue = 0, mine_flac = 1;
        CHECK(prov->_dispatch(20, &mine_cue, p_cue, 1) == 1 && mine_cue == 1,
              "svc_albumArtProvider::IsMine accepts .cue#01.cue");
        CHECK(prov->_dispatch(20, &mine_flac, p_flac, 1) == 1 && mine_flac == 0,
              "svc_albumArtProvider::IsMine rejects .flac");

        // Call GetAlbumArtData with non-null mimeType (like api_albumart::GetAlbumArtData)
        const wchar_t* art_type = L"cover";
        void* out_bits = nullptr;
        size_t out_len = 0;
        wchar_t* out_mime = nullptr;
        void** p_bits = &out_bits;
        size_t* p_len = &out_len;
        wchar_t** p_mime = &out_mime;
        void* art_params[5] = {&cue_fn, &art_type, &p_bits, &p_len, &p_mime};
        int res = 1;
        CHECK(prov->_dispatch(10, &res, art_params, 5) == 1 && res == 0 &&
                  out_bits != nullptr && out_len == MakeTinyJpeg(500, 500).size() &&
                  out_mime != nullptr && wcscmp(out_mime, L"jpg") == 0,
              "GetAlbumArtData returns sysMalloc bits + mimeType");
        mock_mm.SysFree(out_bits);
        mock_mm.SysFree(out_mime);

        // Call GetAlbumArtData with NULL mimeType (exact ml_ll.dll Album Art view path!)
        out_bits = nullptr;
        out_len = 0;
        wchar_t** null_mime = nullptr;
        void* ml_params[5] = {&cue_fn, &art_type, &p_bits, &p_len, &null_mime};
        res = 1;
        CHECK(prov->_dispatch(10, &res, ml_params, 5) == 1 && res == 0 &&
                  out_bits != nullptr && out_len > 0,
              "GetAlbumArtData handles NULL mimeType (ml_ll Album Art view)");
        mock_mm.SysFree(out_bits);

        // Non-cover type (e.g. L"back") must return failure (1)
        const wchar_t* back_type = L"back";
        out_bits = nullptr;
        out_len = 0;
        void* back_params[5] = {&cue_fn, &back_type, &p_bits, &p_len, &null_mime};
        res = 0;
        CHECK(prov->_dispatch(10, &res, back_params, 5) == 1 && res == 1 && out_bits == nullptr,
              "GetAlbumArtData ignores non-cover types");

        CHECK(mock_mm.allocs == mock_mm.frees && mock_mm.allocs == 3,
              "All sysMalloc allocations balanced with sysFree");
    }

    RemoveDirectoryW(root.c_str());
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring cue_path;
    wchar_t env_cue[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"WACUP_TEST_CUE", env_cue, MAX_PATH) > 0) {
        cue_path = env_cue;
    }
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
    TestLegacyCodepageDetection();
    TestAlbumDedupAndSync();
    TestAlbumArtAndWasabiAbi();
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
