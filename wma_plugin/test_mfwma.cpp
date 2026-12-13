#define UNICODE_INPUT_PLUGIN

#include "../sdk/Winamp/in2.h"
#include "../sdk/Winamp/out.h"
#include "asf_tag.h"
#include "wma_mf_decoder.h"

#include <windows.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_pass = 0;
int g_fail = 0;

void Check(bool cond, const char* msg) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::printf("  [FAIL] %s\n", msg);
    }
}

void PushLE16(std::vector<uint8_t>& b, uint16_t v) {
    b.push_back(static_cast<uint8_t>(v & 0xFF));
    b.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void PushLE32(std::vector<uint8_t>& b, uint32_t v) {
    PushLE16(b, static_cast<uint16_t>(v & 0xFFFF));
    PushLE16(b, static_cast<uint16_t>((v >> 16) & 0xFFFF));
}

void PushLE64(std::vector<uint8_t>& b, uint64_t v) {
    PushLE32(b, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    PushLE32(b, static_cast<uint32_t>((v >> 32) & 0xFFFFFFFFULL));
}

void PushGuid(std::vector<uint8_t>& b, const GUID& g) {
    const auto* p = reinterpret_cast<const uint8_t*>(&g);
    b.insert(b.end(), p, p + 16);
}

void PushUtf16Z(std::vector<uint8_t>& b, const std::wstring& s) {
    for (wchar_t c : s) PushLE16(b, static_cast<uint16_t>(c));
    PushLE16(b, 0);
}

std::vector<uint8_t> WrapAsfObj(const GUID& g, const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> out;
    PushGuid(out, g);
    PushLE64(out, 24ULL + payload.size());
    out.insert(out.end(), payload.begin(), payload.end());
    return out;
}

bool WriteSyntheticAsfHeaderFile(const std::wstring& path) {
    constexpr GUID kHdr = {0x75B22630, 0x668E, 0x11CF, {0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C}};
    constexpr GUID kFileProp = {0x8CABDCA1, 0xA947, 0x11CF, {0x8E, 0xE4, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65}};
    constexpr GUID kStreamProp = {0xB7DC0791, 0xA9B7, 0x11CF, {0x8E, 0xE6, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65}};
    constexpr GUID kAudioMedia = {0xF8699E40, 0x5B4D, 0x11CF, {0xA8, 0xFD, 0x00, 0x80, 0x5F, 0x5C, 0x44, 0x2B}};
    constexpr GUID kContentDesc = {0x75B22633, 0x668E, 0x11CF, {0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C}};
    constexpr GUID kExtDesc = {0xD2D0A440, 0xE307, 0x11D2, {0x97, 0xF0, 0x00, 0xA0, 0xC9, 0x5E, 0xA8, 0x50}};
    constexpr GUID kHdrExt = {0x5FBF03B5, 0xA92E, 0x11CF, {0x8E, 0xE3, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65}};
    constexpr GUID kMetaLib = {0x44231C94, 0x9498, 0x49D1, {0xA1, 0x41, 0x1D, 0x13, 0x4E, 0x45, 0x70, 0x54}};

    // 1. File Properties: play_dur = 185s + 3s preroll = 188s -> net 185000 ms
    std::vector<uint8_t> fp(80, 0);
    auto write64 = [&](size_t off, uint64_t v) {
        for (int i = 0; i < 8; ++i) fp[off + i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFF);
    };
    write64(40, 188000ULL * 10000ULL);
    write64(56, 3000ULL);  // 3000 ms preroll

    // 2. Stream Properties: WMA Lossless (0x0163), 96000 Hz, 24-bit, 2 ch, 125000 B/s (1000 kbps)
    std::vector<uint8_t> sp;
    PushGuid(sp, kAudioMedia);
    sp.insert(sp.end(), 16, 0);  // error correction
    PushLE64(sp, 0);             // time offset
    PushLE32(sp, 18);            // type-specific len
    PushLE32(sp, 0);             // err corr len
    PushLE16(sp, 1);             // flags
    PushLE32(sp, 0);             // reserved
    PushLE16(sp, 0x0163u);       // WMA Lossless
    PushLE16(sp, 2);             // channels
    PushLE32(sp, 96000);         // sample rate
    PushLE32(sp, 125000);        // avg bytes/sec (1000 kbps)
    PushLE16(sp, 6);             // block align
    PushLE16(sp, 24);            // bits per sample
    PushLE16(sp, 0);             // cbSize

    // 3. Content Description
    std::vector<uint8_t> ct_t, ct_a, ct_c, ct_d;
    PushUtf16Z(ct_t, L"Black Betty '33");
    PushUtf16Z(ct_a, L"James 'Iron Head' Baker");
    PushUtf16Z(ct_c, L"Public Domain");
    PushUtf16Z(ct_d, L"Lossless 24/96 Archive");
    std::vector<uint8_t> cd;
    PushLE16(cd, static_cast<uint16_t>(ct_t.size()));
    PushLE16(cd, static_cast<uint16_t>(ct_a.size()));
    PushLE16(cd, static_cast<uint16_t>(ct_c.size()));
    PushLE16(cd, static_cast<uint16_t>(ct_d.size()));
    PushLE16(cd, 0);
    cd.insert(cd.end(), ct_t.begin(), ct_t.end());
    cd.insert(cd.end(), ct_a.begin(), ct_a.end());
    cd.insert(cd.end(), ct_c.begin(), ct_c.end());
    cd.insert(cd.end(), ct_d.begin(), ct_d.end());

    // 4. Extended Content Description
    std::vector<uint8_t> ecd;
    PushLE16(ecd, 6);
    auto add_ecd_str = [&](const std::wstring& k, const std::wstring& v) {
        std::vector<uint8_t> kb, vb;
        PushUtf16Z(kb, k);
        PushUtf16Z(vb, v);
        PushLE16(ecd, static_cast<uint16_t>(kb.size()));
        ecd.insert(ecd.end(), kb.begin(), kb.end());
        PushLE16(ecd, 0);
        PushLE16(ecd, static_cast<uint16_t>(vb.size()));
        ecd.insert(ecd.end(), vb.begin(), vb.end());
    };
    auto add_ecd_dword = [&](const std::wstring& k, uint32_t v) {
        std::vector<uint8_t> kb;
        PushUtf16Z(kb, k);
        PushLE16(ecd, static_cast<uint16_t>(kb.size()));
        ecd.insert(ecd.end(), kb.begin(), kb.end());
        PushLE16(ecd, 3);
        PushLE16(ecd, 4);
        PushLE32(ecd, v);
    };
    add_ecd_str(L"WM/AlbumTitle", L"Deep River \"100%\" [WMA]");
    add_ecd_str(L"WM/TrackNumber", L"2/20");
    add_ecd_str(L"WM/PartOfSet", L"1/2");
    add_ecd_str(L"WM/Year", L"2000");
    add_ecd_dword(L"WM/SharedUserRating", 75);
    add_ecd_str(L"replaygain_track_gain", L"-6.25 dB");

    // 5. Header Extension -> Metadata Library Object (WM/AlbumArtist + WM/Picture JPEG)
    std::vector<uint8_t> ml;
    PushLE16(ml, 2);
    {
        std::vector<uint8_t> kb, vb;
        PushUtf16Z(kb, L"WM/AlbumArtist");
        PushUtf16Z(vb, L"Various Artists");
        PushLE16(ml, 0);
        PushLE16(ml, 0);
        PushLE16(ml, static_cast<uint16_t>(kb.size()));
        PushLE16(ml, 0);
        PushLE32(ml, static_cast<uint32_t>(vb.size()));
        ml.insert(ml.end(), kb.begin(), kb.end());
        ml.insert(ml.end(), vb.begin(), vb.end());
    }
    {
        std::vector<uint8_t> kb, pic;
        PushUtf16Z(kb, L"WM/Picture");
        pic.push_back(3);          // Front Cover
        PushLE32(pic, 4);          // 4-byte fake JPEG header
        PushUtf16Z(pic, L"image/jpeg");
        PushUtf16Z(pic, L"Cover");
        pic.push_back(0xFF);
        pic.push_back(0xD8);
        pic.push_back(0xFF);
        pic.push_back(0xE0);
        PushLE16(ml, 0);
        PushLE16(ml, 0);
        PushLE16(ml, static_cast<uint16_t>(kb.size()));
        PushLE16(ml, 1);  // Binary
        PushLE32(ml, static_cast<uint32_t>(pic.size()));
        ml.insert(ml.end(), kb.begin(), kb.end());
        ml.insert(ml.end(), pic.begin(), pic.end());
    }
    auto ml_obj = WrapAsfObj(kMetaLib, ml);
    std::vector<uint8_t> he(18, 0);
    PushLE32(he, static_cast<uint32_t>(ml_obj.size()));
    he.insert(he.end(), ml_obj.begin(), ml_obj.end());

    std::vector<uint8_t> body;
    for (const auto& obj : {WrapAsfObj(kFileProp, fp), WrapAsfObj(kStreamProp, sp),
                            WrapAsfObj(kContentDesc, cd), WrapAsfObj(kExtDesc, ecd),
                            WrapAsfObj(kHdrExt, he)}) {
        body.insert(body.end(), obj.begin(), obj.end());
    }

    std::vector<uint8_t> file;
    PushGuid(file, kHdr);
    PushLE64(file, 30ULL + body.size());
    PushLE32(file, 5);  // 5 child objects
    file.push_back(1);
    file.push_back(2);
    file.insert(file.end(), body.begin(), body.end());

    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD wr = 0;
    bool ok = WriteFile(h, file.data(), static_cast<DWORD>(file.size()), &wr, nullptr) && wr == file.size();
    CloseHandle(h);
    return ok;
}

bool GenerateRealTestWma(const std::wstring& path) {
    HMODULE h_mf = LoadLibraryW(L"mf.dll");
    HMODULE h_mfplat = LoadLibraryW(L"mfplat.dll");
    HMODULE h_mfrw = LoadLibraryW(L"mfreadwrite.dll");
    if (!h_mf || !h_mfplat || !h_mfrw) return false;

    typedef HRESULT (WINAPI *MFStartupFn)(ULONG, DWORD);
    typedef HRESULT (WINAPI *MFCreateMediaTypeFn)(IMFMediaType**);
    typedef HRESULT (WINAPI *MFCreateSampleFn)(IMFSample**);
    typedef HRESULT (WINAPI *MFCreateMemBufFn)(DWORD, IMFMediaBuffer**);
    typedef HRESULT (WINAPI *MFCreateSinkWriterFn)(LPCWSTR, IMFByteStream*, IMFAttributes*, IMFSinkWriter**);
    typedef HRESULT (WINAPI *MFTranscodeGetAudioOutFn)(REFGUID, DWORD, IMFAttributes*, IMFCollection**);

    auto fn_startup = reinterpret_cast<MFStartupFn>(GetProcAddress(h_mfplat, "MFStartup"));
    auto fn_mt = reinterpret_cast<MFCreateMediaTypeFn>(GetProcAddress(h_mfplat, "MFCreateMediaType"));
    auto fn_smp = reinterpret_cast<MFCreateSampleFn>(GetProcAddress(h_mfplat, "MFCreateSample"));
    auto fn_buf = reinterpret_cast<MFCreateMemBufFn>(GetProcAddress(h_mfplat, "MFCreateMemoryBuffer"));
    auto fn_sw = reinterpret_cast<MFCreateSinkWriterFn>(GetProcAddress(h_mfrw, "MFCreateSinkWriterFromURL"));
    auto fn_avail = reinterpret_cast<MFTranscodeGetAudioOutFn>(GetProcAddress(h_mf, "MFTranscodeGetAudioOutputAvailableTypes"));
    if (!fn_startup || !fn_mt || !fn_smp || !fn_buf || !fn_sw || !fn_avail) return false;

    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    bool did_com = (com_hr == S_OK || com_hr == S_FALSE);
    fn_startup(MF_VERSION, MFSTARTUP_LITE);

    IMFSinkWriter* writer = nullptr;
    HRESULT hr = fn_sw(path.c_str(), nullptr, nullptr, &writer);
    bool ok = false;
    if (SUCCEEDED(hr) && writer) {
        IMFMediaType* out_mt = nullptr;
        IMFMediaType* in_mt = nullptr;
        DWORD stream_idx = 0;

        IMFCollection* avail = nullptr;
        if (SUCCEEDED(fn_avail(MFAudioFormat_WMAudioV8, MFT_ENUM_FLAG_ALL, nullptr, &avail)) && avail) {
            DWORD cnt = 0;
            avail->GetElementCount(&cnt);
            for (DWORD i = 0; i < cnt; ++i) {
                IUnknown* unk = nullptr;
                if (SUCCEEDED(avail->GetElement(i, &unk)) && unk) {
                    IMFMediaType* cand = nullptr;
                    if (SUCCEEDED(unk->QueryInterface(IID_IMFMediaType, reinterpret_cast<void**>(&cand))) && cand) {
                        UINT32 ch = 0, sr = 0, bps = 0;
                        cand->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
                        cand->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
                        cand->GetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &bps);
                        if (ch == 2 && sr == 44100 && bps >= 12000 && bps <= 32000) {
                            out_mt = cand;
                            unk->Release();
                            break;
                        }
                        cand->Release();
                    }
                    unk->Release();
                }
            }
            avail->Release();
        }

        if (out_mt && SUCCEEDED(fn_mt(&in_mt))) {
            in_mt->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            in_mt->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
            in_mt->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            in_mt->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 44100);
            in_mt->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            in_mt->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
            in_mt->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 44100 * 4);

            if (SUCCEEDED(writer->AddStream(out_mt, &stream_idx)) &&
                SUCCEEDED(writer->SetInputMediaType(stream_idx, in_mt, nullptr)) &&
                SUCCEEDED(writer->BeginWriting())) {
                constexpr int kSr = 44100;
                constexpr int kSec = 4;
                constexpr int kChunk = 4410;  // 100 ms
                int64_t pos = 0;
                ok = true;
                for (int c = 0; c < kSec * 10; ++c) {
                    IMFSample* smp = nullptr;
                    IMFMediaBuffer* mb = nullptr;
                    DWORD bytes = kChunk * 4;
                    if (FAILED(fn_smp(&smp)) || FAILED(fn_buf(bytes, &mb))) {
                        ok = false;
                        break;
                    }
                    BYTE* p = nullptr;
                    if (SUCCEEDED(mb->Lock(&p, nullptr, nullptr))) {
                        auto* s16 = reinterpret_cast<int16_t*>(p);
                        for (int i = 0; i < kChunk; ++i) {
                            double t = static_cast<double>(pos + i) / kSr;
                            double freq = (t < 2.0) ? 440.0 : 880.0;
                            int16_t v = static_cast<int16_t>(std::sin(2.0 * 3.141592653589793 * freq * t) * 18000.0);
                            s16[i * 2] = v;
                            s16[i * 2 + 1] = v;
                        }
                        mb->Unlock();
                        mb->SetCurrentLength(bytes);
                    }
                    smp->AddBuffer(mb);
                    smp->SetSampleTime((pos * 10000000LL) / kSr);
                    smp->SetSampleDuration((kChunk * 10000000LL) / kSr);
                    if (FAILED(writer->WriteSample(stream_idx, smp))) ok = false;
                    mb->Release();
                    smp->Release();
                    pos += kChunk;
                }
                if (ok && FAILED(writer->Finalize())) ok = false;
            }
        }
        if (out_mt) out_mt->Release();
        if (in_mt) in_mt->Release();
        writer->Release();
    }
    if (did_com) CoUninitialize();
    return ok;
}

// Mock Out_Module for live DLL playback test
std::atomic<int64_t> g_written_bytes{0};
std::atomic<int> g_out_sr{44100};
std::atomic<int> g_out_ch{2};
std::atomic<int> g_out_bps{16};
std::atomic<int> g_out_paused{0};
std::atomic<int> g_flush_ms{0};

int __cdecl MockOpen(int sr, int ch, int bps, int, int) {
    g_out_sr.store(sr);
    g_out_ch.store(ch);
    g_out_bps.store(bps);
    g_written_bytes.store(0);
    g_flush_ms.store(0);
    g_out_paused.store(0);
    return 50;
}
void __cdecl MockClose() {}
int __cdecl MockWrite(char*, int len) {
    if (len > 0) g_written_bytes.fetch_add(len);
    return 0;
}
int __cdecl MockCanWrite() { return 65536; }
int __cdecl MockIsPlaying() { return 0; }
int __cdecl MockPause(int p) { int prev = g_out_paused.exchange(p); return prev; }
void __cdecl MockSetVolume(int) {}
void __cdecl MockSetPan(int) {}
void __cdecl MockFlush(int t) { g_flush_ms.store(t); g_written_bytes.store(0); }
int __cdecl MockGetOutputTime() {
    int bpf = g_out_ch.load() * (g_out_bps.load() / 8);
    if (bpf <= 0 || g_out_sr.load() <= 0) return g_flush_ms.load();
    return g_flush_ms.load() + static_cast<int>((g_written_bytes.load() / bpf) * 1000LL / g_out_sr.load());
}
int __cdecl MockGetWrittenTime() { return MockGetOutputTime(); }

Out_Module g_mock_out = {
    OUT_VER,
    nullptr,
    0,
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
int __cdecl StubDspIsActive() { return 0; }
int __cdecl StubDspDoSamples(short*, int n, int, int, int) { return n; }
void __cdecl StubSetInfo(int, int, int, int) {}

LRESULT CALLBACK MockWndProc(HWND hw, UINT msg, WPARAM wp, LPARAM lp) {
    return DefWindowProcW(hw, msg, wp, lp);
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    std::wstring dll_path;
    if (argc >= 2 && argv[1][0]) {
        dll_path = argv[1];
    } else {
        wchar_t exe[MAX_PATH * 2] = {};
        GetModuleFileNameW(nullptr, exe, _countof(exe));
        std::wstring s(exe);
        auto sl = s.find_last_of(L"\\/");
        dll_path = (sl != std::wstring::npos ? s.substr(0, sl + 1) : L"") + L"in_mfwma.dll";
    }

    wchar_t tmp_dir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp_dir);
    std::wstring synth_asf = std::wstring(tmp_dir) + L"wacup_test_synth_asf.wma";
    std::wstring real_wma = std::wstring(tmp_dir) + L"wacup_test_real_mf_\x041A\x0438\x043D\x043E.wma";

    // [Test 1] Synthetic ASF Binary Header & Metadata Parser
    std::printf("[Test 1] Native ASF Header & Metadata Parser (Lossless 24/96 + Header Extension + Cover Art)...\n");
    Check(WriteSyntheticAsfHeaderFile(synth_asf), "Created synthetic ASF header file");
    wmaplugin::AsfTagCollection asf;
    Check(wmaplugin::ReadAsfHeaderAndTags(synth_asf, asf), "ReadAsfHeaderAndTags succeeded");
    Check(asf.has_header && asf.has_audio_stream && asf.is_lossless, "Detected WMA Lossless stream");
    Check(asf.codec_name == L"WMA Lossless", "Codec name is WMA Lossless");
    Check(asf.sample_rate == 96000 && asf.channels == 2 && asf.bits_per_sample == 24, "Parsed 96kHz 24-bit stereo");
    Check(asf.avg_bitrate_kbps == 1000, "Parsed 1000 kbps avg bitrate");
    Check(asf.duration_ms == 185000, "Parsed play_duration minus preroll (185000 ms)");
    Check(asf.cover_art.present && asf.cover_art.format_name == L"JPEG" && asf.cover_art.image_bytes == 4,
          "Parsed WM/Picture JPEG cover art from Metadata Library Object");
    std::wstring val;
    Check(asf.QueryExtendedField("title", val) && val == L"Black Betty '33", "Query title");
    Check(asf.QueryExtendedField("artist", val) && val == L"James 'Iron Head' Baker", "Query artist");
    Check(asf.QueryExtendedField("album", val) && val == L"Deep River \"100%\" [WMA]", "Query album");
    Check(asf.QueryExtendedField("albumartist", val) && val == L"Various Artists", "Query albumartist from Metadata Library");
    Check(asf.QueryExtendedField("track", val) && val == L"2", "Query track from 2/20");
    Check(asf.QueryExtendedField("tracks", val) && val == L"20", "Query totaltracks from 2/20");
    Check(asf.QueryExtendedField("disc", val) && val == L"1", "Query disc from 1/2");
    Check(asf.QueryExtendedField("discs", val) && val == L"2", "Query totaldiscs from 1/2");
    Check(asf.QueryExtendedField("year", val) && val == L"2000", "Query year");
    Check(asf.QueryExtendedField("rating", val) && val == L"4", "Query WMP rating 75 -> 4 stars");
    Check(asf.QueryExtendedField("replaygain_track_gain", val) && val == L"-6.25 dB", "Query ReplayGain");
    DeleteFileW(synth_asf.c_str());

    // [Test 2] Real Media Foundation WMA Encode, Decode, Seek & Float32
    std::printf("[Test 2] Real Media Foundation WMA Decode, Seek & 32-bit Float (Cyrillic path)...\n");
    DeleteFileW(real_wma.c_str());
    Check(GenerateRealTestWma(real_wma), "Generated real 4-second WMA via MF SinkWriter");
    wmaplugin::WmaFileInfo probe;
    Check(wmaplugin::ProbeWmaFileCached(real_wma, probe), "ProbeWmaFileCached on real WMA");
    Check(probe.sample_rate == 44100 && probe.channels == 2, "Probed 44100 Hz stereo");
    Check(probe.duration_ms >= 3500 && probe.duration_ms <= 4600, "Probed duration ~4000 ms");

    {
        wmaplugin::WmaStreamDecoder dec;
        Check(dec.Open(real_wma, 16, false, false), "WmaStreamDecoder::Open 16-bit PCM");
        std::vector<int16_t> pcm(4410 * 2);
        int got = dec.ReadFrames(pcm.data(), 4410);
        Check(got == 4410, "Decoded 4410 PCM frames");
        int peak = 0;
        for (int16_t s : pcm) peak = std::max(peak, std::abs(static_cast<int>(s)));
        Check(peak > 3000, "Decoded non-silent WMA audio signal");

        Check(dec.SeekMs(2500), "SeekMs(2500) succeeded");
        got = dec.ReadFrames(pcm.data(), 4410);
        Check(got > 0, "Decoded frames after seek to 2500 ms");
        dec.Close();
    }
    {
        wmaplugin::WmaStreamDecoder fdec;
        Check(fdec.Open(real_wma, 32, true, false), "WmaStreamDecoder::Open 32-bit float");
        Check(fdec.OutputBps() == 32 && fdec.IsFloatOutput(), "Float output configured");
        std::vector<float> fpcm(2048 * 2);
        int got = fdec.ReadFrames(fpcm.data(), 2048);
        Check(got == 2048, "Decoded 2048 float32 frames");
        float fpeak = 0.0f;
        for (float s : fpcm) fpeak = std::max(fpeak, std::fabs(s));
        Check(fpeak > 0.1f && fpeak <= 1.5f, "Float32 samples in valid amplitude range");
        fdec.Close();
    }

    // [Test 3] Live DLL ABI, Shell Tag Write/Read Round-Trip, ExtendedRead (intptr_t*) & Playback
    std::printf("[Test 3] Live DLL ABI, Tag Round-Trip, ExtendedRead (intptr_t*) & Playback (%ls)...\n", dll_path.c_str());
    HMODULE hDll = LoadLibraryW(dll_path.c_str());
    Check(hDll != nullptr, "LoadLibraryW(in_mfwma.dll)");
    if (hDll) {
        typedef In_Module* (__cdecl *GetInModFn)();
        typedef int (__cdecl *GetExtInfoWFn)(const wchar_t*, const char*, wchar_t*, size_t);
        typedef int (__cdecl *SetExtInfoWFn)(const wchar_t*, const char*, const wchar_t*);
        typedef int (__cdecl *WriteExtInfoFn)();
        typedef intptr_t (__cdecl *ExtOpenWFn)(const wchar_t*, intptr_t*, int*, int*, int*);
        typedef intptr_t (__cdecl *ExtGetDataFn)(intptr_t, char*, size_t, int*);
        typedef int (__cdecl *ExtSetTimeFn)(intptr_t, int);
        typedef void (__cdecl *ExtCloseFn)(intptr_t);

        auto fn_mod = reinterpret_cast<GetInModFn>(GetProcAddress(hDll, "winampGetInModule2"));
        auto fn_get = reinterpret_cast<GetExtInfoWFn>(GetProcAddress(hDll, "winampGetExtendedFileInfoW"));
        auto fn_set = reinterpret_cast<SetExtInfoWFn>(GetProcAddress(hDll, "winampSetExtendedFileInfoW"));
        auto fn_wr = reinterpret_cast<WriteExtInfoFn>(GetProcAddress(hDll, "winampWriteExtendedFileInfo"));
        auto fn_open = reinterpret_cast<ExtOpenWFn>(GetProcAddress(hDll, "winampGetExtendedRead_openW"));
        auto fn_openf = reinterpret_cast<ExtOpenWFn>(GetProcAddress(hDll, "winampGetExtendedRead_openW_float"));
        auto fn_data = reinterpret_cast<ExtGetDataFn>(GetProcAddress(hDll, "winampGetExtendedRead_getData"));
        auto fn_time = reinterpret_cast<ExtSetTimeFn>(GetProcAddress(hDll, "winampGetExtendedRead_setTime"));
        auto fn_close = reinterpret_cast<ExtCloseFn>(GetProcAddress(hDll, "winampGetExtendedRead_close"));

        Check(fn_mod && fn_get && fn_set && fn_wr && fn_open && fn_openf && fn_data && fn_time && fn_close,
              "All required exports present");

        In_Module* mod = fn_mod ? fn_mod() : nullptr;
        Check(mod != nullptr, "winampGetInModule2() non-null");
        if (mod) {
            Check(mod->version == static_cast<int>(IN_VER_RET), "In_Module version matches architecture");
#ifdef _WIN64
            Check(std::wcscmp(reinterpret_cast<const wchar_t*>(mod->FileExtensions), L"WMA") == 0,
                  "x64 FileExtensions is UTF-16LE 'WMA'");
#else
            Check(std::strcmp(mod->FileExtensions, "WMA") == 0, "x86 FileExtensions is ANSI 'WMA'");
#endif
            Check(mod->IsOurFile(real_wma.c_str()) == 1, "IsOurFile returns 1 for .wma");
            Check(mod->IsOurFile(L"http://example.com/stream.wma") == 0, "IsOurFile returns 0 for URL");
            Check(mod->IsOurFile(L"C:\\Music\\track.mp3") == 0, "IsOurFile returns 0 for .mp3");

            // Shell tag write + ASF readback round-trip
            Check(fn_set(real_wma.c_str(), "title", L"Windows 'Media' 100%") == 1, "Set title");
            Check(fn_set(real_wma.c_str(), "artist", L"O'Brien & \x041A\x0438\x043D\x043E") == 1, "Set artist Cyrillic+apostrophe");
            Check(fn_set(real_wma.c_str(), "album", L"Audit WMA: \"ASF\" [x64]") == 1, "Set album quotes+brackets");
            Check(fn_set(real_wma.c_str(), "year", L"2026") == 1, "Set year");
            Check(fn_set(real_wma.c_str(), "track", L"3") == 1, "Set track");
            Check(fn_wr() == 1, "winampWriteExtendedFileInfo committed tags");

            wchar_t buf[256] = {};
            Check(fn_get(real_wma.c_str(), "title", buf, 256) == 1 && std::wcscmp(buf, L"Windows 'Media' 100%") == 0,
                  "Readback title matches");
            Check(fn_get(real_wma.c_str(), "artist", buf, 256) == 1 && std::wcscmp(buf, L"O'Brien & \x041A\x0438\x043D\x043E") == 0,
                  "Readback Cyrillic artist matches");
            Check(fn_get(real_wma.c_str(), "album", buf, 256) == 1 && std::wcscmp(buf, L"Audit WMA: \"ASF\" [x64]") == 0,
                  "Readback album matches");
            Check(fn_get(real_wma.c_str(), "year", buf, 256) == 1 && std::wcscmp(buf, L"2026") == 0, "Readback year");
            Check(fn_get(real_wma.c_str(), "track", buf, 256) == 1 && std::wcscmp(buf, L"3") == 0, "Readback track");
            Check(fn_get(real_wma.c_str(), "decoder", buf, 256) == 1 && std::wcsstr(buf, L"Media Foundation") != nullptr,
                  "Decoder field reports Media Foundation");

            // ExtendedRead intptr_t* size + canary check
            struct CanaryCheck {
                intptr_t sz;
                uint64_t canary;
            } cc = {-1, 0xCAFEBABE12345678ULL};
            int bps = 16, nch = 0, sr = 0;
            intptr_t h = fn_open(real_wma.c_str(), &cc.sz, &bps, &nch, &sr);
            Check(h != 0 && bps == 16 && nch == 2 && sr == 44100 && cc.sz > 0, "ExtendedRead_openW PCM");
            Check(cc.canary == 0xCAFEBABE12345678ULL, "ExtendedRead_openW did not clobber adjacent stack bytes");
            if (h) {
                char chunk[8192] = {};
                int kill = 0;
                intptr_t rd = fn_data(h, chunk, sizeof(chunk), &kill);
                Check(rd > 0, "ExtendedRead_getData returned PCM");
                Check(fn_time(h, 1500) == 1, "ExtendedRead_setTime(1500)");
                rd = fn_data(h, chunk, sizeof(chunk), &kill);
                Check(rd > 0, "ExtendedRead_getData after seek");
                fn_close(h);
            }

            // ExtendedRead float
            intptr_t fsz = -1;
            int fbps = 32, fnch = 0, fsr = 0;
            intptr_t fh = fn_openf(real_wma.c_str(), &fsz, &fbps, &fnch, &fsr);
            Check(fh != 0 && fbps == 32 && fnch == 2 && fsr == 44100, "ExtendedRead_openW_float");
            if (fh) {
                char fchunk[4096] = {};
                int kill = 0;
                Check(fn_data(fh, fchunk, sizeof(fchunk), &kill) > 0, "ExtendedRead float getData");
                fn_close(fh);
            }

            // Live playback lifecycle via mock Out_Module
            WNDCLASSW wc = {};
            wc.lpfnWndProc = MockWndProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"WmaPluginTestWnd";
            RegisterClassW(&wc);
            HWND hw = CreateWindowW(wc.lpszClassName, L"Test", 0, 0, 0, 0, 0, nullptr, nullptr, wc.hInstance, nullptr);

            mod->hMainWindow = hw;
            mod->hDllInstance = hDll;
            mod->outMod = &g_mock_out;
            mod->SAVSAInit = StubSAVSAInit;
            mod->SAVSADeInit = StubSAVSADeInit;
            mod->SAAddPCMData = StubSAAddPCMData;
            mod->dsp_isactive = StubDspIsActive;
            mod->dsp_dosamples = StubDspDoSamples;
            mod->SetInfo = StubSetInfo;

            Check(mod->Init() == IN_INIT_SUCCESS, "mod->Init()");
            Check(mod->Play(real_wma.c_str()) == 0, "mod->Play() returned 0");
            Sleep(250);
            Check(g_written_bytes.load() > 4096, "Playback thread pushed PCM samples to outMod");
            mod->SetOutputTime(2000);
            Sleep(200);
            Check(mod->GetOutputTime() >= 1900, "Seek moved playback time >= 1900 ms");
#ifdef _WIN64
            mod->Pause(1);
            Check(mod->IsPaused() == 1, "x64 Pause(1)");
            mod->Pause(0);
            Check(mod->IsPaused() == 0, "x64 Pause(0)");
#else
            mod->Pause();
            Check(mod->IsPaused() == 1, "x86 Pause()");
            mod->UnPause();
            Check(mod->IsPaused() == 0, "x86 UnPause()");
#endif
            mod->Stop();
            mod->Quit();
            DestroyWindow(hw);
        }
        FreeLibrary(hDll);
    }

    DeleteFileW(real_wma.c_str());

    if (g_fail == 0) {
        std::printf("\n=== WMA MEDIA FOUNDATION TESTS PASSED (%d passed, 0 failures) ===\n", g_pass);
        return 0;
    }
    std::printf("\n=== WMA MEDIA FOUNDATION TESTS FAILED (%d passed, %d failures) ===\n", g_pass, g_fail);
    return 1;
}
