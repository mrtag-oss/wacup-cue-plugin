#include "wma_mf_decoder.h"

#include <windows.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <mutex>
#include <unordered_map>

namespace wmaplugin {

namespace {

static const GUID kGuidNull = {};

// Standard MF WMA subtype GUIDs (defined explicitly to avoid MinGW header version gaps)
static const GUID kSubTypeWmaV8 = {
    0x00000161, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
static const GUID kSubTypeWmaV9Pro = {
    0x00000162, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
static const GUID kSubTypeWmaLossless = {
    0x00000163, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};
static const GUID kSubTypeWmaVoice = {
    0x0000000A, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71}};

typedef HRESULT (WINAPI *MFStartupFn)(ULONG Version, DWORD dwFlags);
typedef HRESULT (WINAPI *MFShutdownFn)();
typedef HRESULT (WINAPI *MFCreateMediaTypeFn)(IMFMediaType** ppMFType);
typedef HRESULT (WINAPI *MFCreateSourceReaderFromURLFn)(
    LPCWSTR pwszURL, IMFAttributes* pAttributes, IMFSourceReader** ppSourceReader);

struct MfRuntime {
    HMODULE h_mfplat = nullptr;
    HMODULE h_mfrw = nullptr;
    MFStartupFn startup = nullptr;
    MFShutdownFn shutdown = nullptr;
    MFCreateMediaTypeFn create_media_type = nullptr;
    MFCreateSourceReaderFromURLFn create_reader = nullptr;
    bool attempted = false;
    bool started = false;
    bool ready = false;
    HRESULT last_hr = S_OK;
};

std::mutex g_mf_mtx;
MfRuntime g_mf;

struct ScopedComInit {
    bool did_init = false;
    ScopedComInit() {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        did_init = (hr == S_OK || hr == S_FALSE);
    }
    ~ScopedComInit() {
        if (did_init) {
            CoUninitialize();
        }
    }
};

struct ProbeCacheEntry {
    uint64_t mtime = 0;
    uint64_t size = 0;
    WmaFileInfo info;
};

std::mutex g_cache_mtx;
std::unordered_map<std::wstring, ProbeCacheEntry> g_probe_cache;

std::wstring NormalizeCacheKey(const std::wstring& path) {
    if (path.empty()) return {};
    wchar_t buf[4096] = {};
    DWORD n = GetFullPathNameW(path.c_str(), _countof(buf), buf, nullptr);
    std::wstring out = (n > 0 && n < _countof(buf)) ? std::wstring(buf, n) : path;
    for (wchar_t& ch : out) {
        if (ch == L'/') ch = L'\\';
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return out;
}

int64_t Ts100nsToSamples(LONGLONG ts_100ns, int sample_rate) {
    if (ts_100ns <= 0 || sample_rate <= 0) return 0;
    return (static_cast<int64_t>(ts_100ns) * static_cast<int64_t>(sample_rate) + 5000000LL) / 10000000LL;
}

LONGLONG SamplesToTs100ns(int64_t samples, int sample_rate) {
    if (samples <= 0 || sample_rate <= 0) return 0;
    return static_cast<LONGLONG>((samples * 10000000LL) / static_cast<int64_t>(sample_rate));
}

int64_t QueryReaderDuration100ns(IMFSourceReader* reader) {
    PROPVARIANT var;
    PropVariantInit(&var);
    int64_t dur = 0;
    if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &var))) {
        if (var.vt == VT_UI8) dur = static_cast<int64_t>(var.uhVal.QuadPart);
        else if (var.vt == VT_I8) dur = static_cast<int64_t>(var.hVal.QuadPart);
        PropVariantClear(&var);
    }
    return dur;
}

void InspectNativeSubtype(IMFSourceReader* reader, int& out_src_bps, int& out_bitrate_kbps,
                          bool& out_lossless, std::wstring& out_codec_name, int& out_nat_ch) {
    out_src_bps = 16;
    out_bitrate_kbps = 0;
    out_lossless = false;
    out_codec_name = L"WMA";
    out_nat_ch = 0;

    IMFMediaType* nat = nullptr;
    if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &nat)) && nat) {
        UINT32 bps = 16, avg_bytes = 0, nch = 0;
        if (SUCCEEDED(nat->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bps)) &&
            (bps == 8 || bps == 16 || bps == 24 || bps == 32)) {
            out_src_bps = static_cast<int>(bps);
        }
        if (SUCCEEDED(nat->GetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &avg_bytes)) && avg_bytes > 0) {
            out_bitrate_kbps = static_cast<int>((static_cast<uint64_t>(avg_bytes) * 8ULL + 500ULL) / 1000ULL);
        }
        if (SUCCEEDED(nat->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &nch)) && nch > 0) {
            out_nat_ch = static_cast<int>(nch);
        }
        GUID subtype = kGuidNull;
        if (SUCCEEDED(nat->GetGUID(MF_MT_SUBTYPE, &subtype))) {
            if (IsEqualGUID(subtype, kSubTypeWmaLossless)) {
                out_lossless = true;
                out_codec_name = L"WMA Lossless";
            } else if (IsEqualGUID(subtype, kSubTypeWmaV9Pro)) {
                out_codec_name = L"WMA Pro";
            } else if (IsEqualGUID(subtype, kSubTypeWmaV8)) {
                out_codec_name = L"WMA Standard";
            } else if (IsEqualGUID(subtype, kSubTypeWmaVoice)) {
                out_codec_name = L"WMA Voice";
            }
        }
        nat->Release();
    }
}

bool ConfigureReaderOutput(IMFSourceReader* reader, int requested_bps, bool as_float, bool downmix_stereo,
                           int& out_sr, int& out_ch, int& out_src_bps, int& out_reader_bps,
                           bool& out_reader_float, bool& out_lossless, int& out_bitrate_kbps,
                           std::wstring& out_codec_name) {
    out_sr = 0;
    out_ch = 0;
    out_reader_bps = 16;
    out_reader_float = false;

    if (FAILED(reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE)) ||
        FAILED(reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE))) {
        return false;
    }

    int nat_ch = 0;
    InspectNativeSubtype(reader, out_src_bps, out_bitrate_kbps, out_lossless, out_codec_name, nat_ch);

    auto try_set_type = [&](const GUID& subtype, UINT32 bps, bool force_stereo) -> bool {
        IMFMediaType* partial = nullptr;
        if (FAILED(g_mf.create_media_type(&partial)) || !partial) return false;
        partial->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        partial->SetGUID(MF_MT_SUBTYPE, subtype);
        if (bps > 0) partial->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, bps);
        if (force_stereo) partial->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
        HRESULT hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, partial);
        partial->Release();
        return SUCCEEDED(hr);
    };

    const bool want_stereo = downmix_stereo && (nat_ch > 2);
    bool set_ok = false;

    if (as_float) {
        if (want_stereo && try_set_type(MFAudioFormat_Float, 32, true)) {
            set_ok = true;
            out_reader_float = true;
        } else if (try_set_type(MFAudioFormat_Float, 32, false)) {
            set_ok = true;
            out_reader_float = true;
        }
    }

    if (!set_ok) {
        UINT32 target_bps = 16;
        if (!as_float) {
            if (requested_bps == 24) target_bps = 24;
            else if (requested_bps == 16) target_bps = 16;
            else if (out_src_bps >= 24) target_bps = 24;
        } else if (out_src_bps >= 24) {
            target_bps = 24;
        }

        if (want_stereo && try_set_type(MFAudioFormat_PCM, target_bps, true)) {
            set_ok = true;
        } else if (want_stereo && target_bps != 16 && try_set_type(MFAudioFormat_PCM, 16, true)) {
            set_ok = true;
        } else if (try_set_type(MFAudioFormat_PCM, target_bps, false)) {
            set_ok = true;
        } else if (target_bps != 16 && try_set_type(MFAudioFormat_PCM, 16, false)) {
            set_ok = true;
        } else if (try_set_type(MFAudioFormat_PCM, 0, false)) {
            set_ok = true;
        }
    }

    if (!set_ok) return false;

    IMFMediaType* cur = nullptr;
    if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur)) || !cur) {
        return false;
    }
    UINT32 sr = 0, ch = 0, bps = 0;
    GUID cur_sub = kGuidNull;
    cur->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
    cur->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
    cur->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bps);
    cur->GetGUID(MF_MT_SUBTYPE, &cur_sub);
    cur->Release();

    if (sr == 0 || ch == 0 || (bps != 8 && bps != 16 && bps != 24 && bps != 32)) {
        return false;
    }
    out_sr = static_cast<int>(sr);
    out_ch = static_cast<int>(ch);
    out_reader_bps = static_cast<int>(bps);
    out_reader_float = IsEqualGUID(cur_sub, MFAudioFormat_Float) != FALSE;
    return true;
}

void ConvertPcmToFloat32(const uint8_t* src, int src_bps, size_t sample_count, float* dst) {
    if (src_bps == 16) {
        const auto* s16 = reinterpret_cast<const int16_t*>(src);
        constexpr float kScale = 1.0f / 32768.0f;
        for (size_t i = 0; i < sample_count; ++i) {
            dst[i] = static_cast<float>(s16[i]) * kScale;
        }
    } else if (src_bps == 24) {
        constexpr float kScale = 1.0f / 8388608.0f;
        for (size_t i = 0; i < sample_count; ++i) {
            int32_t v = static_cast<int32_t>(src[i * 3]) |
                        (static_cast<int32_t>(src[i * 3 + 1]) << 8) |
                        (static_cast<int32_t>(static_cast<int8_t>(src[i * 3 + 2])) << 16);
            dst[i] = static_cast<float>(v) * kScale;
        }
    } else if (src_bps == 32) {
        const auto* s32 = reinterpret_cast<const int32_t*>(src);
        constexpr float kScale = 1.0f / 2147483648.0f;
        for (size_t i = 0; i < sample_count; ++i) {
            dst[i] = static_cast<float>(s32[i]) * kScale;
        }
    } else if (src_bps == 8) {
        constexpr float kScale = 1.0f / 128.0f;
        for (size_t i = 0; i < sample_count; ++i) {
            dst[i] = static_cast<float>(static_cast<int>(src[i]) - 128) * kScale;
        }
    }
}

void ReleaseMfLibrariesLocked() {
    if (g_mf.h_mfrw) {
        FreeLibrary(g_mf.h_mfrw);
        g_mf.h_mfrw = nullptr;
    }
    if (g_mf.h_mfplat) {
        FreeLibrary(g_mf.h_mfplat);
        g_mf.h_mfplat = nullptr;
    }
    g_mf.startup = nullptr;
    g_mf.shutdown = nullptr;
    g_mf.create_media_type = nullptr;
    g_mf.create_reader = nullptr;
}

}  // namespace

bool IsWmaExtension(const wchar_t* path) {
    if (!path || !path[0]) return false;
    if (wcsstr(path, L"://") != nullptr) return false;
    const wchar_t* dot = wcsrchr(path, L'.');
    if (!dot || !dot[1]) return false;
    return _wcsicmp(dot, L".wma") == 0;
}

bool EnsureMfLoaded() {
    std::lock_guard<std::mutex> lock(g_mf_mtx);
    if (g_mf.attempted) {
        return g_mf.ready;
    }
    g_mf.attempted = true;

    ScopedComInit com;
    g_mf.h_mfplat = LoadLibraryW(L"mfplat.dll");
    g_mf.h_mfrw = LoadLibraryW(L"mfreadwrite.dll");
    if (!g_mf.h_mfplat || !g_mf.h_mfrw) {
        g_mf.last_hr = E_FAIL;
        ReleaseMfLibrariesLocked();
        return false;
    }

    g_mf.startup = reinterpret_cast<MFStartupFn>(GetProcAddress(g_mf.h_mfplat, "MFStartup"));
    g_mf.shutdown = reinterpret_cast<MFShutdownFn>(GetProcAddress(g_mf.h_mfplat, "MFShutdown"));
    g_mf.create_media_type = reinterpret_cast<MFCreateMediaTypeFn>(GetProcAddress(g_mf.h_mfplat, "MFCreateMediaType"));
    g_mf.create_reader = reinterpret_cast<MFCreateSourceReaderFromURLFn>(
        GetProcAddress(g_mf.h_mfrw, "MFCreateSourceReaderFromURL"));

    if (!g_mf.startup || !g_mf.create_media_type || !g_mf.create_reader) {
        g_mf.last_hr = E_NOINTERFACE;
        ReleaseMfLibrariesLocked();
        return false;
    }

    HRESULT hr = g_mf.startup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) {
        hr = g_mf.startup(0x00010070UL, MFSTARTUP_LITE);
    }
    g_mf.last_hr = hr;
    g_mf.started = SUCCEEDED(hr);
    g_mf.ready = g_mf.started;
    if (!g_mf.ready) {
        ReleaseMfLibrariesLocked();
    }
    return g_mf.ready;
}

void ShutdownMf() {
    std::lock_guard<std::mutex> lock(g_mf_mtx);
    if (g_mf.started && g_mf.shutdown) {
        g_mf.shutdown();
    }
    g_mf.started = false;
    g_mf.ready = false;
    g_mf.attempted = false;
    ReleaseMfLibrariesLocked();
}

bool IsMfReady() {
    return EnsureMfLoaded();
}

std::wstring GetMfStatusText() {
    if (EnsureMfLoaded()) {
        return L"Windows Media Foundation (mfplat.dll + mfreadwrite.dll): Ready";
    }
    HRESULT hr = E_FAIL;
    {
        std::lock_guard<std::mutex> lock(g_mf_mtx);
        hr = g_mf.last_hr;
    }
    wchar_t buf[160];
    _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                 L"Windows Media Foundation: UNAVAILABLE (hr=0x%08lX)",
                 static_cast<unsigned long>(hr));
    return buf;
}

void InvalidateWmaInfoCache(const std::wstring& path) {
    std::lock_guard<std::mutex> lock(g_cache_mtx);
    if (path.empty()) {
        g_probe_cache.clear();
    } else {
        g_probe_cache.erase(NormalizeCacheKey(path));
    }
}

bool ProbeWmaFileCached(const std::wstring& path, WmaFileInfo& out_info) {
    out_info = WmaFileInfo{};
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }

    uint64_t mtime = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                     static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
    uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
                     static_cast<uint64_t>(fad.nFileSizeLow);
    std::wstring key = NormalizeCacheKey(path);

    {
        std::lock_guard<std::mutex> lock(g_cache_mtx);
        auto it = g_probe_cache.find(key);
        if (it != g_probe_cache.end() && it->second.mtime == mtime && it->second.size == fsize) {
            out_info = it->second.info;
            return true;
        }
    }

    WmaFileInfo info;
    info.file_size = fsize;

    // Fast path: parse ASF binary headers & metadata tags directly (no COM / MF spin-up needed for ML scan)
    bool asf_ok = ReadAsfHeaderAndTags(path, info.tags);
    if (asf_ok) {
        info.sample_rate = info.tags.sample_rate;
        info.channels = info.tags.channels;
        info.bits_per_sample = info.tags.bits_per_sample;
        info.avg_bitrate_kbps = info.tags.avg_bitrate_kbps;
        info.duration_ms = info.tags.duration_ms;
        info.is_lossless = info.tags.is_lossless;
        info.is_vbr = info.tags.is_vbr;
        info.codec_name = info.tags.codec_name;
    }

    // Fallback / completion via Media Foundation when ASF headers omit audio stream props or duration
    if (info.sample_rate <= 0 || info.channels <= 0 || info.duration_ms <= 0) {
        if (!EnsureMfLoaded()) {
            if (!asf_ok || info.sample_rate <= 0 || info.channels <= 0) {
                return false;
            }
        } else {
            ScopedComInit com;
            IMFSourceReader* reader = nullptr;
            if (SUCCEEDED(g_mf.create_reader(path.c_str(), nullptr, &reader)) && reader) {
                int sr = 0, ch = 0, src_bps = 16, r_bps = 16, br = 0;
                bool r_flt = false, lossless = false;
                std::wstring codec;
                bool cfg_ok = ConfigureReaderOutput(reader, 0, false, false,
                                                    sr, ch, src_bps, r_bps, r_flt, lossless, br, codec);
                int64_t dur_100ns = cfg_ok ? QueryReaderDuration100ns(reader) : 0;
                reader->Release();
                if (cfg_ok && sr > 0 && ch > 0) {
                    if (info.sample_rate <= 0) info.sample_rate = sr;
                    if (info.channels <= 0) info.channels = ch;
                    if (src_bps > 0) info.bits_per_sample = src_bps;
                    if (info.avg_bitrate_kbps <= 0 && br > 0) info.avg_bitrate_kbps = br;
                    if (dur_100ns > 0 && info.duration_ms <= 0) {
                        info.duration_ms = static_cast<int>(dur_100ns / 10000LL);
                    }
                    if (lossless) info.is_lossless = true;
                    if (info.codec_name.empty() || info.codec_name == L"WMA") info.codec_name = codec;
                }
            }
        }
    }

    if (info.sample_rate <= 0 || info.channels <= 0) {
        return false;
    }
    if (info.codec_name.empty()) {
        info.codec_name = info.is_lossless ? L"WMA Lossless" : L"WMA";
    }
    if (info.duration_ms > 0) {
        info.total_samples = (static_cast<int64_t>(info.duration_ms) * static_cast<int64_t>(info.sample_rate)) / 1000LL;
        if (info.avg_bitrate_kbps <= 0 && fsize > 0) {
            info.avg_bitrate_kbps = static_cast<int>((fsize * 8ULL) / static_cast<uint64_t>(info.duration_ms));
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_cache_mtx);
        if (g_probe_cache.size() > 256) {
            g_probe_cache.clear();
        }
        g_probe_cache[key] = ProbeCacheEntry{mtime, fsize, info};
    }

    out_info = std::move(info);
    return true;
}

WmaStreamDecoder::WmaStreamDecoder() = default;

WmaStreamDecoder::~WmaStreamDecoder() {
    Close();
}

bool WmaStreamDecoder::Open(const std::wstring& path, int requested_bps, bool as_float, bool downmix_stereo) {
    Close();

    if (!EnsureMfLoaded()) {
        return false;
    }

    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (com_hr == S_OK || com_hr == S_FALSE) {
        com_init_thread_id_ = static_cast<uint32_t>(GetCurrentThreadId());
    }

    IMFSourceReader* reader = nullptr;
    HRESULT hr = g_mf.create_reader(path.c_str(), nullptr, &reader);
    if (FAILED(hr) || !reader) {
        Close();
        return false;
    }

    int sr = 0, ch = 0, src_bps = 16, r_bps = 16, br = 0;
    bool r_flt = false, lossless = false;
    std::wstring codec;
    if (!ConfigureReaderOutput(reader, requested_bps, as_float, downmix_stereo,
                               sr, ch, src_bps, r_bps, r_flt, lossless, br, codec)) {
        reader->Release();
        Close();
        return false;
    }

    int64_t dur_100ns = QueryReaderDuration100ns(reader);
    int dur_ms = (dur_100ns > 0) ? static_cast<int>(dur_100ns / 10000LL) : 0;
    int64_t total_smp = (dur_100ns > 0) ? Ts100nsToSamples(dur_100ns, sr) : 0;

    if (br <= 0 && dur_ms > 0) {
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
            uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
                             static_cast<uint64_t>(fad.nFileSizeLow);
            br = static_cast<int>((fsize * 8ULL) / static_cast<uint64_t>(dur_ms));
        }
    }

    reader_ = reader;
    sample_rate_ = sr;
    channels_ = ch;
    source_bps_ = src_bps;
    reader_bps_ = r_bps;
    reader_is_float_ = r_flt;
    output_float_ = as_float;
    output_bps_ = as_float ? 32 : r_bps;
    is_lossless_ = lossless;
    bitrate_kbps_ = br;
    duration_ms_ = dur_ms;
    total_samples_ = total_smp;
    cur_sample_ = 0;
    stream_eof_ = false;
    codec_name_ = std::move(codec);
    pcm_buf_.clear();
    pcm_read_pos_ = 0;
    return true;
}

void WmaStreamDecoder::Close() {
    if (reader_) {
        reader_->Release();
        reader_ = nullptr;
    }
    if (com_init_thread_id_ != 0 &&
        com_init_thread_id_ == static_cast<uint32_t>(GetCurrentThreadId())) {
        CoUninitialize();
        com_init_thread_id_ = 0;
    } else if (com_init_thread_id_ != 0) {
        com_init_thread_id_ = 0;
    }
    sample_rate_ = 0;
    channels_ = 0;
    source_bps_ = 16;
    output_bps_ = 16;
    reader_bps_ = 16;
    output_float_ = false;
    reader_is_float_ = false;
    is_lossless_ = false;
    bitrate_kbps_ = 0;
    duration_ms_ = 0;
    total_samples_ = 0;
    cur_sample_ = 0;
    stream_eof_ = false;
    codec_name_.clear();
    pcm_buf_.clear();
    pcm_read_pos_ = 0;
}

bool WmaStreamDecoder::SeekToSample(int64_t target_sample) {
    if (!reader_ || sample_rate_ <= 0 || channels_ <= 0) return false;
    if (target_sample < 0) target_sample = 0;
    const size_t reader_frame_bytes = static_cast<size_t>(channels_) * static_cast<size_t>(reader_bps_ / 8);
    if (reader_frame_bytes == 0) return false;

    pcm_buf_.clear();
    pcm_read_pos_ = 0;
    stream_eof_ = false;

    const LONGLONG target_100ns = SamplesToTs100ns(target_sample, sample_rate_);
    const LONGLONG prerolls[] = { 30000000LL, 120000000LL, -1LL };

    for (int attempt = 0; attempt < 3; ++attempt) {
        LONGLONG seek_ts = 0;
        if (target_sample > 0 && prerolls[attempt] >= 0 && target_100ns > prerolls[attempt]) {
            seek_ts = target_100ns - prerolls[attempt];
        }

        PROPVARIANT pos;
        PropVariantInit(&pos);
        pos.vt = VT_I8;
        pos.hVal.QuadPart = seek_ts;
        HRESULT hr = reader_->SetCurrentPosition(kGuidNull, pos);
        PropVariantClear(&pos);
        if (FAILED(hr)) return false;

        if (target_sample == 0) {
            cur_sample_ = 0;
            return true;
        }

        int64_t cur_frame = -1;
        bool need_wider = false;
        while (true) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            IMFSample* sample = nullptr;
            hr = reader_->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, &ts, &sample);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
                if (sample) sample->Release();
                return false;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                if (sample) sample->Release();
                stream_eof_ = true;
                cur_sample_ = target_sample;
                return true;
            }
            if (!sample) continue;

            IMFMediaBuffer* buf = nullptr;
            BYTE* data = nullptr;
            DWORD len = 0;
            bool locked = false;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                if (SUCCEEDED(buf->Lock(&data, nullptr, &len))) {
                    locked = true;
                }
            }
            if (!locked || !data || len < reader_frame_bytes) {
                if (locked) buf->Unlock();
                if (buf) buf->Release();
                sample->Release();
                continue;
            }

            const int64_t pkt_frames = static_cast<int64_t>(len / reader_frame_bytes);
            const int64_t ts_frame = Ts100nsToSamples(ts, sample_rate_);

            if (cur_frame < 0) {
                if (ts_frame > target_sample + static_cast<int64_t>(sample_rate_ / 20) &&
                    seek_ts > 0 && attempt < 2) {
                    buf->Unlock();
                    buf->Release();
                    sample->Release();
                    need_wider = true;
                    break;
                }
                cur_frame = ts_frame;
            } else if (std::abs(ts_frame - cur_frame) > static_cast<int64_t>(sample_rate_ / 10)) {
                cur_frame = ts_frame;
            }

            const int64_t pkt_end = cur_frame + pkt_frames;
            if (pkt_end > target_sample) {
                const int64_t skip = (target_sample > cur_frame) ? (target_sample - cur_frame) : 0;
                const size_t skip_bytes = static_cast<size_t>(skip) * reader_frame_bytes;
                const size_t keep_frames = static_cast<size_t>(pkt_frames - skip);
                if (keep_frames > 0) {
                    if (output_float_ && !reader_is_float_) {
                        size_t smp_cnt = keep_frames * static_cast<size_t>(channels_);
                        pcm_buf_.resize(smp_cnt * sizeof(float));
                        ConvertPcmToFloat32(data + skip_bytes, reader_bps_, smp_cnt,
                                            reinterpret_cast<float*>(pcm_buf_.data()));
                    } else {
                        size_t keep_bytes = keep_frames * reader_frame_bytes;
                        pcm_buf_.assign(data + skip_bytes, data + skip_bytes + keep_bytes);
                    }
                    pcm_read_pos_ = 0;
                }
                buf->Unlock();
                buf->Release();
                sample->Release();
                cur_sample_ = target_sample;
                return true;
            }

            cur_frame = pkt_end;
            buf->Unlock();
            buf->Release();
            sample->Release();
        }

        if (!need_wider) break;
    }
    return false;
}

bool WmaStreamDecoder::SeekMs(int target_ms) {
    if (!reader_ || sample_rate_ <= 0) return false;
    if (target_ms < 0) target_ms = 0;
    if (duration_ms_ > 0 && target_ms > duration_ms_) target_ms = duration_ms_;
    int64_t target_sample = (static_cast<int64_t>(target_ms) * static_cast<int64_t>(sample_rate_)) / 1000LL;
    return SeekToSample(target_sample);
}

bool WmaStreamDecoder::RefillBuffer() {
    if (!reader_ || stream_eof_) return false;
    const size_t reader_frame_bytes = static_cast<size_t>(channels_) * static_cast<size_t>(reader_bps_ / 8);
    if (reader_frame_bytes == 0) return false;

    pcm_buf_.clear();
    pcm_read_pos_ = 0;

    while (true) {
        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample* sample = nullptr;
        HRESULT hr = reader_->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, &ts, &sample);
        if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
            if (sample) sample->Release();
            stream_eof_ = true;
            return false;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            if (sample) sample->Release();
            stream_eof_ = true;
            return false;
        }
        if (!sample) continue;

        IMFMediaBuffer* buf = nullptr;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
            BYTE* data = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(buf->Lock(&data, nullptr, &len))) {
                bool got_frames = false;
                if (data && len >= reader_frame_bytes) {
                    size_t frames = static_cast<size_t>(len) / reader_frame_bytes;
                    if (output_float_ && !reader_is_float_) {
                        size_t smp_cnt = frames * static_cast<size_t>(channels_);
                        pcm_buf_.resize(smp_cnt * sizeof(float));
                        ConvertPcmToFloat32(data, reader_bps_, smp_cnt,
                                            reinterpret_cast<float*>(pcm_buf_.data()));
                    } else {
                        size_t aligned = frames * reader_frame_bytes;
                        pcm_buf_.assign(data, data + aligned);
                    }
                    pcm_read_pos_ = 0;
                    got_frames = true;
                }
                buf->Unlock();
                buf->Release();
                if (got_frames) {
                    sample->Release();
                    return true;
                }
            } else {
                buf->Release();
            }
        }
        sample->Release();
    }
}

int WmaStreamDecoder::ReadFrames(void* dst, int max_frames) {
    if (!reader_ || !dst || max_frames <= 0) return 0;
    const size_t out_frame_bytes = static_cast<size_t>(channels_) * static_cast<size_t>(output_bps_ / 8);
    if (out_frame_bytes == 0) return -1;

    uint8_t* out = static_cast<uint8_t*>(dst);
    size_t want_bytes = static_cast<size_t>(max_frames) * out_frame_bytes;
    size_t written = 0;

    while (written < want_bytes) {
        if (pcm_read_pos_ >= pcm_buf_.size()) {
            if (!RefillBuffer()) {
                break;
            }
        }
        size_t avail = pcm_buf_.size() - pcm_read_pos_;
        size_t take = std::min(want_bytes - written, avail);
        take = (take / out_frame_bytes) * out_frame_bytes;
        if (take == 0) break;

        std::memcpy(out + written, pcm_buf_.data() + pcm_read_pos_, take);
        pcm_read_pos_ += take;
        written += take;
        cur_sample_ += static_cast<int64_t>(take / out_frame_bytes);
    }

    return static_cast<int>(written / out_frame_bytes);
}

}  // namespace wmaplugin
