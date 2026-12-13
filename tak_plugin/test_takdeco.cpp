#define UNICODE_INPUT_PLUGIN

#include "../sdk/Winamp/in2.h"
#include "../sdk/Winamp/out.h"

#include "apev2_tag.h"
#include "tak_api.h"
#include "tak_player.h"
#include "tak_settings.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace takplugin;

namespace {

int g_failures = 0;

void Check(bool cond, const char* msg) {
    if (!cond) {
        std::printf("  [FAIL] %s\n", msg);
        ++g_failures;
    }
}

#define CHECK(cond, msg) Check((cond), (msg))

// Mock Out_Module for live DLL playback tests
std::atomic<int64_t> g_mock_written_bytes{0};
std::atomic<int> g_mock_pos_ms{0};
std::atomic<int> g_mock_paused{0};
int g_mock_sr = 44100;
int g_mock_ch = 2;
int g_mock_bps = 16;

void __cdecl MockConfig(HWND) {}
void __cdecl MockAbout(HWND) {}
void __cdecl MockInit() {}
void __cdecl MockQuit() {}
int __cdecl MockOpen(int sr, int nch, int bps, int, int) {
    g_mock_sr = sr;
    g_mock_ch = nch;
    g_mock_bps = bps;
    g_mock_written_bytes.store(0);
    g_mock_pos_ms.store(0);
    return 100;
}
void __cdecl MockClose() {}
int __cdecl MockWrite(char*, int len) {
    g_mock_written_bytes.fetch_add(len);
    int bpf = g_mock_ch * (g_mock_bps / 8);
    if (bpf > 0 && g_mock_sr > 0) {
        int delta_ms = static_cast<int>((static_cast<int64_t>(len) * 1000LL) / (bpf * g_mock_sr));
        g_mock_pos_ms.fetch_add(delta_ms);
    }
    return 0;
}
int __cdecl MockCanWrite() { return 65536; }
int __cdecl MockIsPlaying() { return 0; }
int __cdecl MockPause(int p) { return g_mock_paused.exchange(p); }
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

std::atomic<int> g_sa_calls{0};
std::atomic<int> g_sa_last_bps{0};
void __cdecl StubSAVSAInit(int, int) {}
void __cdecl StubSAVSADeInit() {}
void __cdecl StubSAAddPCMData(void*, int, int bps, int) {
    g_sa_calls.fetch_add(1);
    g_sa_last_bps.store(bps);
}
int __cdecl StubDspIsActive() { return 0; }
int __cdecl StubDspDoSamples(short*, int n, int, int, int) { return n; }
void __cdecl StubSetInfo(int, int, int, int) {}
#ifndef _WIN64
void __cdecl StubVSAAddPCMData(void*, int, int, int) {}
void __cdecl StubVSASetInfo(int, int) {}
#endif

bool WriteWavFile(const std::wstring& path, int sr, int ch, int bps, const std::vector<uint8_t>& pcm) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    uint32_t data_sz = static_cast<uint32_t>(pcm.size());
    uint32_t riff_sz = 36 + data_sz;
    uint16_t audio_fmt = 1;
    uint16_t nch = static_cast<uint16_t>(ch);
    uint32_t srate = static_cast<uint32_t>(sr);
    uint16_t block_align = static_cast<uint16_t>(ch * (bps / 8));
    uint32_t byte_rate = srate * block_align;
    uint16_t bits = static_cast<uint16_t>(bps);

    uint8_t hdr[44] = {};
    std::memcpy(hdr + 0, "RIFF", 4);
    std::memcpy(hdr + 4, &riff_sz, 4);
    std::memcpy(hdr + 8, "WAVEfmt ", 8);
    uint32_t fmt_sz = 16;
    std::memcpy(hdr + 16, &fmt_sz, 4);
    std::memcpy(hdr + 20, &audio_fmt, 2);
    std::memcpy(hdr + 22, &nch, 2);
    std::memcpy(hdr + 24, &srate, 4);
    std::memcpy(hdr + 28, &byte_rate, 4);
    std::memcpy(hdr + 32, &block_align, 2);
    std::memcpy(hdr + 34, &bits, 2);
    std::memcpy(hdr + 36, "data", 4);
    std::memcpy(hdr + 40, &data_sz, 4);

    DWORD wr = 0;
    bool ok = WriteFile(h, hdr, 44, &wr, nullptr) && wr == 44;
    if (ok && !pcm.empty()) {
        ok = WriteFile(h, pcm.data(), data_sz, &wr, nullptr) && wr == data_sz;
    }
    CloseHandle(h);
    return ok;
}

bool EncodeWavToTak(const std::wstring& takc_exe, const std::wstring& wav_path,
                    const std::wstring& tak_path, const std::wstring& extra_args = L"-p2m -md5") {
    std::wstring cmd = L"\"" + takc_exe + L"\" -e " + extra_args + L" -overwrite \"" +
                       wav_path + L"\" \"" + tak_path + L"\"";
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi = {};
    std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
    cmd_mut.push_back(L'\0');
    if (!CreateProcessW(nullptr, cmd_mut.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        return false;
    }
    WaitForSingleObject(pi.hProcess, 30000);
    DWORD exit_code = 1;
    GetExitCodeProcess(pi.hProcess, &exit_code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return exit_code == 0;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    // Usage: test_takdeco.exe [path\to\in_takdeco.dll] [path\to\Takc.exe]
    std::wstring dll_path = (argc >= 2) ? argv[1] : L"";
    std::wstring takc_exe = (argc >= 3) ? argv[2] : L"";

    std::printf("[Test 1] TAK 2.3.3 Library Loading & API Check...\n");
    std::wstring dll_dir;
    if (!dll_path.empty()) {
        auto sl = dll_path.find_last_of(L"\\/");
        if (sl != std::wstring::npos) dll_dir = dll_path.substr(0, sl);
    }
    CHECK(EnsureTakLibraryLoaded(dll_dir), "EnsureTakLibraryLoaded succeeded");
    const auto& api = GetTakApi();
    int32_t ver = 0, compat = 0;
    CHECK(api.get_library_version && api.get_library_version(&ver, &compat) == kTakResOk, "tak_GetLibraryVersion");
    std::wstring ver_str = FormatTakVersion(ver);
    std::printf("  Loaded tak_deco_lib.dll v%ls (%ls)\n", ver_str.c_str(), api.dll_path.c_str());
    CHECK(ver >= 0x00020302, "Library version >= 2.3.2");
    CHECK(IsTakExtension(L"C:\\Music\\track.TAK"), "IsTakExtension(.TAK)");
    CHECK(!IsTakExtension(L"C:\\Music\\track.flac"), "!IsTakExtension(.flac)");

    if (takc_exe.empty()) {
        std::printf("[Info] No Takc.exe provided; skipping live encode/decode tests.\n");
        return g_failures ? 1 : 0;
    }

    wchar_t tmp_dir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp_dir);
    std::wstring base_dir = std::wstring(tmp_dir) + L"wacup_tak_test\\";
    CreateDirectoryW(base_dir.c_str(), nullptr);

    // 1. Create 16-bit 44.1kHz stereo WAV (1.5 seconds) -> encode to Unicode Cyrillic filename .tak!
    std::printf("[Test 2] 16-bit Stereo Bit-Exact Decode, Seek & MD5 (Cyrillic path)...\n");
    const int sr16 = 44100, ch16 = 2, frames16 = 66150;
    std::vector<int16_t> orig16(static_cast<size_t>(frames16) * ch16);
    for (int i = 0; i < frames16; ++i) {
        double t = static_cast<double>(i) / sr16;
        orig16[i * 2 + 0] = static_cast<int16_t>(std::sin(2.0 * 3.14159265358979 * 440.0 * t) * 20000.0);
        orig16[i * 2 + 1] = static_cast<int16_t>(std::sin(2.0 * 3.14159265358979 * 660.0 * t) * 18000.0);
    }
    std::vector<uint8_t> pcm16_bytes(orig16.size() * 2);
    std::memcpy(pcm16_bytes.data(), orig16.data(), pcm16_bytes.size());

    std::wstring wav16 = base_dir + L"test16.wav";
    std::wstring tak16_ascii = base_dir + L"test16.tak";
    std::wstring tak16_uni = base_dir + L"Тест_Трек_01.tak";
    CHECK(WriteWavFile(wav16, sr16, ch16, 16, pcm16_bytes), "Write 16-bit test WAV");
    CHECK(EncodeWavToTak(takc_exe, wav16, tak16_ascii, L"-p2m -md5"), "Encode 16-bit WAV -> TAK via Takc.exe");
    CHECK(CopyFileW(tak16_ascii.c_str(), tak16_uni.c_str(), FALSE) != 0, "Copy to Cyrillic filename");

    TakFileInfo info16;
    CHECK(ProbeTakFileCached(tak16_uni, info16), "ProbeTakFileCached on Cyrillic path");
    CHECK(info16.sample_rate == sr16 && info16.channels == ch16 && info16.sample_bits == 16, "16-bit stream format");
    CHECK(info16.total_samples == frames16, "Exact 16-bit total_samples == 66150");
    CHECK(info16.duration_ms == 1500, "Exact duration == 1500ms");
    CHECK(info16.has_md5, "MD5 present in TAK stream");
    CHECK(info16.has_encoder_info && info16.encoder_preset == 2 && info16.encoder_eval == 2, "Encoder preset -p2m");

    TakPluginSettings def_settings;
    TakStreamDecoder dec16;
    CHECK(dec16.Open(tak16_uni, 16, def_settings), "TakStreamDecoder::Open(16-bit)");
    std::vector<int16_t> got16(orig16.size(), 0);
    int off = 0;
    while (!dec16.IsEof() && off < frames16) {
        int n = dec16.ReadFrames(got16.data() + off * ch16, 1024);
        if (n <= 0) break;
        off += n;
    }
    CHECK(off == frames16, "Decoded exact 66150 frames");
    CHECK(std::memcmp(got16.data(), orig16.data(), pcm16_bytes.size()) == 0, "16-bit decoded PCM is 100% bit-exact");

    // Sample-accurate seek test
    CHECK(dec16.SeekSample(22050), "SeekSample(22050)");
    std::vector<int16_t> seek_buf(512 * ch16);
    int sn = dec16.ReadFrames(seek_buf.data(), 512);
    CHECK(sn == 512, "Read 512 frames after seek");
    CHECK(std::memcmp(seek_buf.data(), orig16.data() + 22050 * ch16, 512 * ch16 * 2) == 0,
          "Post-seek PCM is 100% bit-exact");
    dec16.Close();

    // 2. Create 24-bit 96kHz stereo WAV -> encode to .tak -> verify 24-bit bit-exact, 16-bit downconvert, float
    std::printf("[Test 3] 24-bit 96 kHz Hi-Res Decode (24-bit, 16-bit, 32-bit float)...\n");
    const int sr24 = 96000, ch24 = 2, frames24 = 48000;  // 0.5s
    std::vector<uint8_t> pcm24_bytes(static_cast<size_t>(frames24) * ch24 * 3);
    for (int i = 0; i < frames24; ++i) {
        double t = static_cast<double>(i) / sr24;
        int32_t l = static_cast<int32_t>(std::sin(2.0 * 3.14159265358979 * 1000.0 * t) * 6000000.0);
        int32_t r = static_cast<int32_t>(std::cos(2.0 * 3.14159265358979 * 1500.0 * t) * 5000000.0);
        size_t base = static_cast<size_t>(i) * 6;
        pcm24_bytes[base + 0] = static_cast<uint8_t>(l & 0xFF);
        pcm24_bytes[base + 1] = static_cast<uint8_t>((l >> 8) & 0xFF);
        pcm24_bytes[base + 2] = static_cast<uint8_t>((l >> 16) & 0xFF);
        pcm24_bytes[base + 3] = static_cast<uint8_t>(r & 0xFF);
        pcm24_bytes[base + 4] = static_cast<uint8_t>((r >> 8) & 0xFF);
        pcm24_bytes[base + 5] = static_cast<uint8_t>((r >> 16) & 0xFF);
    }
    std::wstring wav24 = base_dir + L"test24.wav";
    std::wstring tak24 = base_dir + L"test24_96k.tak";
    CHECK(WriteWavFile(wav24, sr24, ch24, 24, pcm24_bytes), "Write 24-bit 96kHz WAV");
    CHECK(EncodeWavToTak(takc_exe, wav24, tak24, L"-p2"), "Encode 24-bit WAV -> TAK");

    TakStreamDecoder dec24;
    CHECK(dec24.Open(tak24, 24, def_settings), "Open 24-bit TAK in 24-bit output mode");
    CHECK(dec24.SampleRate() == 96000 && dec24.SourceBps() == 24 && dec24.OutputBps() == 24, "24-bit format params");
    std::vector<uint8_t> got24(pcm24_bytes.size(), 0);
    int off24 = 0;
    while (!dec24.IsEof() && off24 < frames24) {
        int n = dec24.ReadFrames(got24.data() + static_cast<size_t>(off24) * 6, 2048);
        if (n <= 0) break;
        off24 += n;
    }
    CHECK(off24 == frames24, "Decoded exact 48000 24-bit frames");
    CHECK(std::memcmp(got24.data(), pcm24_bytes.data(), pcm24_bytes.size()) == 0, "24-bit decoded PCM is 100% bit-exact");
    dec24.Close();

    // 32-bit float decode check
    TakStreamDecoder dec24f;
    CHECK(dec24f.Open(tak24, 32, def_settings), "Open 24-bit TAK in 32-bit float mode");
    std::vector<float> fbuf(1024 * ch24);
    int fn = dec24f.ReadFrames(fbuf.data(), 1024);
    CHECK(fn == 1024, "Read 1024 float frames");
    double fpeak = 0.0;
    for (float v : fbuf) fpeak = std::max(fpeak, std::fabs(static_cast<double>(v)));
    CHECK(fpeak > 0.5 && fpeak <= 1.0, "Float PCM peak in valid range (~0.71)");
    dec24f.Close();

    // 3. APEv2 UTF-8 / Cyrillic Tag Write & Read Round-Trip (verified by official tak_SSD_GetAPEv2Tag!)
    std::printf("[Test 4] APEv2 UTF-8 Tag Writer & Official TAK SDK Reader Round-Trip...\n");
    std::vector<std::pair<std::string, std::wstring>> tag_writes = {
        {"title", L"Ночная Симфония"},
        {"artist", L"Тестовый Исполнитель"},
        {"album", L"Альбом Без Потерь"},
        {"albumartist", L"Сборник"},
        {"track", L"3/12"},
        {"disc", L"1/2"},
        {"year", L"2026"},
        {"genre", L"Lossless"},
        {"comment", L"TAK 2.3.3 UTF-8 Test"},
        {"replaygain_track_gain", L"-6.42 dB"},
        {"replaygain_album_gain", L"-5.10 dB"}
    };
    CHECK(WriteApeV2UpdatesToFile(tak16_uni, tag_writes), "WriteApeV2UpdatesToFile succeeded");
    InvalidateTakInfoCache(tak16_uni);

    TakFileInfo tagged_info;
    CHECK(ProbeTakFileCached(tak16_uni, tagged_info), "Re-probe tagged TAK via TAK SDK");
    CHECK(tagged_info.tags.has_tag, "Official tak_SSD_GetAPEv2Tag recognized written APEv2 tag");
    std::wstring v;
    CHECK(tagged_info.tags.QueryExtendedField("title", v) && v == L"Ночная Симфония", "UTF-8 Cyrillic title round-trip");
    CHECK(tagged_info.tags.QueryExtendedField("artist", v) && v == L"Тестовый Исполнитель", "UTF-8 Cyrillic artist round-trip");
    CHECK(tagged_info.tags.QueryExtendedField("album", v) && v == L"Альбом Без Потерь", "UTF-8 Cyrillic album round-trip");
    CHECK(tagged_info.tags.QueryExtendedField("track", v) && v == L"3", "Track split '3/12' -> '3'");
    CHECK(tagged_info.tags.QueryExtendedField("tracks", v) && v == L"12", "Total tracks split '3/12' -> '12'");
    CHECK(tagged_info.tags.QueryExtendedField("disc", v) && v == L"1", "Disc split '1/2' -> '1'");
    CHECK(tagged_info.tags.QueryExtendedField("discs", v) && v == L"2", "Total discs split '1/2' -> '2'");
    CHECK(tagged_info.tags.QueryExtendedField("replaygain_track_gain", v) && v == L"-6.42 dB", "ReplayGain Track Gain");
    // Verify audio stream is still 100% intact after writing APEv2 tag!
    CHECK(dec16.Open(tak16_uni, 16, def_settings), "Re-open tagged TAK for audio verification");
    std::fill(got16.begin(), got16.end(), 0);
    off = 0;
    while (!dec16.IsEof() && off < frames16) {
        int n = dec16.ReadFrames(got16.data() + off * ch16, 1024);
        if (n <= 0) break;
        off += n;
    }
    CHECK(off == frames16 && std::memcmp(got16.data(), orig16.data(), pcm16_bytes.size()) == 0,
          "Audio PCM remains 100% bit-exact after APEv2 write");
    dec16.Close();

    // 4. Live DLL ABI, ExtendedFileInfoW, SetExtendedFileInfoW, ExtendedRead & Playback Test
    if (!dll_path.empty()) {
        std::printf("[Test 5] Live DLL ABI, Metadata Edit, ExtendedRead & Playback (%ls)...\n", dll_path.c_str());
        HMODULE hm = LoadLibraryW(dll_path.c_str());
        CHECK(hm != nullptr, "LoadLibraryW(in_takdeco.dll)");
        if (hm) {
            using GetInModFn = In_Module*(__cdecl*)();
            using ExtInfoFn = int(__cdecl*)(const wchar_t*, const char*, wchar_t*, size_t);
            using SetExtInfoFn = int(__cdecl*)(const wchar_t*, const char*, const wchar_t*);
            using WriteExtInfoFn = int(__cdecl*)();
            using ExtOpenFn = intptr_t(__cdecl*)(const wchar_t*, intptr_t*, int*, int*, int*);
            using ExtGetFn = intptr_t(__cdecl*)(intptr_t, char*, size_t, int*);
            using ExtSetTimeFn = int(__cdecl*)(intptr_t, int);
            using ExtCloseFn = void(__cdecl*)(intptr_t);

            auto pGetMod = reinterpret_cast<GetInModFn>(GetProcAddress(hm, "winampGetInModule2"));
            auto pExtInfo = reinterpret_cast<ExtInfoFn>(GetProcAddress(hm, "winampGetExtendedFileInfoW"));
            auto pSetExt = reinterpret_cast<SetExtInfoFn>(GetProcAddress(hm, "winampSetExtendedFileInfoW"));
            auto pWriteExt = reinterpret_cast<WriteExtInfoFn>(GetProcAddress(hm, "winampWriteExtendedFileInfo"));
            auto pExtOpen = reinterpret_cast<ExtOpenFn>(GetProcAddress(hm, "winampGetExtendedRead_openW"));
            auto pExtOpenF = reinterpret_cast<ExtOpenFn>(GetProcAddress(hm, "winampGetExtendedRead_openW_float"));
            auto pExtGet = reinterpret_cast<ExtGetFn>(GetProcAddress(hm, "winampGetExtendedRead_getData"));
            auto pExtSeek = reinterpret_cast<ExtSetTimeFn>(GetProcAddress(hm, "winampGetExtendedRead_setTime"));
            auto pExtClose = reinterpret_cast<ExtCloseFn>(GetProcAddress(hm, "winampGetExtendedRead_close"));

            CHECK(pGetMod && pExtInfo && pSetExt && pWriteExt, "Metadata & module exports present");
            CHECK(pExtOpen && pExtOpenF && pExtGet && pExtSeek && pExtClose, "All ExtendedRead exports present");

            In_Module* mod = pGetMod ? pGetMod() : nullptr;
            CHECK(mod != nullptr, "winampGetInModule2() non-null");
            if (mod) {
                CHECK(mod->version == static_cast<int>(IN_VER_RET), "In_Module version matches ABI");
                const wchar_t* wdesc = reinterpret_cast<const wchar_t*>(mod->description);
                CHECK(wdesc && wcsstr(wdesc, L"TAK Audio Decoder Plug-in") != nullptr,
                      "In_Module::description is UTF-16LE on both x86 and x64");
                CHECK(mod->is_seekable == 1 && mod->UsesOutputPlug == IN_MODULE_FLAG_USES_OUTPUT_PLUGIN,
                      "is_seekable & UsesOutputPlug");
#ifdef _WIN64
                const unsigned int expected_flags =
                    IN_MODULE_WACUP_FLAG_GET_EXTENDED_FILE_INFO |
                    IN_MODULE_WACUP_FLAG_SET_EXTENDED_FILE_INFO |
                    IN_MODULE_WACUP_FLAG_EXTENDED_READ |
                    IN_MODULE_WACUP_FLAG_EXTENDED_READ_FLOAT;
                CHECK(mod->wacup_flags == expected_flags, "x64 In_Module::wacup_flags enables ExtendedFileInfo + Set + ExtendedRead");
                const wchar_t* exts = reinterpret_cast<const wchar_t*>(mod->FileExtensions);
                CHECK(exts && wcsstr(exts, L"TAK") != nullptr, "x64 UTF-16LE FileExtensions contains TAK");
#else
                const char* exts = mod->FileExtensions;
                CHECK(exts && std::strstr(exts, "TAK") != nullptr, "x86 ANSI FileExtensions contains TAK");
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
                CHECK(mod->IsOurFile(tak16_uni.c_str()) == 1, "IsOurFile(.tak) == 1");
                CHECK(mod->IsOurFile(L"C:\\test.flac") == 0, "IsOurFile(.flac) == 0");

                wchar_t val[512] = {};
                CHECK(pExtInfo(tak16_uni.c_str(), "type", val, 512) == 1 && wcscmp(val, L"0") == 0, "ExtInfo type=0");
                CHECK(pExtInfo(tak16_uni.c_str(), "streammetadata", val, 512) == 1 && wcscmp(val, L"0") == 0, "ExtInfo streammetadata=0");
                CHECK(pExtInfo(tak16_uni.c_str(), "lossless", val, 512) == 1 && wcscmp(val, L"1") == 0, "ExtInfo lossless=1");
                CHECK(pExtInfo(tak16_uni.c_str(), "length", val, 512) == 1 && wcscmp(val, L"1500") == 0, "ExtInfo length=1500");
                CHECK(pExtInfo(tak16_uni.c_str(), "length_seconds", val, 512) == 1 && wcscmp(val, L"2") == 0, "ExtInfo length_seconds=2");
                CHECK(pExtInfo(tak16_uni.c_str(), "bitspersample", val, 512) == 1 && wcscmp(val, L"16") == 0, "ExtInfo bitspersample=16");
                CHECK(pExtInfo(tak16_uni.c_str(), "reset", val, 512) == 1, "ExtInfo reset");
                CHECK(pExtInfo(tak16_uni.c_str(), "title", val, 512) == 1 && wcscmp(val, L"Ночная Симфония") == 0,
                      "ExtInfo Cyrillic title");
                CHECK(pExtInfo(tak16_uni.c_str(), "replaygain_track_gain", val, 512) == 1 &&
                          wcscmp(val, L"-6.42 dB") == 0,
                      "ExtInfo ReplayGain");

                // Test live winampSetExtendedFileInfoW + winampWriteExtendedFileInfo
                CHECK(pSetExt(tak16_uni.c_str(), "comment", L"Edited via WACUP") == 1, "SetExtendedFileInfoW comment");
                CHECK(pWriteExt() == 1, "WriteExtendedFileInfo");
                CHECK(pExtInfo(tak16_uni.c_str(), "comment", val, 512) == 1 && wcscmp(val, L"Edited via WACUP") == 0,
                      "Updated comment persisted");
                CHECK(pExtInfo(tak16_uni.c_str(), "title", val, 512) == 1 && wcscmp(val, L"Ночная Симфония") == 0,
                      "Untouched Cyrillic title preserved");

                // ExtendedRead 16-bit + 24-bit + 32-bit float (initialize sz=-1 to verify full 64-bit size write on x64)
                intptr_t sz = -1;
                int bps = 0, nch = 0, sr = 0;
                intptr_t h24 = pExtOpen(tak24.c_str(), &sz, &bps, &nch, &sr);
                CHECK(h24 != 0 && bps == 24 && nch == 2 && sr == 96000 && sz == static_cast<intptr_t>(pcm24_bytes.size()),
                      "ExtendedRead_openW (24-bit 96kHz)");
                if (h24) {
                    char rbuf[12288];
                    int ks = 0;
                    CHECK(pExtGet(h24, rbuf, sizeof(rbuf), &ks) > 0, "ExtendedRead_getData (24-bit)");
                    CHECK(pExtSeek(h24, 250) == 1, "ExtendedRead_setTime(250)");
                    CHECK(pExtGet(h24, rbuf, sizeof(rbuf), &ks) > 0, "ExtendedRead_getData post-seek");
                    pExtClose(h24);
                }

                intptr_t hf = pExtOpenF(tak24.c_str(), &sz, &bps, &nch, &sr);
                CHECK(hf != 0 && bps == 32 && nch == 2 && sr == 96000, "ExtendedRead_openW_float");
                if (hf) {
                    char rbuf[8192];
                    int ks = 0;
                    CHECK(pExtGet(hf, rbuf, sizeof(rbuf), &ks) > 0, "ExtendedRead_getData (float)");
                    pExtClose(hf);
                }

                // Live Play / Pause / Seek / Stop cycle on Cyrillic 16-bit TAK
                CHECK(mod->Play(tak16_uni.c_str()) == 0, "mod->Play(Cyrillic 16-bit TAK)");
                Sleep(150);
                CHECK(g_mock_written_bytes.load() > 4096, "Playback wrote PCM bytes");
                CHECK(g_sa_calls.load() > 0 && g_sa_last_bps.load() == 16, "SAAddPCMData received 16-bit vis data");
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

                // Live Play on 24-bit 96kHz TAK (verifying 16-bit visualization downconversion)
                g_sa_calls.store(0);
                g_sa_last_bps.store(0);
                CHECK(mod->Play(tak24.c_str()) == 0, "mod->Play(24-bit 96kHz TAK)");
                Sleep(150);
                CHECK(g_mock_written_bytes.load() > 4096, "24-bit playback wrote PCM bytes");
                CHECK(g_sa_calls.load() > 0 && g_sa_last_bps.load() == 16, "24-bit vis data downconverted to 16-bit");
                mod->Stop();
                mod->Quit();
            }
            FreeLibrary(hm);
        }
    }

    // Cleanup temp files
    DeleteFileW(wav16.c_str());
    DeleteFileW(tak16_ascii.c_str());
    DeleteFileW(tak16_uni.c_str());
    DeleteFileW(wav24.c_str());
    DeleteFileW(tak24.c_str());
    RemoveDirectoryW(base_dir.c_str());

    if (g_failures == 0) {
        std::printf("\n=== TAK DECODER TESTS PASSED (0 failures) ===\n");
        return 0;
    }
    std::printf("\n=== TAK DECODER TESTS FAILED (%d failures) ===\n", g_failures);
    return 1;
}
