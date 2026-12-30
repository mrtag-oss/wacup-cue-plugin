#include "wma_decoder.h"
#include "cue_parser.h"
#include "debug_log.h"

#include <windows.h>
#include <initguid.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace cuesheet {

namespace {

static const GUID kGuidNull = {};

typedef HRESULT (WINAPI *MFStartupFn)(ULONG Version, DWORD dwFlags);
typedef HRESULT (WINAPI *MFCreateMediaTypeFn)(IMFMediaType** ppMFType);
typedef HRESULT (WINAPI *MFCreateSourceReaderFromURLFn)(
    LPCWSTR pwszURL, IMFAttributes* pAttributes, IMFSourceReader** ppSourceReader);

struct MfApi {
    HMODULE h_mfplat = nullptr;
    HMODULE h_mfrw = nullptr;
    MFStartupFn startup = nullptr;
    MFCreateMediaTypeFn create_media_type = nullptr;
    MFCreateSourceReaderFromURLFn create_reader = nullptr;
    bool attempted = false;
    bool ready = false;
};

std::mutex g_mf_mutex;
MfApi g_mf;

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

struct WmaProbeCacheEntry {
    uint64_t mtime = 0;
    uint64_t size = 0;
    AudioFormatInfo info;
};

std::mutex g_wma_probe_mutex;
std::unordered_map<std::wstring, WmaProbeCacheEntry> g_wma_probe_cache;

int64_t Ts100nsToSamples(LONGLONG ts_100ns, uint32_t sample_rate) {
    if (ts_100ns <= 0 || sample_rate == 0) return 0;
    constexpr int64_t kTicksPerSec = 10000000LL;
    const int64_t ticks = static_cast<int64_t>(ts_100ns);
    const int64_t sr = static_cast<int64_t>(sample_rate);
    const int64_t secs = ticks / kTicksPerSec;
    const int64_t rem = ticks % kTicksPerSec;
    if (secs > (INT64_MAX - sr) / sr) {
        return INT64_MAX;
    }
    return secs * sr + (rem * sr + (kTicksPerSec / 2)) / kTicksPerSec;
}

LONGLONG SamplesToTs100ns(int64_t samples, uint32_t sample_rate) {
    if (samples <= 0 || sample_rate == 0) return 0;
    constexpr int64_t kTicksPerSec = 10000000LL;
    const int64_t sr = static_cast<int64_t>(sample_rate);
    const int64_t secs = samples / sr;
    const int64_t rem = samples % sr;
    if (secs > (INT64_MAX - kTicksPerSec) / kTicksPerSec) {
        return static_cast<LONGLONG>(INT64_MAX);
    }
    return static_cast<LONGLONG>(secs * kTicksPerSec + (rem * kTicksPerSec) / sr);
}

bool ConfigurePcmOutputType(IMFSourceReader* reader, int preferred_bps,
                            uint32_t& out_sr, uint32_t& out_ch, uint32_t& out_bps,
                            bool& out_lossless, int& out_bitrate_kbps) {
    out_sr = 0;
    out_ch = 0;
    out_bps = 16;
    out_lossless = false;
    out_bitrate_kbps = 0;

    if (FAILED(reader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE)) ||
        FAILED(reader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE))) {
        return false;
    }

    UINT32 nat_bps = 16;
    UINT32 nat_avg_bytes = 0;
    IMFMediaType* nat = nullptr;
    if (SUCCEEDED(reader->GetNativeMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &nat)) && nat) {
        nat->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &nat_bps);
        nat->GetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, &nat_avg_bytes);
        GUID subtype = kGuidNull;
        if (SUCCEEDED(nat->GetGUID(MF_MT_SUBTYPE, &subtype)) &&
            IsEqualGUID(subtype, MFAudioFormat_WMAudio_Lossless)) {
            out_lossless = true;
        }
        nat->Release();
    }
    if (nat_avg_bytes > 0) {
        out_bitrate_kbps = static_cast<int>((static_cast<uint64_t>(nat_avg_bytes) * 8ULL + 500ULL) / 1000ULL);
    }

    uint32_t target_bps = 16;
    if (preferred_bps == 24) {
        target_bps = 24;
    } else if (preferred_bps == 16) {
        target_bps = 16;
    } else if (nat_bps >= 24) {
        target_bps = 24;
    }

    IMFMediaType* partial = nullptr;
    if (FAILED(g_mf.create_media_type(&partial)) || !partial) {
        return false;
    }
    partial->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    partial->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
    partial->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, target_bps);

    HRESULT hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, partial);
    if (FAILED(hr) && target_bps != 16) {
        partial->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        hr = reader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, partial);
    }
    partial->Release();
    if (FAILED(hr)) {
        return false;
    }

    IMFMediaType* cur = nullptr;
    if (FAILED(reader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur)) || !cur) {
        return false;
    }
    UINT32 sr = 0, ch = 0, bps = 0;
    cur->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sr);
    cur->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &ch);
    cur->GetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, &bps);
    cur->Release();

    if (sr == 0 || ch == 0 || (bps != 8 && bps != 16 && bps != 24 && bps != 32)) {
        return false;
    }
    out_sr = sr;
    out_ch = ch;
    out_bps = bps;
    return true;
}

int64_t QueryReaderDuration100ns(IMFSourceReader* reader) {
    PROPVARIANT var;
    PropVariantInit(&var);
    int64_t dur = 0;
    if (SUCCEEDED(reader->GetPresentationAttribute(MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &var))) {
        if (var.vt == VT_UI8) {
            if (var.uhVal.QuadPart <= static_cast<ULONGLONG>(INT64_MAX)) {
                dur = static_cast<int64_t>(var.uhVal.QuadPart);
            }
        } else if (var.vt == VT_I8) {
            if (var.hVal.QuadPart > 0) {
                dur = static_cast<int64_t>(var.hVal.QuadPart);
            }
        }
        PropVariantClear(&var);
    }
    return dur;
}

} // namespace

bool IsWmaExtension(const std::wstring& ext_lower) {
    return ext_lower == L"wma" || ext_lower == L"asf";
}

bool EnsureMfLoaded() {
    std::lock_guard<std::mutex> lock(g_mf_mutex);
    if (g_mf.attempted) {
        return g_mf.ready;
    }
    g_mf.attempted = true;

    ScopedComInit com;
    HMODULE h_mfplat = LoadLibraryW(L"mfplat.dll");
    HMODULE h_mfrw = h_mfplat ? LoadLibraryW(L"mfreadwrite.dll") : nullptr;
    auto cleanup = [&]() {
        if (h_mfrw) {
            FreeLibrary(h_mfrw);
            h_mfrw = nullptr;
        }
        if (h_mfplat) {
            FreeLibrary(h_mfplat);
            h_mfplat = nullptr;
        }
    };
    if (!h_mfplat || !h_mfrw) {
        DebugLog(L"EnsureMfLoaded: mfplat.dll or mfreadwrite.dll not available");
        cleanup();
        return false;
    }

    auto fn_startup = reinterpret_cast<MFStartupFn>(GetProcAddress(h_mfplat, "MFStartup"));
    auto fn_create_media_type = reinterpret_cast<MFCreateMediaTypeFn>(GetProcAddress(h_mfplat, "MFCreateMediaType"));
    auto fn_create_reader = reinterpret_cast<MFCreateSourceReaderFromURLFn>(
        GetProcAddress(h_mfrw, "MFCreateSourceReaderFromURL"));

    if (!fn_startup || !fn_create_media_type || !fn_create_reader) {
        DebugLog(L"EnsureMfLoaded: missing Media Foundation entry points");
        cleanup();
        return false;
    }

    HRESULT hr = fn_startup(MF_VERSION, MFSTARTUP_LITE);
    if (FAILED(hr)) {
        // Retry with Vista/Win7 MF_VERSION (0x00010070) if built with newer header version
        hr = fn_startup(0x00010070UL, MFSTARTUP_LITE);
    }
    if (FAILED(hr)) {
        DebugLog(L"EnsureMfLoaded: ready=0 hr=0x%08lX", static_cast<unsigned long>(hr));
        cleanup();
        return false;
    }

    g_mf.h_mfplat = h_mfplat;
    g_mf.h_mfrw = h_mfrw;
    g_mf.startup = fn_startup;
    g_mf.create_media_type = fn_create_media_type;
    g_mf.create_reader = fn_create_reader;
    g_mf.ready = true;
    DebugLog(L"EnsureMfLoaded: ready=1 hr=0x%08lX", static_cast<unsigned long>(hr));
    return true;
}

bool ProbeWmaFile(const std::wstring& path, AudioFormatInfo& out_info) {
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }

    uint64_t mtime = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                     static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
    uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
                     static_cast<uint64_t>(fad.nFileSizeLow);
    std::wstring key = NormalizePathForCompare(path);

    {
        std::lock_guard<std::mutex> lock(g_wma_probe_mutex);
        auto it = g_wma_probe_cache.find(key);
        if (it != g_wma_probe_cache.end() && it->second.mtime == mtime && it->second.size == fsize) {
            out_info = it->second.info;
            return true;
        }
    }

    if (!EnsureMfLoaded()) {
        return false;
    }

    ScopedComInit com;
    IMFSourceReader* reader = nullptr;
    HRESULT hr = g_mf.create_reader(path.c_str(), nullptr, &reader);
    if (FAILED(hr) || !reader) {
        return false;
    }

    uint32_t sr = 0, ch = 0, bps = 16;
    bool lossless = false;
    int br = 0;
    bool ok = ConfigurePcmOutputType(reader, 0, sr, ch, bps, lossless, br);
    int64_t dur_100ns = ok ? QueryReaderDuration100ns(reader) : 0;
    reader->Release();

    if (!ok || sr == 0 || ch == 0) {
        return false;
    }

    AudioFormatInfo info;
    info.sample_rate = sr;
    info.channels = ch;
    info.bits_per_sample = bps;
    info.file_size = fsize;
    info.codec_name = lossless ? L"WMA Lossless" : L"WMA";
    if (dur_100ns > 0) {
        info.duration_ms = dur_100ns / 10000LL;
        info.total_samples = Ts100nsToSamples(dur_100ns, sr);
    }
    if (br > 0) {
        info.bitrate_kbps = br;
    } else if (info.duration_ms > 0) {
        info.bitrate_kbps = static_cast<int>((fsize * 8ULL) / static_cast<uint64_t>(info.duration_ms));
    }

    {
        std::lock_guard<std::mutex> lock(g_wma_probe_mutex);
        if (g_wma_probe_cache.size() > 128) {
            g_wma_probe_cache.clear();
        }
        g_wma_probe_cache[key] = WmaProbeCacheEntry{mtime, fsize, info};
    }

    out_info = info;
    return true;
}

WmaTrackDecoder::WmaTrackDecoder() = default;

WmaTrackDecoder::~WmaTrackDecoder() {
    Close();
}

bool WmaTrackDecoder::Open(const std::wstring& path, int64_t start_sample, int64_t end_sample, int preferred_bps) {
    Close();

    if (!EnsureMfLoaded()) {
        return false;
    }

    ScopedComInit com;
    com_init_thread_id_ = 0;

    IMFSourceReader* reader = nullptr;
    HRESULT hr = g_mf.create_reader(path.c_str(), nullptr, &reader);
    if (FAILED(hr) || !reader) {
        Close();
        return false;
    }

    uint32_t sr = 0, ch = 0, bps = 16;
    bool lossless = false;
    int br = 0;
    if (!ConfigurePcmOutputType(reader, preferred_bps, sr, ch, bps, lossless, br)) {
        reader->Release();
        Close();
        return false;
    }

    int64_t dur_100ns = QueryReaderDuration100ns(reader);
    int64_t total_samples = (dur_100ns > 0) ? Ts100nsToSamples(dur_100ns, sr) : 0;

    if (br <= 0 && dur_100ns > 0) {
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
            uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
                             static_cast<uint64_t>(fad.nFileSizeLow);
            int64_t dur_ms = dur_100ns / 10000LL;
            if (dur_ms > 0) {
                br = static_cast<int>((fsize * 8ULL) / static_cast<uint64_t>(dur_ms));
            }
        }
    }

    reader_ = reader;
    sample_rate_ = sr;
    channels_ = ch;
    output_bps_ = bps;
    bitrate_kbps_ = br;
    is_lossless_ = lossless;
    total_file_samples_ = total_samples;

    start_sample_ = std::max<int64_t>(0, start_sample);
    if (end_sample >= 0) {
        end_sample_ = end_sample;
        if (end_sample_ < start_sample_) {
            end_sample_ = start_sample_;
        }
    } else {
        // Unbounded end (last track of album): decode until actual MF_SOURCE_READERF_ENDOFSTREAM
        // so ASF's millisecond-rounded MF_PD_DURATION never clips the final <1 ms of audio.
        end_sample_ = 0;
    }

    cur_abs_sample_ = 0;
    stream_eof_ = false;
    eof_ = (end_sample_ > 0 && start_sample_ >= end_sample_);
    pcm_buf_.clear();
    pcm_read_pos_ = 0;

    if (!eof_ && start_sample_ > 0) {
        if (!SeekToAbsoluteSample(start_sample_)) {
            Close();
            return false;
        }
    }

    return true;
}

bool WmaTrackDecoder::ContinueToRange(int64_t new_start_sample, int64_t new_end_sample) {
    if (!reader_ || stream_eof_ || end_sample_ <= 0 || sample_rate_ == 0) {
        return false;
    }
    if (cur_abs_sample_ != end_sample_ || new_start_sample != end_sample_) {
        return false;
    }

    int64_t clamped_end = 0;
    if (new_end_sample >= 0) {
        clamped_end = std::max<int64_t>(new_start_sample, new_end_sample);
    }

    start_sample_ = new_start_sample;
    end_sample_ = clamped_end;
    eof_ = (end_sample_ > 0 && cur_abs_sample_ >= end_sample_);
    return true;
}

void WmaTrackDecoder::Close() {
    if (reader_) {
        ScopedComInit com;
        reader_->Release();
        reader_ = nullptr;
    }
    com_init_thread_id_ = 0;
    sample_rate_ = 0;
    channels_ = 0;
    output_bps_ = 16;
    bitrate_kbps_ = 0;
    is_lossless_ = false;
    total_file_samples_ = 0;
    start_sample_ = 0;
    end_sample_ = 0;
    cur_abs_sample_ = 0;
    stream_eof_ = false;
    eof_ = false;
    pcm_buf_.clear();
    pcm_read_pos_ = 0;
}

bool WmaTrackDecoder::SeekToAbsoluteSample(int64_t target_sample) {
    if (!reader_ || sample_rate_ == 0 || channels_ == 0) {
        return false;
    }
    ScopedComInit com;
    if (target_sample < 0) target_sample = 0;
    const size_t frame_bytes = static_cast<size_t>(channels_) * (output_bps_ / 8);
    if (frame_bytes == 0) return false;

    pcm_buf_.clear();
    pcm_read_pos_ = 0;
    stream_eof_ = false;
    eof_ = false;

    const LONGLONG target_100ns = SamplesToTs100ns(target_sample, sample_rate_);
    // ASF seek indexes snap to packet boundaries (often 1-3s apart) and can occasionally land
    // slightly AFTER the requested timestamp. Pre-roll by 3s (and fall back to 12s / 0 if needed),
    // then decode and trim cleanly to the exact target sample.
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
        if (FAILED(hr)) {
            return false;
        }

        if (target_sample == 0) {
            cur_abs_sample_ = 0;
            return true;
        }

        int64_t cur_frame = -1;
        bool need_wider_preroll = false;

        while (true) {
            DWORD flags = 0;
            LONGLONG ts = 0;
            IMFSample* sample = nullptr;
            hr = reader_->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, &ts, &sample);
            if (FAILED(hr) || (flags & MF_SOURCE_READERF_ERROR)) {
                if (sample) sample->Release();
                stream_eof_ = true;
                return false;
            }
            if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
                if (sample) sample->Release();
                stream_eof_ = true;
                eof_ = true;
                cur_abs_sample_ = target_sample;
                return true;
            }
            if (!sample) {
                continue;
            }

            IMFMediaBuffer* buf = nullptr;
            BYTE* data = nullptr;
            DWORD len = 0;
            bool locked = false;
            bool got_data = false;
            if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
                if (SUCCEEDED(buf->Lock(&data, nullptr, &len))) {
                    locked = true;
                    if (data && len >= frame_bytes) {
                        got_data = true;
                    }
                }
            }

            if (!got_data) {
                if (locked) buf->Unlock();
                if (buf) buf->Release();
                sample->Release();
                continue;
            }

            const int64_t pkt_frames = static_cast<int64_t>(len / frame_bytes);
            const int64_t ts_frame = Ts100nsToSamples(ts, sample_rate_);

            if (cur_frame < 0) {
                // If ASF snapped AFTER our target and we haven't already seeked to 0, widen preroll.
                if (ts_frame > target_sample + static_cast<int64_t>(sample_rate_ / 20) && seek_ts > 0 && attempt < 2) {
                    buf->Unlock();
                    buf->Release();
                    sample->Release();
                    need_wider_preroll = true;
                    break;
                }
                cur_frame = ts_frame;
            } else if (std::abs(ts_frame - cur_frame) > static_cast<int64_t>(sample_rate_ / 10)) {
                // Resync only on genuine stream discontinuities (>100 ms), ignoring +/-1ms ASF ms rounding.
                cur_frame = ts_frame;
            }

            const int64_t pkt_end = cur_frame + pkt_frames;
            if (pkt_end > target_sample) {
                const int64_t skip = (target_sample > cur_frame) ? (target_sample - cur_frame) : 0;
                const size_t skip_bytes = static_cast<size_t>(skip) * frame_bytes;
                const size_t keep_bytes = static_cast<size_t>(pkt_frames - skip) * frame_bytes;
                if (keep_bytes > 0) {
                    pcm_buf_.assign(data + skip_bytes, data + skip_bytes + keep_bytes);
                    pcm_read_pos_ = 0;
                }
                buf->Unlock();
                buf->Release();
                sample->Release();
                cur_abs_sample_ = target_sample;
                eof_ = (end_sample_ > 0 && cur_abs_sample_ >= end_sample_);
                return true;
            }

            cur_frame = pkt_end;
            buf->Unlock();
            buf->Release();
            sample->Release();
        }

        if (!need_wider_preroll) {
            break;
        }
    }

    return false;
}

bool WmaTrackDecoder::SeekToTrackSample(int64_t rel_sample) {
    if (!reader_) return false;
    if (rel_sample < 0) rel_sample = 0;
    int64_t target = start_sample_ + rel_sample;
    if (end_sample_ > 0 && target > end_sample_) {
        target = end_sample_;
    }
    return SeekToAbsoluteSample(target);
}

bool WmaTrackDecoder::RefillPcmBuffer() {
    if (!reader_ || stream_eof_) {
        return false;
    }
    ScopedComInit com;
    const size_t frame_bytes = static_cast<size_t>(channels_) * (output_bps_ / 8);
    if (frame_bytes == 0) return false;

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
        if (!sample) {
            continue;
        }

        IMFMediaBuffer* buf = nullptr;
        if (SUCCEEDED(sample->ConvertToContiguousBuffer(&buf)) && buf) {
            BYTE* data = nullptr;
            DWORD len = 0;
            if (SUCCEEDED(buf->Lock(&data, nullptr, &len))) {
                bool ok = (data && len >= frame_bytes);
                if (ok) {
                    size_t aligned = (static_cast<size_t>(len) / frame_bytes) * frame_bytes;
                    pcm_buf_.assign(data, data + aligned);
                    pcm_read_pos_ = 0;
                }
                buf->Unlock();
                if (ok) {
                    buf->Release();
                    sample->Release();
                    return true;
                }
            }
            buf->Release();
        }
        sample->Release();
    }
}

int WmaTrackDecoder::ReadPcm(uint8_t* dst, size_t max_bytes) {
    if (!reader_ || !dst || max_bytes == 0 || eof_) {
        return 0;
    }

    constexpr size_t kMaxReadBytes = 16u * 1024u * 1024u;
    if (max_bytes > kMaxReadBytes) {
        max_bytes = kMaxReadBytes;
    }

    const size_t frame_bytes = static_cast<size_t>(channels_) * (output_bps_ / 8);
    if (frame_bytes == 0) return -1;

    size_t want_frames = max_bytes / frame_bytes;
    if (end_sample_ > 0) {
        int64_t rem_samples = end_sample_ - cur_abs_sample_;
        if (rem_samples <= 0) {
            eof_ = true;
            return 0;
        }
        if (static_cast<int64_t>(want_frames) > rem_samples) {
            want_frames = static_cast<size_t>(rem_samples);
        }
    }
    size_t want_bytes = want_frames * frame_bytes;
    if (want_bytes == 0) {
        if (end_sample_ > 0 && cur_abs_sample_ >= end_sample_) {
            eof_ = true;
        }
        return 0;
    }

    size_t total_out = 0;
    while (total_out < want_bytes) {
        if (pcm_read_pos_ >= pcm_buf_.size()) {
            if (!RefillPcmBuffer()) {
                eof_ = true;
                break;
            }
        }
        size_t avail = pcm_buf_.size() - pcm_read_pos_;
        size_t take = std::min(want_bytes - total_out, avail);
        take = (take / frame_bytes) * frame_bytes;
        if (take == 0) break;

        std::memcpy(dst + total_out, pcm_buf_.data() + pcm_read_pos_, take);
        pcm_read_pos_ += take;
        total_out += take;
        cur_abs_sample_ += static_cast<int64_t>(take / frame_bytes);

        if (end_sample_ > 0 && cur_abs_sample_ >= end_sample_) {
            eof_ = true;
            break;
        }
    }

    return static_cast<int>(total_out);
}

} // namespace cuesheet
