#define UNICODE_INPUT_PLUGIN

#include "../sdk/Winamp/in2.h"
#include "../sdk/Winamp/out.h"
#include "dls_loader.h"
#include "midi_parser.h"
#include "synth_engine.h"
#include "winmm_midi.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace midisynth;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                              \
    do {                                                                              \
        if (!(cond)) {                                                                \
            printf("  FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg);                  \
            ++g_failures;                                                             \
        }                                                                             \
    } while (0)

void PushBE16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>(x & 0xFF));
}
void PushBE32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>(x & 0xFF));
}
void PushLE32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFF));
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFF));
}
void PushVlq(std::vector<uint8_t>& v, uint32_t val) {
    uint8_t buf[5];
    int n = 0;
    buf[n++] = static_cast<uint8_t>(val & 0x7Fu);
    while ((val >>= 7) > 0) {
        buf[n++] = static_cast<uint8_t>((val & 0x7Fu) | 0x80u);
    }
    for (int i = n - 1; i >= 0; --i) v.push_back(buf[i]);
}
void PushChunk(std::vector<uint8_t>& v, const char id[4], const std::vector<uint8_t>& body) {
    v.insert(v.end(), id, id + 4);
    PushBE32(v, static_cast<uint32_t>(body.size()));
    v.insert(v.end(), body.begin(), body.end());
}

// Builds a rich Format 1 SMF:
// Track 0: Title "Test Symphony", Tempo 120 BPM (0..960 ticks = 1.0s), then 240 BPM (960..1920 = 0.5s) -> total 1500ms
// Track 1: Ch 0 Piano chord (C4/E4/G4) then Ch 0 String Ensemble + Ch 9 Drums (kick 36, snare 38, hi-hat 42)
std::vector<uint8_t> BuildSampleSmf() {
    std::vector<uint8_t> smf;
    // MThd: format=1, ntrks=2, division=480
    std::vector<uint8_t> hdr;
    PushBE16(hdr, 1);
    PushBE16(hdr, 2);
    PushBE16(hdr, 480);
    PushChunk(smf, "MThd", hdr);

    // Track 0: tempo & metadata
    std::vector<uint8_t> t0;
    // Delta 0: Sequence/Track Name "Test Symphony"
    PushVlq(t0, 0);
    t0.push_back(0xFF); t0.push_back(0x03);
    const char* name = "Test Symphony";
    PushVlq(t0, static_cast<uint32_t>(std::strlen(name)));
    t0.insert(t0.end(), name, name + std::strlen(name));
    // Delta 0: Copyright
    PushVlq(t0, 0);
    t0.push_back(0xFF); t0.push_back(0x02);
    const char* cop = "(C) 2026 Test";
    PushVlq(t0, static_cast<uint32_t>(std::strlen(cop)));
    t0.insert(t0.end(), cop, cop + std::strlen(cop));
    // Delta 0: GM Reset SysEx
    PushVlq(t0, 0);
    t0.push_back(0xF0); PushVlq(t0, 5);
    t0.insert(t0.end(), {0x7E, 0x7F, 0x09, 0x01, 0xF7});
    // Delta 0: Tempo 120 BPM = 500000 us/q (0x07A120)
    PushVlq(t0, 0);
    t0.insert(t0.end(), {0xFF, 0x51, 0x03, 0x07, 0xA1, 0x20});
    // Delta 960 (2 quarters @ 120 BPM = 1000ms): Tempo 240 BPM = 250000 us/q (0x03D090)
    PushVlq(t0, 960);
    t0.insert(t0.end(), {0xFF, 0x51, 0x03, 0x03, 0xD0, 0x90});
    // Delta 960 (2 quarters @ 240 BPM = 500ms): End of Track (total 1500ms)
    PushVlq(t0, 960);
    t0.insert(t0.end(), {0xFF, 0x2F, 0x00});
    PushChunk(smf, "MTrk", t0);

    // Track 1: musical notes (Piano + Drums + Program change mid-song)
    std::vector<uint8_t> t1;
    // Delta 0: Ch 0 Program 0 (Acoustic Grand Piano), Vol 110, Pan 64
    PushVlq(t1, 0); t1.insert(t1.end(), {0xC0, 0});
    PushVlq(t1, 0); t1.insert(t1.end(), {0xB0, 7, 110});
    PushVlq(t1, 0); t1.insert(t1.end(), {0xB0, 10, 64});
    // Delta 0: Note On C4, E4, G4 (using running status for E4, G4!)
    PushVlq(t1, 0); t1.insert(t1.end(), {0x90, 60, 105});
    PushVlq(t1, 0); t1.insert(t1.end(), {64, 100});
    PushVlq(t1, 0); t1.insert(t1.end(), {67, 100});
    // Delta 0: Ch 9 Drum Kick (36) + Hi-Hat (42)
    PushVlq(t1, 0); t1.insert(t1.end(), {0x99, 36, 115});
    PushVlq(t1, 0); t1.insert(t1.end(), {42, 95});
    // Delta 480 (0.5s): Snare (38)
    PushVlq(t1, 480); t1.insert(t1.end(), {0x99, 38, 110});
    // Delta 480 (1.0s): Note Off chord, switch Ch 0 to Program 48 (Strings), play C5
    PushVlq(t1, 480); t1.insert(t1.end(), {0x80, 60, 0});
    PushVlq(t1, 0); t1.insert(t1.end(), {64, 0});
    PushVlq(t1, 0); t1.insert(t1.end(), {67, 0});
    PushVlq(t1, 0); t1.insert(t1.end(), {0xC0, 48});
    PushVlq(t1, 0); t1.insert(t1.end(), {0x90, 72, 110});
    // Delta 960 (1.5s): Note Off C5 & drums + End of Track
    PushVlq(t1, 960); t1.insert(t1.end(), {0x80, 72, 0});
    PushVlq(t1, 0); t1.insert(t1.end(), {0x89, 36, 0});
    PushVlq(t1, 0); t1.insert(t1.end(), {38, 0});
    PushVlq(t1, 0); t1.insert(t1.end(), {42, 0});
    PushVlq(t1, 0); t1.insert(t1.end(), {0xFF, 0x2F, 0x00});
    PushChunk(smf, "MTrk", t1);

    return smf;
}

std::vector<uint8_t> WrapInRiffMidi(const std::vector<uint8_t>& smf) {
    std::vector<uint8_t> body;
    // data chunk
    body.insert(body.end(), {'d','a','t','a'});
    PushLE32(body, static_cast<uint32_t>(smf.size()));
    body.insert(body.end(), smf.begin(), smf.end());
    if (smf.size() & 1u) body.push_back(0);
    // LIST INFO with IART = "RIFF Composer" and IPRD = "RIFF Album '95"
    std::vector<uint8_t> info;
    info.insert(info.end(), {'I','N','F','O'});
    const char* art = "RIFF Composer";
    uint32_t alen = static_cast<uint32_t>(std::strlen(art) + 1);
    info.insert(info.end(), {'I','A','R','T'});
    PushLE32(info, alen);
    info.insert(info.end(), art, art + alen);
    if (alen & 1u) info.push_back(0);
    const char* alb = "RIFF Album '95";
    uint32_t blen = static_cast<uint32_t>(std::strlen(alb) + 1);
    info.insert(info.end(), {'I','P','R','D'});
    PushLE32(info, blen);
    info.insert(info.end(), alb, alb + blen);
    if (blen & 1u) info.push_back(0);

    body.insert(body.end(), {'L','I','S','T'});
    PushLE32(body, static_cast<uint32_t>(info.size()));
    body.insert(body.end(), info.begin(), info.end());

    std::vector<uint8_t> rmid;
    rmid.insert(rmid.end(), {'R','I','F','F'});
    PushLE32(rmid, static_cast<uint32_t>(4 + body.size()));
    rmid.insert(rmid.end(), {'R','M','I','D'});
    rmid.insert(rmid.end(), body.begin(), body.end());
    return rmid;
}

bool WriteBytes(const std::wstring& path, const std::vector<uint8_t>& bytes) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    BOOL ok = WriteFile(h, bytes.data(), static_cast<DWORD>(bytes.size()), &wr, nullptr);
    CloseHandle(h);
    return ok && wr == bytes.size();
}

// Mock Out_Module for live DLL playback verification
std::atomic<int64_t> g_mock_written_bytes{0};
std::atomic<int> g_mock_paused{0};
std::atomic<int> g_mock_pos_ms{0};
int g_mock_srate = 44100;
int g_mock_nch = 2;
int g_mock_bps = 16;

void __cdecl MockConfig(HWND) {}
void __cdecl MockAbout(HWND) {}
void __cdecl MockInit() {}
void __cdecl MockQuit() {}
int __cdecl MockOpen(int sr, int ch, int bps, int, int) {
    g_mock_srate = sr; g_mock_nch = ch; g_mock_bps = bps;
    g_mock_written_bytes.store(0);
    g_mock_paused.store(0);
    g_mock_pos_ms.store(0);
    return 0;
}
void __cdecl MockClose() {}
int __cdecl MockWrite(char*, int len) {
    g_mock_written_bytes.fetch_add(len);
    int bpf = g_mock_nch * (g_mock_bps / 8);
    if (bpf > 0 && g_mock_srate > 0) {
        int delta_ms = static_cast<int>((static_cast<int64_t>(len) * 1000) / (bpf * g_mock_srate));
        g_mock_pos_ms.fetch_add(delta_ms);
    }
    return 0;
}
int __cdecl MockCanWrite() { return 65536; }
int __cdecl MockIsPlaying() { return 0; }
int __cdecl MockPause(int p) { int prev = g_mock_paused.exchange(p); return prev; }
void __cdecl MockSetVolume(int) {}
void __cdecl MockSetPan(int) {}
void __cdecl MockFlush(int t) { g_mock_pos_ms.store(t); }
int __cdecl MockGetOutputTime() { return g_mock_pos_ms.load(); }
int __cdecl MockGetWrittenTime() { return g_mock_pos_ms.load(); }

Out_Module g_mock_out = {
    OUT_VER,
    const_cast<char*>("Mock Output"),
    0,
    nullptr, nullptr,
    MockConfig, MockAbout, MockInit, MockQuit,
    MockOpen, MockClose, MockWrite, MockCanWrite,
    MockIsPlaying, MockPause, MockSetVolume, MockSetPan,
    MockFlush, MockGetOutputTime, MockGetWrittenTime
};

void __cdecl StubSAVSAInit(int, int) {}
void __cdecl StubSAVSADeInit() {}
void __cdecl StubSAAddPCMData(void*, int, int, int) {}
int __cdecl StubDspIsActive() { return 0; }
int __cdecl StubDspDoSamples(short*, int n, int, int, int) { return n; }
void __cdecl StubSetInfo(int, int, int, int) {}
#ifndef _WIN64
void __cdecl StubVSAAddPCMData(void*, int, int, int) {}
void __cdecl StubVSASetInfo(int, int) {}
#endif

}  // namespace

int wmain(int argc, wchar_t** argv) {
    printf("[Test 1] SMF Format 1 & Tempo Map + RIFF MIDI Parser...\n");
    std::vector<uint8_t> smf = BuildSampleSmf();
    MidiSong song;
    std::string err;
    CHECK(ParseMidiMemory(smf.data(), smf.size(), song, &err), err.c_str());
    CHECK(song.info.container == MidiFileContainer::Smf, "SMF container");
    CHECK(song.info.format == 1, "SMF format 1");
    CHECK(song.info.num_tracks == 2, "2 tracks");
    CHECK(song.info.duration_ms == 1500, "Exact tempo-mapped duration 1500ms");
    CHECK(std::fabs(song.info.initial_bpm - 120.0) < 0.1, "Initial BPM 120");
    CHECK(song.info.tempo_changes == 2, "2 tempo changes");
    CHECK(song.info.title == L"Test Symphony", "Track name metadata");
    CHECK(song.info.copyright == L"(C) 2026 Test", "Copyright metadata");
    CHECK(song.info.reset_standard == "GM", "GM Reset SysEx detected");
    CHECK(song.info.note_count == 7, "7 Note On events (including running status + drums)");

    std::vector<uint8_t> rmid = WrapInRiffMidi(smf);
    MidiSong rsong;
    CHECK(ParseMidiMemory(rmid.data(), rmid.size(), rsong, &err), err.c_str());
    CHECK(rsong.info.container == MidiFileContainer::Riff, "RIFF MIDI container");
    CHECK(rsong.info.artist == L"RIFF Composer", "RIFF INFO IART artist");
    CHECK(rsong.info.album == L"RIFF Album '95", "RIFF INFO IPRD album");
    CHECK(rsong.info.title == L"Test Symphony", "RIFF embedded SMF title");
    CHECK(rsong.info.duration_ms == 1500, "RIFF duration 1500ms");

    printf("[Test 2] Windows gm.dls -> SF2 Conversion & Software PCM Synthesis...\n");
    std::wstring dls_path = GetWindowsDefaultDlsPath();
    BankStatus bs = SoundBankCache::Instance().ProbeBank(dls_path);
    printf("  Bank: loaded=%d kind=%d name='%s' presets=%d err='%s'\n",
           bs.loaded ? 1 : 0, static_cast<int>(bs.kind),
           bs.bank_name.c_str(), bs.preset_count, bs.error.c_str());
    CHECK(bs.loaded, "Windows gm.dls loaded into TinySoundFont");
    CHECK(bs.kind == SoundBankKind::Dls, "Detected DLS bank kind");
    CHECK(bs.preset_count >= 128, "At least 128 GM presets converted");

    MidiSoftwareSynth synth;
    SynthConfig sc;
    sc.soundbank_path.clear();  // Default gm.dls
    sc.sample_rate = 44100;
    sc.reverb_enabled = true;
    sc.reverb_wet = 0.22f;
    CHECK(synth.Open(song, sc), "MidiSoftwareSynth::Open");

    std::vector<float> fbuf(1024 * 2);
    double peak = 0.0;
    double rms_acc = 0.0;
    int64_t total_frames = 0;
    bool has_nan = false;
    while (!synth.IsFinished() && total_frames < 44100 * 6) {
        int n = synth.RenderFloat(fbuf.data(), 1024);
        if (n <= 0) break;
        for (int i = 0; i < n * 2; ++i) {
            float v = fbuf[static_cast<size_t>(i)];
            if (!std::isfinite(v)) has_nan = true;
            double a = std::fabs(v);
            if (a > peak) peak = a;
            rms_acc += a * a;
        }
        total_frames += n;
    }
    double rms = (total_frames > 0) ? std::sqrt(rms_acc / (total_frames * 2.0)) : 0.0;
    printf("  Rendered %lld frames (%.2fs): peak=%.4f rms=%.4f finished=%d\n",
           static_cast<long long>(total_frames), total_frames / 44100.0, peak, rms, synth.IsFinished() ? 1 : 0);
    CHECK(!has_nan, "No NaN/Inf in rendered PCM");
    CHECK(peak > 0.05 && peak <= 1.01, "Audible non-clipping PCM output from gm.dls");
    CHECK(rms > 0.005, "Non-trivial RMS audio energy");
    CHECK(synth.IsFinished(), "Synth reached clean EOF");

    printf("[Test 3] State-Accurate Seek (mid-song Program Change replay)...\n");
    synth.SeekMs(1000);  // Right where Strings (prog 48) play C5
    CHECK(synth.PositionMs() == 1000, "SeekMs(1000) sets position");
    double seek_peak = 0.0;
    for (int blk = 0; blk < 20; ++blk) {
        int n = synth.RenderFloat(fbuf.data(), 512);
        for (int i = 0; i < n * 2; ++i) {
            double a = std::fabs(fbuf[static_cast<size_t>(i)]);
            if (a > seek_peak) seek_peak = a;
        }
    }
    printf("  Post-seek peak=%.4f\n", seek_peak);
    CHECK(seek_peak > 0.02, "Audible audio after SeekMs(1000)");

    printf("[Test 3b] Live parameter updates (SetLiveParams) & strict ProbeBank...\n");
    synth.SeekMs(0);
    synth.SetLiveParams(128, 6.0f, false, 0.0f, true);
    int live_frames = synth.RenderFloat(fbuf.data(), 512);
    CHECK(live_frames == 512, "RenderFloat succeeds after SetLiveParams");
    synth.SetLiveParams(256, 0.0f, true, 0.35f, false);
    synth.Close();

    {
        BankStatus ok_def = SoundBankCache::Instance().ProbeBank(L"");
        CHECK(ok_def.loaded && ok_def.preset_count > 100, "ProbeBank(default) loads gm.dls");

        BankStatus miss = SoundBankCache::Instance().ProbeBank(L"C:\\definitely_missing_bank_99999.sf2");
        CHECK(!miss.loaded && !miss.error.empty(), "ProbeBank(missing) fails strictly without silent gm.dls fallback");

        wchar_t tmp_dir[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp_dir);
        std::wstring bad_sf2 = std::wstring(tmp_dir) + L"wacup_bad_test_bank.sf2";
        std::vector<uint8_t> junk = {'N','O','T','A','S','F','2','!',0,1,2,3,4,5,6,7};
        CHECK(WriteBytes(bad_sf2, junk), "Write temp invalid .sf2");
        BankStatus bad = SoundBankCache::Instance().ProbeBank(bad_sf2);
        CHECK(!bad.loaded && !bad.error.empty(), "ProbeBank(corrupt) fails strictly without silent gm.dls fallback");
        DeleteFileW(bad_sf2.c_str());

        BankStatus ok_after = SoundBankCache::Instance().ProbeBank(L"");
        CHECK(ok_after.loaded && ok_after.preset_count == ok_def.preset_count,
              "Active default bank remains healthy after failed ProbeBank");
    }

    printf("[Test 4] WinMM MIDI Out Device Enumeration & Filename Track Inference...\n");
    auto devs = EnumerateMidiOutDevices();
    printf("  Found %zu WinMM MIDI Out entries (first='%ls')\n",
           devs.size(), devs.empty() ? L"" : devs[0].name.c_str());
    CHECK(!devs.empty() && devs[0].id == MIDI_MAPPER, "MIDI_MAPPER present");

    CHECK(InferTrackNumberFromFilename(L"C:\\Doom\\level1.mid") == 1, "Infer level1.mid -> 1");
    CHECK(InferTrackNumberFromFilename(L"C:\\Doom\\level2.mid") == 2, "Infer level2.mid -> 2");
    CHECK(InferTrackNumberFromFilename(L"C:\\Doom\\level10.mid") == 10, "Infer level10.mid -> 10");
    CHECK(InferTrackNumberFromFilename(L"01 - Opening.mid") == 1, "Infer 01 - Opening.mid -> 1");
    CHECK(InferTrackNumberFromFilename(L"03.Boss.mid") == 3, "Infer 03.Boss.mid -> 3");
    CHECK(InferTrackNumberFromFilename(L"d_e1m2.mid") == 12, "Infer d_e1m2.mid -> 12");
    CHECK(InferTrackNumberFromFilename(L"e2m1.mid") == 21, "Infer e2m1.mid -> 21");
    CHECK(InferTrackNumberFromFilename(L"Doom 1993.mid") == 0, "Reject 4-digit year suffix");
    CHECK(InferTrackNumberFromFilename(L"2026 - Song.mid") == 0, "Reject 4-digit year prefix");
    CHECK(InferTrackNumberFromFilename(L"alpha.mid") == 0, "Non-numbered alpha.mid -> 0");
    CHECK(NaturalCompareNoCaseW(L"level2.mid", L"level10.mid") < 0, "Natural order level2 < level10");
    CHECK(NaturalCompareNoCaseW(L"level1.mid", L"level2.mid") < 0, "Natural order level1 < level2");

    if (argc >= 2) {
        printf("[Test 5] Live DLL ABI & Export Verification (%ls)...\n", argv[1]);
        wchar_t tmp_dir[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp_dir);
        std::wstring test_mid = std::wstring(tmp_dir) + L"wacup_test_level2.mid";
        CHECK(WriteBytes(test_mid, smf), "Write temp .mid file");

        HMODULE hm = LoadLibraryW(argv[1]);
        CHECK(hm != nullptr, "LoadLibraryW(in_midisynth.dll)");
        if (hm) {
            using GetInModFn = In_Module* (__cdecl*)();
            using ExtInfoFn = int (__cdecl*)(const wchar_t*, const char*, wchar_t*, size_t);
            using ExtOpenFn = intptr_t (__cdecl*)(const wchar_t*, intptr_t*, int*, int*, int*);
            using ExtGetFn = intptr_t (__cdecl*)(intptr_t, char*, size_t, int*);
            using ExtSetTimeFn = int (__cdecl*)(intptr_t, int);
            using ExtCloseFn = void (__cdecl*)(intptr_t);

            auto pGetMod = reinterpret_cast<GetInModFn>(GetProcAddress(hm, "winampGetInModule2"));
            auto pExtInfo = reinterpret_cast<ExtInfoFn>(GetProcAddress(hm, "winampGetExtendedFileInfoW"));
            auto pExtOpen = reinterpret_cast<ExtOpenFn>(GetProcAddress(hm, "winampGetExtendedRead_openW"));
            auto pExtOpenF = reinterpret_cast<ExtOpenFn>(GetProcAddress(hm, "winampGetExtendedRead_openW_float"));
            auto pExtGet = reinterpret_cast<ExtGetFn>(GetProcAddress(hm, "winampGetExtendedRead_getData"));
            auto pExtSeek = reinterpret_cast<ExtSetTimeFn>(GetProcAddress(hm, "winampGetExtendedRead_setTime"));
            auto pExtClose = reinterpret_cast<ExtCloseFn>(GetProcAddress(hm, "winampGetExtendedRead_close"));

            CHECK(pGetMod != nullptr, "Export winampGetInModule2");
            CHECK(pExtInfo != nullptr, "Export winampGetExtendedFileInfoW");
            CHECK(pExtOpen != nullptr && pExtOpenF != nullptr && pExtGet != nullptr && pExtSeek != nullptr && pExtClose != nullptr,
                  "All ExtendedRead exports present");

            In_Module* mod = pGetMod ? pGetMod() : nullptr;
            CHECK(mod != nullptr, "winampGetInModule2() non-null");
            if (mod) {
                CHECK(mod->version == static_cast<int>(IN_VER_RET), "In_Module version matches ABI");
                const wchar_t* wdesc = reinterpret_cast<const wchar_t*>(mod->description);
                CHECK(wdesc && wcsstr(wdesc, L"MIDI Synthesizer Plug-in") != nullptr,
                      "In_Module::description is UTF-16LE on both x86 and x64 (IN_VER_U)");
                CHECK(mod->is_seekable == 1, "is_seekable == 1");
                CHECK(mod->UsesOutputPlug == IN_MODULE_FLAG_USES_OUTPUT_PLUGIN, "UsesOutputPlug == 1");
#ifdef _WIN64
                const wchar_t* exts = reinterpret_cast<const wchar_t*>(mod->FileExtensions);
                CHECK(exts && wcsstr(exts, L"MID") && wcsstr(exts, L"RMI") && wcsstr(exts, L"KAR"),
                      "x64 UTF-16LE FileExtensions contains MID/RMI/KAR");
#else
                const char* exts = mod->FileExtensions;
                CHECK(exts && std::strstr(exts, "MID") && std::strstr(exts, "RMI") && std::strstr(exts, "KAR"),
                      "x86 ANSI FileExtensions contains MID/RMI/KAR");
#endif
                mod->hDllInstance = hm;
                mod->outMod = &g_mock_out;
                mod->SAVSAInit = StubSAVSAInit;
                mod->SAVSADeInit = StubSAVSADeInit;
                mod->SAAddPCMData = StubSAAddPCMData;
                mod->dsp_isactive = StubDspIsActive;
                mod->dsp_dosamples = StubDspDoSamples;
                mod->SetInfo = StubSetInfo;
#ifndef _WIN64
                mod->VSAAddPCMData = StubVSAAddPCMData;
                mod->VSASetInfo = StubVSASetInfo;
#endif
                CHECK(mod->Init() == IN_INIT_SUCCESS, "mod->Init()");
                CHECK(mod->IsOurFile(test_mid.c_str()) == 1, "IsOurFile(.mid) == 1");
                CHECK(mod->IsOurFile(L"C:\\test.mp3") == 0, "IsOurFile(.mp3) == 0");
                CHECK(mod->IsOurFile(L"http://example.com/a.mid") == 0, "IsOurFile(http://) == 0");

                wchar_t title[256] = {};
                int len_ms = 0;
                mod->GetFileInfo(test_mid.c_str(), title, &len_ms);
                CHECK(wcscmp(title, L"Test Symphony") == 0, "GetFileInfo title");
                CHECK(len_ms == 1500, "GetFileInfo length == 1500ms");

                wchar_t val[256] = {};
                CHECK(pExtInfo(test_mid.c_str(), "title", val, 256) == 1 && wcscmp(val, L"Test Symphony") == 0,
                      "ExtendedFileInfoW title");
                CHECK(pExtInfo(test_mid.c_str(), "length", val, 256) == 1 && wcscmp(val, L"1500") == 0,
                      "ExtendedFileInfoW length");
                CHECK(pExtInfo(test_mid.c_str(), "type", val, 256) == 1 && wcscmp(val, L"0") == 0,
                      "ExtendedFileInfoW type=0");
                CHECK(pExtInfo(test_mid.c_str(), "track", val, 256) == 1 && wcscmp(val, L"2") == 0,
                      "ExtendedFileInfoW track=2 (inferred from level2)");

                // ExtendedRead 16-bit PCM + seek (initialize sz=-1 to catch 32-bit vs 64-bit size ABI mismatch)
                intptr_t sz = -1;
                int bps = 0, nch = 0, sr = 0;
                intptr_t h = pExtOpen(test_mid.c_str(), &sz, &bps, &nch, &sr);
                CHECK(h != 0 && bps == 16 && nch == 2 && sr == 44100 && sz > 0, "ExtendedRead_openW");
                if (h) {
                    char buf[8192];
                    int ks = 0;
                    intptr_t got = pExtGet(h, buf, sizeof(buf), &ks);
                    CHECK(got > 0, "ExtendedRead_getData (16-bit) > 0");
                    CHECK(pExtSeek(h, 500) == 1, "ExtendedRead_setTime(500)");
                    got = pExtGet(h, buf, sizeof(buf), &ks);
                    CHECK(got > 0, "ExtendedRead_getData post-seek > 0");
                    pExtClose(h);
                }

                // ExtendedRead 32-bit float
                intptr_t hf = pExtOpenF(test_mid.c_str(), &sz, &bps, &nch, &sr);
                CHECK(hf != 0 && bps == 32 && nch == 2, "ExtendedRead_openW_float");
                if (hf) {
                    char buf[8192];
                    int ks = 0;
                    CHECK(pExtGet(hf, buf, sizeof(buf), &ks) > 0, "ExtendedRead_getData (float) > 0");
                    pExtClose(hf);
                }

                // Live Play / Pause / Seek / Stop cycle with mock Out_Module
                CHECK(mod->Play(test_mid.c_str()) == 0, "mod->Play()");
                Sleep(150);
                CHECK(g_mock_written_bytes.load() > 4096, "Playback wrote PCM bytes to outMod");
#ifdef _WIN64
                mod->Pause(1);
                CHECK(mod->IsPaused() == 1, "x64 Pause(1)");
                mod->Pause(0);
                CHECK(mod->IsPaused() == 0, "x64 Pause(0)");
#else
                mod->Pause();
                CHECK(mod->IsPaused() == 1, "x86 Pause()");
                mod->UnPause();
                CHECK(mod->IsPaused() == 0, "x86 UnPause()");
#endif
                mod->SetOutputTime(750);
                Sleep(80);
                mod->Stop();
                mod->Quit();
            }
            FreeLibrary(hm);
        }
        DeleteFileW(test_mid.c_str());
    }

    SoundBankCache::Instance().Clear();
    if (g_failures == 0) {
        printf("\n=== MIDI SYNTH TESTS PASSED (0 failures) ===\n");
        return 0;
    }
    printf("\n=== MIDI SYNTH TESTS FAILED (%d failures) ===\n", g_failures);
    return 1;
}
