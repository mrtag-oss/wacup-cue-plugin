#include "wv_decoder.h"
#include "cue_parser.h"

#include "wavpack.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace cuesheet {

struct WvStreamState {
    static constexpr size_t kBufSize = 32768;
    static constexpr size_t kUngotSize = 32;

    HANDLE h = INVALID_HANDLE_VALUE;
    int64_t size = 0;
    int64_t os_pos = 0;
    uint8_t buf[kBufSize];
    size_t buf_pos = 0;
    size_t buf_len = 0;
    uint8_t ungot[kUngotSize];
    size_t ungot_len = 0;

    WvStreamState() = default;
    ~WvStreamState() { Close(); }

    WvStreamState(const WvStreamState&) = delete;
    WvStreamState& operator=(const WvStreamState&) = delete;

    bool Open(const std::wstring& path) {
        Close();
        HANDLE fh = CreateFileW(
            path.c_str(),
            GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
            nullptr);
        if (fh == INVALID_HANDLE_VALUE) {
            return false;
        }
        LARGE_INTEGER fsize = {};
        if (!GetFileSizeEx(fh, &fsize) || fsize.QuadPart <= 0) {
            CloseHandle(fh);
            return false;
        }
        h = fh;
        size = fsize.QuadPart;
        os_pos = 0;
        buf_pos = 0;
        buf_len = 0;
        ungot_len = 0;
        return true;
    }

    void Close() {
        if (h != INVALID_HANDLE_VALUE) {
            CloseHandle(h);
            h = INVALID_HANDLE_VALUE;
        }
        size = 0;
        os_pos = 0;
        buf_pos = 0;
        buf_len = 0;
        ungot_len = 0;
    }

    int64_t GetPos() const {
        return os_pos - static_cast<int64_t>(buf_len - buf_pos) - static_cast<int64_t>(ungot_len);
    }

    int SetPosAbs(int64_t pos) {
        if (h == INVALID_HANDLE_VALUE || pos < 0) {
            return -1;
        }
        ungot_len = 0;
        if (buf_len > 0) {
            int64_t buf_start = os_pos - static_cast<int64_t>(buf_len);
            if (pos >= buf_start && pos <= os_pos) {
                buf_pos = static_cast<size_t>(pos - buf_start);
                return 0;
            }
        } else if (pos == os_pos) {
            return 0;
        }
        buf_pos = 0;
        buf_len = 0;
        LARGE_INTEGER li = {};
        li.QuadPart = pos;
        LARGE_INTEGER actual = {};
        if (!SetFilePointerEx(h, li, &actual, FILE_BEGIN)) {
            return -1;
        }
        os_pos = actual.QuadPart;
        return 0;
    }

    int SetPosRel(int64_t delta, int mode) {
        int64_t target = 0;
        if (mode == SEEK_SET) {
            target = delta;
        } else if (mode == SEEK_CUR) {
            target = GetPos() + delta;
        } else if (mode == SEEK_END) {
            target = size + delta;
        } else {
            return -1;
        }
        return SetPosAbs(target);
    }

    int PushBackByte(int c) {
        if (c == EOF || ungot_len >= kUngotSize) {
            return EOF;
        }
        ungot[ungot_len++] = static_cast<uint8_t>(c & 0xFF);
        return static_cast<unsigned char>(c);
    }

    int32_t ReadBytes(void* data, int32_t bcount) {
        if (h == INVALID_HANDLE_VALUE || !data || bcount <= 0) {
            return 0;
        }
        uint8_t* dst = static_cast<uint8_t*>(data);
        int32_t total = 0;

        while (total < bcount && ungot_len > 0) {
            dst[total++] = ungot[--ungot_len];
        }

        while (total < bcount) {
            if (buf_pos < buf_len) {
                size_t avail = buf_len - buf_pos;
                size_t need = static_cast<size_t>(bcount - total);
                size_t n = std::min(avail, need);
                std::memcpy(dst + total, buf + buf_pos, n);
                buf_pos += n;
                total += static_cast<int32_t>(n);
                continue;
            }

            size_t need = static_cast<size_t>(bcount - total);
            if (need >= kBufSize) {
                buf_pos = 0;
                buf_len = 0;
                DWORD req = static_cast<DWORD>(std::min<size_t>(need, 16u * 1024u * 1024u));
                DWORD got = 0;
                if (!ReadFile(h, dst + total, req, &got, nullptr) || got == 0) {
                    break;
                }
                os_pos += static_cast<int64_t>(got);
                total += static_cast<int32_t>(got);
            } else {
                DWORD got = 0;
                buf_pos = 0;
                buf_len = 0;
                if (!ReadFile(h, buf, static_cast<DWORD>(kBufSize), &got, nullptr) || got == 0) {
                    break;
                }
                os_pos += static_cast<int64_t>(got);
                buf_len = static_cast<size_t>(got);
            }
        }

        return total;
    }
};

namespace {

using Stream = WvStreamState;

int32_t WvReadBytes(void* id, void* data, int32_t bcount) {
    auto* s = static_cast<Stream*>(id);
    return s ? s->ReadBytes(data, bcount) : 0;
}

int64_t WvGetPos(void* id) {
    auto* s = static_cast<Stream*>(id);
    return s ? s->GetPos() : -1;
}

int WvSetPosAbs(void* id, int64_t pos) {
    auto* s = static_cast<Stream*>(id);
    return s ? s->SetPosAbs(pos) : -1;
}

int WvSetPosRel(void* id, int64_t delta, int mode) {
    auto* s = static_cast<Stream*>(id);
    return s ? s->SetPosRel(delta, mode) : -1;
}

int WvPushBackByte(void* id, int c) {
    auto* s = static_cast<Stream*>(id);
    return s ? s->PushBackByte(c) : EOF;
}

int64_t WvGetLength(void* id) {
    auto* s = static_cast<Stream*>(id);
    return s ? s->size : 0;
}

int WvCanSeek(void* id) {
    auto* s = static_cast<Stream*>(id);
    return (s && s->h != INVALID_HANDLE_VALUE) ? 1 : 0;
}

// Stream lifetimes are owned exclusively by C++ RAII wrappers (close == nullptr).
WavpackStreamReader64 g_wv_reader = {
    WvReadBytes,
    nullptr,        // write_bytes
    WvGetPos,
    WvSetPosAbs,
    WvSetPosRel,
    WvPushBackByte,
    WvGetLength,
    WvCanSeek,
    nullptr,        // truncate_here
    nullptr         // close
};

std::wstring GetCompanionWvcPath(const std::wstring& wv_path) {
    if (wv_path.size() < 3) {
        return L"";
    }
    std::wstring ext = GetFileExtensionLower(wv_path);
    if (ext != L"wv") {
        return L"";
    }
    return wv_path + L"c";
}

struct WvProbeCacheEntry {
    uint64_t mtime = 0;
    uint64_t size = 0;
    uint64_t wvc_mtime = 0;
    uint64_t wvc_size = 0;
    AudioFormatInfo info;
};

std::mutex g_wv_probe_mutex;
std::unordered_map<std::wstring, WvProbeCacheEntry> g_wv_probe_cache;

WavpackContext* OpenWavpackContext(
    Stream& wv_stream,
    std::unique_ptr<Stream>& wvc_stream,
    const std::wstring& wv_path) {
    std::wstring wvc_path = GetCompanionWvcPath(wv_path);
    if (!wvc_path.empty() && FileExistsW(wvc_path)) {
        auto corr = std::make_unique<Stream>();
        if (corr->Open(wvc_path)) {
            wvc_stream = std::move(corr);
        }
    }

    char err[128] = {};
    int flags = OPEN_WVC | OPEN_NORMALIZE | OPEN_DSD_AS_PCM;
    WavpackContext* wpc = WavpackOpenFileInputEx64(
        &g_wv_reader,
        &wv_stream,
        wvc_stream ? wvc_stream.get() : nullptr,
        err,
        flags,
        0);

    // If a corrupt/mismatched companion .wvc caused open failure, retry cleanly with .wv alone.
    if (!wpc && wvc_stream) {
        wvc_stream.reset();
        if (wv_stream.SetPosAbs(0) == 0) {
            err[0] = '\0';
            wpc = WavpackOpenFileInputEx64(
                &g_wv_reader,
                &wv_stream,
                nullptr,
                err,
                OPEN_NORMALIZE | OPEN_DSD_AS_PCM,
                0);
        }
    }

    return wpc;
}

} // namespace

bool IsWvExtension(const std::wstring& ext_lower) {
    return ext_lower == L"wv";
}

bool ProbeWvFile(const std::wstring& path, AudioFormatInfo& out_info) {
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }

    uint64_t mtime = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                     static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
    uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
                     static_cast<uint64_t>(fad.nFileSizeLow);

    uint64_t wvc_mtime = 0;
    uint64_t wvc_size = 0;
    std::wstring wvc_path = GetCompanionWvcPath(path);
    if (!wvc_path.empty()) {
        WIN32_FILE_ATTRIBUTE_DATA wvc_fad = {};
        if (GetFileAttributesExW(wvc_path.c_str(), GetFileExInfoStandard, &wvc_fad) &&
            !(wvc_fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
            wvc_mtime = (static_cast<uint64_t>(wvc_fad.ftLastWriteTime.dwHighDateTime) << 32) |
                        static_cast<uint64_t>(wvc_fad.ftLastWriteTime.dwLowDateTime);
            wvc_size = (static_cast<uint64_t>(wvc_fad.nFileSizeHigh) << 32) |
                       static_cast<uint64_t>(wvc_fad.nFileSizeLow);
        }
    }

    std::wstring key = NormalizePathForCompare(path);
    {
        std::lock_guard<std::mutex> lock(g_wv_probe_mutex);
        auto it = g_wv_probe_cache.find(key);
        if (it != g_wv_probe_cache.end() &&
            it->second.mtime == mtime && it->second.size == fsize &&
            it->second.wvc_mtime == wvc_mtime && it->second.wvc_size == wvc_size) {
            out_info = it->second.info;
            return true;
        }
    }

    Stream wv_stream;
    if (!wv_stream.Open(path)) {
        return false;
    }
    std::unique_ptr<Stream> wvc_stream;
    WavpackContext* wpc = OpenWavpackContext(wv_stream, wvc_stream, path);
    if (!wpc) {
        return false;
    }

    uint32_t srate = WavpackGetSampleRate(wpc);
    int nch = WavpackGetNumChannels(wpc);
    int bps = WavpackGetBitsPerSample(wpc);
    int bytes_ps = WavpackGetBytesPerSample(wpc);
    int64_t total_samples = WavpackGetNumSamples64(wpc);
    int mode = WavpackGetMode(wpc);
    bool has_wvc = (mode & MODE_WVC) != 0;
    double avg_bitrate_bps = WavpackGetAverageBitrate(wpc, has_wvc ? 1 : 0);

    WavpackCloseFile(wpc);

    if (srate == 0 || nch <= 0 || nch > 8 || bytes_ps <= 0 || bytes_ps > 4) {
        return false;
    }

    AudioFormatInfo info;
    info.sample_rate = srate;
    info.channels = static_cast<uint32_t>(nch);
    info.bits_per_sample = (bps > 0) ? static_cast<uint32_t>(bps) : static_cast<uint32_t>(bytes_ps * 8);
    info.total_samples = (total_samples > 0) ? total_samples : 0;
    info.file_size = fsize + (has_wvc ? wvc_size : 0);
    info.codec_name = L"WavPack";

    if (info.total_samples > 0) {
        info.duration_ms = SamplesToMs(info.total_samples, info.sample_rate);
    }
    if (avg_bitrate_bps > 0.0) {
        info.bitrate_kbps = static_cast<int>((avg_bitrate_bps + 500.0) / 1000.0);
    } else if (info.duration_ms > 0) {
        info.bitrate_kbps = static_cast<int>((info.file_size * 8ULL) / static_cast<uint64_t>(info.duration_ms));
    }

    {
        std::lock_guard<std::mutex> lock(g_wv_probe_mutex);
        if (g_wv_probe_cache.size() > 128) {
            g_wv_probe_cache.clear();
        }
        g_wv_probe_cache[key] = WvProbeCacheEntry{mtime, fsize, wvc_mtime, wvc_size, info};
    }

    out_info = info;
    return true;
}

WvTrackDecoder::WvTrackDecoder() = default;

WvTrackDecoder::~WvTrackDecoder() {
    Close();
}

bool WvTrackDecoder::Open(const std::wstring& path, int64_t start_sample, int64_t end_sample, int preferred_bps) {
    Close();

    auto wv_s = std::make_unique<WvStreamState>();
    if (!wv_s->Open(path)) {
        return false;
    }

    std::unique_ptr<WvStreamState> wvc_s;
    WavpackContext* wpc = OpenWavpackContext(*wv_s, wvc_s, path);
    if (!wpc) {
        return false;
    }

    uint32_t srate = WavpackGetSampleRate(wpc);
    int nch = WavpackGetNumChannels(wpc);
    int bps = WavpackGetBitsPerSample(wpc);
    int bytes_ps = WavpackGetBytesPerSample(wpc);
    int64_t total_samples = WavpackGetNumSamples64(wpc);
    int mode = WavpackGetMode(wpc);

    if (srate == 0 || nch <= 0 || nch > 8 || bytes_ps <= 0 || bytes_ps > 4) {
        WavpackCloseFile(wpc);
        return false;
    }

    wpc_ = wpc;
    wv_stream_ = std::move(wv_s);
    wvc_stream_ = std::move(wvc_s);

    sample_rate_ = srate;
    channels_ = static_cast<uint32_t>(nch);
    bytes_per_sample_ = static_cast<uint32_t>(bytes_ps);
    native_bps_ = (bps > 0) ? static_cast<uint32_t>(bps) : static_cast<uint32_t>(bytes_ps * 8);
    total_file_samples_ = (total_samples > 0) ? total_samples : 0;
    is_float_ = (mode & MODE_FLOAT) != 0;
    is_lossless_ = (mode & MODE_LOSSLESS) != 0;
    has_wvc_ = (mode & MODE_WVC) != 0;

    if (preferred_bps == 16) {
        output_bps_ = 16;
    } else if (preferred_bps == 24) {
        output_bps_ = 24;
    } else {
        output_bps_ = (is_float_ || native_bps_ > 16 || bytes_per_sample_ > 2) ? 24 : 16;
    }

    double avg_bitrate_bps = WavpackGetAverageBitrate(wpc, has_wvc_ ? 1 : 0);
    if (avg_bitrate_bps > 0.0) {
        bitrate_kbps_ = static_cast<int>((avg_bitrate_bps + 500.0) / 1000.0);
    } else if (total_file_samples_ > 0) {
        int64_t total_ms = SamplesToMs(total_file_samples_, sample_rate_);
        uint64_t total_bytes = static_cast<uint64_t>(wv_stream_->size) +
                               (has_wvc_ && wvc_stream_ ? static_cast<uint64_t>(wvc_stream_->size) : 0ULL);
        bitrate_kbps_ = (total_ms > 0) ? static_cast<int>((total_bytes * 8ULL) / static_cast<uint64_t>(total_ms)) : 0;
    } else {
        bitrate_kbps_ = 0;
    }

    start_sample_ = std::max<int64_t>(0, start_sample);
    if (total_file_samples_ > 0 && start_sample_ > total_file_samples_) {
        start_sample_ = total_file_samples_;
    }

    if (end_sample < 0 || (total_file_samples_ > 0 && end_sample > total_file_samples_)) {
        end_sample_ = total_file_samples_;
    } else {
        end_sample_ = std::max(start_sample_, end_sample);
    }

    delivered_samples_ = 0;
    stream_eof_ = false;
    eof_ = (end_sample_ > 0 && start_sample_ >= end_sample_) ||
           (total_file_samples_ > 0 && start_sample_ >= total_file_samples_);

    if (start_sample_ > 0 && !eof_) {
        if (!WavpackSeekSample64(wpc, start_sample_)) {
            Close();
            return false;
        }
    }

    return true;
}

void WvTrackDecoder::Close() {
    if (wpc_) {
        WavpackCloseFile(static_cast<WavpackContext*>(wpc_));
        wpc_ = nullptr;
    }
    wvc_stream_.reset();
    wv_stream_.reset();
    sample_rate_ = 0;
    channels_ = 0;
    native_bps_ = 0;
    bytes_per_sample_ = 0;
    output_bps_ = 16;
    total_file_samples_ = 0;
    bitrate_kbps_ = 0;
    is_float_ = false;
    is_lossless_ = true;
    has_wvc_ = false;
    start_sample_ = 0;
    end_sample_ = 0;
    delivered_samples_ = 0;
    eof_ = false;
    stream_eof_ = false;
    unpack_buf_.clear();
}

bool WvTrackDecoder::ContinueToRange(int64_t new_start_sample, int64_t new_end_sample) {
    if (!wpc_ || stream_eof_ || end_sample_ <= 0 || delivered_samples_ <= 0) {
        return false;
    }
    if ((start_sample_ + delivered_samples_) != end_sample_ || new_start_sample != end_sample_) {
        return false;
    }

    int64_t cur_idx = WavpackGetSampleIndex64(static_cast<WavpackContext*>(wpc_));
    if (cur_idx >= 0 && cur_idx != end_sample_) {
        return false;
    }

    int64_t clamped_end = 0;
    if (new_end_sample < 0 || (total_file_samples_ > 0 && new_end_sample > total_file_samples_)) {
        clamped_end = total_file_samples_;
    } else {
        clamped_end = std::max(new_start_sample, new_end_sample);
    }

    start_sample_ = new_start_sample;
    end_sample_ = clamped_end;
    delivered_samples_ = 0;
    eof_ = (end_sample_ > 0 && start_sample_ >= end_sample_) ||
           (total_file_samples_ > 0 && start_sample_ >= total_file_samples_);
    return true;
}

bool WvTrackDecoder::SeekToTrackSample(int64_t rel_sample) {
    if (!wpc_) {
        return false;
    }
    int64_t max_rel = TrackSamples();
    if (rel_sample < 0) rel_sample = 0;
    if (max_rel > 0 && rel_sample > max_rel) rel_sample = max_rel;

    int64_t abs_target = start_sample_ + rel_sample;
    bool at_eof = (end_sample_ > 0 && abs_target >= end_sample_) ||
                  (total_file_samples_ > 0 && abs_target >= total_file_samples_);

    if (at_eof) {
        delivered_samples_ = rel_sample;
        stream_eof_ = false;
        eof_ = true;
        return true;
    }

    if (WavpackSeekSample64(static_cast<WavpackContext*>(wpc_), abs_target) == 0) {
        return false;
    }

    delivered_samples_ = rel_sample;
    stream_eof_ = false;
    eof_ = false;
    return true;
}

int WvTrackDecoder::ReadPcm(uint8_t* dst, size_t max_bytes) {
    if (!wpc_ || !dst || max_bytes == 0 || eof_) {
        return 0;
    }

    const size_t out_frame_bytes = static_cast<size_t>(channels_) * (output_bps_ / 8);
    if (out_frame_bytes == 0) {
        return -1;
    }

    int64_t max_frames = static_cast<int64_t>(max_bytes / out_frame_bytes);
    if (max_frames <= 0) {
        return 0;
    }

    int64_t frames_to_read = max_frames;
    if (end_sample_ > 0) {
        int64_t remaining = end_sample_ - (start_sample_ + delivered_samples_);
        if (remaining <= 0) {
            eof_ = true;
            return 0;
        }
        if (frames_to_read > remaining) {
            frames_to_read = remaining;
        }
    }

    // Keep unpack scratch buffer bounded to a reasonable chunk size per call.
    if (frames_to_read > 16384) {
        frames_to_read = 16384;
    }

    const size_t needed_samples = static_cast<size_t>(frames_to_read) * channels_;
    if (unpack_buf_.size() < needed_samples) {
        unpack_buf_.resize(needed_samples);
    }

    uint32_t frames_got = WavpackUnpackSamples(
        static_cast<WavpackContext*>(wpc_),
        unpack_buf_.data(),
        static_cast<uint32_t>(frames_to_read));

    if (frames_got == 0) {
        stream_eof_ = true;
        eof_ = true;
        return 0;
    }

    const size_t total_samples = static_cast<size_t>(frames_got) * channels_;
    uint8_t* out = dst;

    if (is_float_) {
        if (output_bps_ == 16) {
            for (size_t i = 0; i < total_samples; ++i) {
                float fv = 0.0f;
                std::memcpy(&fv, &unpack_buf_[i], sizeof(float));
                if (!std::isfinite(fv)) fv = 0.0f;
                if (fv > 1.0f) fv = 1.0f;
                if (fv < -1.0f) fv = -1.0f;
                int32_t s = static_cast<int32_t>(std::lrint(static_cast<double>(fv) * 32767.0));
                if (s > 32767) s = 32767;
                if (s < -32768) s = -32768;
                out[0] = static_cast<uint8_t>(s & 0xFF);
                out[1] = static_cast<uint8_t>((s >> 8) & 0xFF);
                out += 2;
            }
        } else {
            for (size_t i = 0; i < total_samples; ++i) {
                float fv = 0.0f;
                std::memcpy(&fv, &unpack_buf_[i], sizeof(float));
                if (!std::isfinite(fv)) fv = 0.0f;
                if (fv > 1.0f) fv = 1.0f;
                if (fv < -1.0f) fv = -1.0f;
                int32_t s = static_cast<int32_t>(std::lrint(static_cast<double>(fv) * 8388607.0));
                if (s > 8388607) s = 8388607;
                if (s < -8388608) s = -8388608;
                out[0] = static_cast<uint8_t>(s & 0xFF);
                out[1] = static_cast<uint8_t>((s >> 8) & 0xFF);
                out[2] = static_cast<uint8_t>((s >> 16) & 0xFF);
                out += 3;
            }
        }
    } else if (output_bps_ == 16) {
        if (bytes_per_sample_ == 2) {
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = unpack_buf_[i];
                if (s > 32767) s = 32767;
                if (s < -32768) s = -32768;
                out[0] = static_cast<uint8_t>(s & 0xFF);
                out[1] = static_cast<uint8_t>((s >> 8) & 0xFF);
                out += 2;
            }
        } else if (bytes_per_sample_ == 1) {
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = unpack_buf_[i];
                if (s > 127) s = 127;
                if (s < -128) s = -128;
                uint32_t u = static_cast<uint32_t>(s) << 8;
                out[0] = static_cast<uint8_t>(u & 0xFFu);
                out[1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
                out += 2;
            }
        } else if (bytes_per_sample_ == 3) {
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = unpack_buf_[i] >> 8;
                if (s > 32767) s = 32767;
                if (s < -32768) s = -32768;
                out[0] = static_cast<uint8_t>(s & 0xFF);
                out[1] = static_cast<uint8_t>((s >> 8) & 0xFF);
                out += 2;
            }
        } else {
            // 32-bit integer PCM -> 16-bit
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = unpack_buf_[i] >> 16;
                if (s > 32767) s = 32767;
                if (s < -32768) s = -32768;
                out[0] = static_cast<uint8_t>(s & 0xFF);
                out[1] = static_cast<uint8_t>((s >> 8) & 0xFF);
                out += 2;
            }
        }
    } else {
        // 24-bit signed little-endian PCM
        if (bytes_per_sample_ == 3) {
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = unpack_buf_[i];
                if (s > 8388607) s = 8388607;
                if (s < -8388608) s = -8388608;
                out[0] = static_cast<uint8_t>(s & 0xFF);
                out[1] = static_cast<uint8_t>((s >> 8) & 0xFF);
                out[2] = static_cast<uint8_t>((s >> 16) & 0xFF);
                out += 3;
            }
        } else if (bytes_per_sample_ == 2) {
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = unpack_buf_[i];
                if (s > 32767) s = 32767;
                if (s < -32768) s = -32768;
                uint32_t u = static_cast<uint32_t>(s) << 8;
                out[0] = static_cast<uint8_t>(u & 0xFFu);
                out[1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
                out[2] = static_cast<uint8_t>((u >> 16) & 0xFFu);
                out += 3;
            }
        } else if (bytes_per_sample_ == 1) {
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = unpack_buf_[i];
                if (s > 127) s = 127;
                if (s < -128) s = -128;
                uint32_t u = static_cast<uint32_t>(s) << 16;
                out[0] = static_cast<uint8_t>(u & 0xFFu);
                out[1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
                out[2] = static_cast<uint8_t>((u >> 16) & 0xFFu);
                out += 3;
            }
        } else {
            // 32-bit integer PCM -> 24-bit
            for (size_t i = 0; i < total_samples; ++i) {
                int32_t s = unpack_buf_[i] >> 8;
                if (s > 8388607) s = 8388607;
                if (s < -8388608) s = -8388608;
                out[0] = static_cast<uint8_t>(s & 0xFF);
                out[1] = static_cast<uint8_t>((s >> 8) & 0xFF);
                out[2] = static_cast<uint8_t>((s >> 16) & 0xFF);
                out += 3;
            }
        }
    }

    delivered_samples_ += static_cast<int64_t>(frames_got);
    if (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_) {
        eof_ = true;
    }

    return static_cast<int>(static_cast<size_t>(frames_got) * out_frame_bytes);
}

} // namespace cuesheet
