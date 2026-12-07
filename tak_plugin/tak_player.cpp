#include "tak_player.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <mutex>

namespace takplugin {

namespace {

struct CachedTakInfo {
    std::wstring path_lower;
    uint64_t mtime = 0;
    uint64_t size = 0;
    TakFileInfo info;
};

std::mutex g_cache_mtx;
std::deque<CachedTakInfo> g_info_cache;
constexpr size_t kMaxCacheEntries = 32;

std::wstring LowerPathKey(const std::wstring& p) {
    std::wstring out = p;
    for (wchar_t& c : out) {
        if (c == L'/') c = L'\\';
    }
    if (!out.empty()) {
        CharLowerBuffW(&out[0], static_cast<DWORD>(out.size()));
    }
    return out;
}

bool PopulateStreamInfo(void* ssd, uint64_t file_size, TakFileInfo& out) {
    out = TakFileInfo{};
    const auto& api = GetTakApi();
    if (!ssd || !api.loaded) return false;

    bool got_v22 = false;
    if (api.ssd_get_stream_info_v22) {
        Ttak_str_StreamInfo_V22 si22 = {};
        if (api.ssd_get_stream_info_v22(ssd, &si22) == kTakResOk &&
            si22.Audio.DataType == kTakAudioDataTypePcm &&
            si22.Audio.SampleRate > 0 && si22.Audio.ChannelNum > 0 && si22.Audio.SampleBits > 0) {
            out.sample_rate = si22.Audio.SampleRate;
            out.channels = si22.Audio.ChannelNum;
            out.sample_bits = si22.Audio.SampleBits;
            out.valid_bits = (si22.Audio.HasExtension && si22.Audio.ValidBitsPerSample > 0)
                                 ? si22.Audio.ValidBitsPerSample
                                 : si22.Audio.SampleBits;
            out.block_size = si22.Audio.BlockSize;
            out.total_samples = si22.Sizes.SampleNum;
            out.frame_size_samples = si22.Sizes.FrameSizeInSamples;
            out.codec_id = si22.Encoder.Codec;
            if (si22.Audio.HasSpeakerAssignment && api.get_speaker_mask) {
                uint32_t mask = 0;
                if (api.get_speaker_mask(&si22.Audio, &mask) != kTakFalse) {
                    out.speaker_mask = mask;
                }
            }
            got_v22 = true;
        }
    }

    if (!got_v22) {
        Ttak_str_StreamInfo si = {};
        if (api.ssd_get_stream_info(ssd, &si) != kTakResOk ||
            si.Audio.DataType != kTakAudioDataTypePcm ||
            si.Audio.SampleRate <= 0 || si.Audio.ChannelNum <= 0 || si.Audio.SampleBits <= 0) {
            return false;
        }
        out.sample_rate = si.Audio.SampleRate;
        out.channels = si.Audio.ChannelNum;
        out.sample_bits = si.Audio.SampleBits;
        out.valid_bits = si.Audio.SampleBits;
        out.block_size = si.Audio.BlockSize;
        out.total_samples = si.Sizes.SampleNum;
        out.frame_size_samples = si.Sizes.FrameSizeInSamples;
        out.codec_id = si.Encoder.Codec;
    }

    if (out.sample_bits != 8 && out.sample_bits != 16 && out.sample_bits != 24) {
        return false;
    }
    if (out.block_size <= 0) {
        out.block_size = out.channels * (out.sample_bits / 8);
    }

    out.file_size = file_size;
    if (out.total_samples > 0 && out.sample_rate > 0) {
        double ms = (static_cast<double>(out.total_samples) * 1000.0) / static_cast<double>(out.sample_rate);
        out.duration_ms = static_cast<int>(std::llround(ms));
        if (out.duration_ms > 0) {
            out.avg_bitrate_kbps = static_cast<int>((file_size * 8ULL) / static_cast<uint64_t>(out.duration_ms));
        }
        double raw_bytes = static_cast<double>(out.total_samples) * static_cast<double>(out.block_size);
        if (raw_bytes > 0.0) {
            out.compression_ratio_pct = (static_cast<double>(file_size) * 100.0) / raw_bytes;
        }
    }

    if (api.get_codec_name) {
        char cname[64] = {};
        if (api.get_codec_name(out.codec_id, cname, sizeof(cname)) == kTakResOk && cname[0]) {
            out.codec_name = Utf8ToWide(cname, std::strlen(cname));
        }
    }
    if (out.codec_name.empty()) {
        out.codec_name = L"TAK";
    }

    if (api.ssd_get_encoder_info) {
        Ttak_str_MetaEncoderInfo mei = {};
        if (api.ssd_get_encoder_info(ssd, &mei) == kTakResOk && mei.Version > 0) {
            out.has_encoder_info = true;
            out.encoder_version = mei.Version;
            out.encoder_preset = mei.Preset;
            out.encoder_eval = mei.Evaluation;
        }
    }

    if (api.ssd_get_md5) {
        uint8_t md5[16] = {};
        if (api.ssd_get_md5(ssd, md5) == kTakResOk) {
            bool any_nz = false;
            for (uint8_t b : md5) {
                if (b != 0) { any_nz = true; break; }
            }
            if (any_nz) {
                out.has_md5 = true;
                std::memcpy(out.md5, md5, 16);
            }
        }
    }

    ReadApeV2FromTakDecoder(ssd, out.tags);
    out.valid = true;
    return true;
}

inline int16_t Clamp16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return static_cast<int16_t>(v);
}

inline int32_t SignExtend24(const uint8_t* p) {
    int32_t v = static_cast<int32_t>(p[0]) |
                (static_cast<int32_t>(p[1]) << 8) |
                (static_cast<int32_t>(p[2]) << 16);
    if (v & 0x00800000) v |= ~0x00FFFFFF;
    return v;
}

}  // namespace

bool ProbeTakFileCached(const std::wstring& path, TakFileInfo& out_info) {
    out_info = TakFileInfo{};
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }

    uint64_t mtime = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                     fad.ftLastWriteTime.dwLowDateTime;
    uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    std::wstring key = LowerPathKey(path);

    {
        std::lock_guard<std::mutex> lock(g_cache_mtx);
        for (const auto& e : g_info_cache) {
            if (e.path_lower == key && e.mtime == mtime && e.size == fsize) {
                out_info = e.info;
                return true;
            }
        }
    }

    if (!EnsureTakLibraryLoaded()) return false;
    const auto& api = GetTakApi();

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    TtakSSDOptions opts = {kTakCpuAny, kTakSsdOptBufferInput};
    void* ssd = api.ssd_create_from_stream(GetWin32TakStreamIo(), h, &opts, nullptr, nullptr);
    if (!ssd || api.ssd_valid(ssd) == kTakFalse) {
        if (ssd) api.ssd_destroy(ssd);
        CloseHandle(h);
        return false;
    }

    TakFileInfo info;
    bool ok = PopulateStreamInfo(ssd, fsize, info);
    api.ssd_destroy(ssd);
    CloseHandle(h);
    if (!ok) return false;

    out_info = info;
    {
        std::lock_guard<std::mutex> lock(g_cache_mtx);
        for (auto it = g_info_cache.begin(); it != g_info_cache.end(); ++it) {
            if (it->path_lower == key) {
                g_info_cache.erase(it);
                break;
            }
        }
        if (g_info_cache.size() >= kMaxCacheEntries) g_info_cache.pop_front();
        g_info_cache.push_back({std::move(key), mtime, fsize, std::move(info)});
    }
    return true;
}

void InvalidateTakInfoCache(const std::wstring& path) {
    std::lock_guard<std::mutex> lock(g_cache_mtx);
    if (path.empty()) {
        g_info_cache.clear();
        return;
    }
    std::wstring key = LowerPathKey(path);
    for (auto it = g_info_cache.begin(); it != g_info_cache.end(); ++it) {
        if (it->path_lower == key) {
            g_info_cache.erase(it);
            break;
        }
    }
}

TakStreamDecoder::TakStreamDecoder() = default;

TakStreamDecoder::~TakStreamDecoder() {
    Close();
}

void __cdecl TakStreamDecoder::OnDamage(void* user, TtakSSDDamageItem* damage) {
    auto* self = static_cast<TakStreamDecoder*>(user);
    if (self && damage && damage->SampleSize > 0) {
        self->damaged_samples_ += damage->SampleSize;
    }
}

bool TakStreamDecoder::Open(const std::wstring& path, int out_bps, const TakPluginSettings& settings) {
    Close();

    if (!EnsureTakLibraryLoaded()) return false;
    const auto& api = GetTakApi();

    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }
    uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    TtakSSDOptions opts = {};
    opts.Cpu = settings.use_cpu_optimizations ? kTakCpuAny : kTakCpuNone;
    opts.Flags = 0;
    if (settings.buffer_input) opts.Flags |= kTakSsdOptBufferInput;
    if (settings.skip_damaged_frames) opts.Flags |= kTakSsdOptSkipDamagedFrames;

    void* ssd = api.ssd_create_from_stream(GetWin32TakStreamIo(), h, &opts, &TakStreamDecoder::OnDamage, this);
    if (!ssd || api.ssd_valid(ssd) == kTakFalse) {
        if (ssd) api.ssd_destroy(ssd);
        CloseHandle(h);
        return false;
    }

    TakFileInfo info;
    if (!PopulateStreamInfo(ssd, fsize, info)) {
        api.ssd_destroy(ssd);
        CloseHandle(h);
        return false;
    }

    file_handle_ = h;
    ssd_ = ssd;
    info_ = std::move(info);
    current_sample_ = 0;
    damaged_samples_ = 0;
    eof_ = false;

    if (out_bps == 16 || out_bps == 24 || out_bps == 32) {
        out_bps_ = out_bps;
    } else {
        out_bps_ = (info_.sample_bits > 16) ? 24 : 16;
    }
    return true;
}

void TakStreamDecoder::Close() {
    if (ssd_) {
        const auto& api = GetTakApi();
        if (api.loaded && api.ssd_destroy) {
            api.ssd_destroy(ssd_);
        }
        ssd_ = nullptr;
    }
    if (file_handle_ != INVALID_HANDLE_VALUE) {
        CloseHandle(file_handle_);
        file_handle_ = INVALID_HANDLE_VALUE;
    }
    info_ = TakFileInfo{};
    current_sample_ = 0;
    damaged_samples_ = 0;
    eof_ = false;
    raw_buf_.clear();
}

bool TakStreamDecoder::SeekSample(int64_t sample_pos) {
    if (!ssd_) return false;
    const auto& api = GetTakApi();
    if (sample_pos < 0) sample_pos = 0;
    if (info_.total_samples > 0 && sample_pos > info_.total_samples) {
        sample_pos = info_.total_samples;
    }
    int32_t res = api.ssd_seek(ssd_, sample_pos);
    if (res != kTakResOk && res != kTakResSsdFrameDamaged && res != kTakResSsdMetaDataMissing) {
        return false;
    }
    current_sample_ = (api.ssd_get_read_pos) ? api.ssd_get_read_pos(ssd_) : sample_pos;
    eof_ = (info_.total_samples > 0 && current_sample_ >= info_.total_samples);
    return true;
}

bool TakStreamDecoder::SeekMs(int time_ms) {
    if (time_ms < 0) time_ms = 0;
    if (info_.sample_rate <= 0) return false;
    int64_t sample_pos = (static_cast<int64_t>(time_ms) * info_.sample_rate) / 1000LL;
    return SeekSample(sample_pos);
}

int TakStreamDecoder::ReadFrames(void* dst, int max_frames) {
    if (!ssd_ || !dst || max_frames <= 0 || eof_) return 0;
    const auto& api = GetTakApi();

    const int ch = info_.channels;
    const int src_bps = info_.sample_bits;
    const int block_sz = info_.block_size;

    // Fast path: direct decode into dst when source format matches output format exactly
    if ((src_bps == 16 && out_bps_ == 16) || (src_bps == 24 && out_bps_ == 24)) {
        int32_t read_frames = 0;
        int32_t res = api.ssd_read_audio(ssd_, dst, max_frames, &read_frames);
        if (res != kTakResOk && res != kTakResSsdFrameDamaged) {
            if (read_frames <= 0) {
                eof_ = true;
                return (res >= kTakResSsdFatalErrorFirst) ? -1 : 0;
            }
        }
        if (read_frames <= 0) {
            eof_ = true;
            return 0;
        }
        current_sample_ += read_frames;
        if (info_.total_samples > 0 && current_sample_ >= info_.total_samples) {
            eof_ = true;
        }
        return read_frames;
    }

    size_t need_bytes = static_cast<size_t>(max_frames) * static_cast<size_t>(block_sz);
    if (raw_buf_.size() < need_bytes) raw_buf_.resize(need_bytes);

    int32_t read_frames = 0;
    int32_t res = api.ssd_read_audio(ssd_, raw_buf_.data(), max_frames, &read_frames);
    if (res != kTakResOk && res != kTakResSsdFrameDamaged) {
        if (read_frames <= 0) {
            eof_ = true;
            return (res >= kTakResSsdFatalErrorFirst) ? -1 : 0;
        }
    }
    if (read_frames <= 0) {
        eof_ = true;
        return 0;
    }

    const int total_samples = read_frames * ch;
    const uint8_t* src = raw_buf_.data();

    if (out_bps_ == 16) {
        auto* out = static_cast<int16_t*>(dst);
        if (src_bps == 8) {
            // WAV/TAK 8-bit PCM is unsigned (0..255, center 128)
            for (int i = 0; i < total_samples; ++i) {
                out[i] = static_cast<int16_t>((static_cast<int>(src[i]) - 128) << 8);
            }
        } else if (src_bps == 24) {
            // Round 24-bit signed LE to 16-bit signed LE
            for (int i = 0; i < total_samples; ++i) {
                int32_t s24 = SignExtend24(src + static_cast<size_t>(i) * 3);
                out[i] = Clamp16((s24 + 128) >> 8);
            }
        }
    } else if (out_bps_ == 24) {
        auto* out = static_cast<uint8_t*>(dst);
        if (src_bps == 8) {
            for (int i = 0; i < total_samples; ++i) {
                int32_t s24 = (static_cast<int32_t>(src[i]) - 128) << 16;
                out[i * 3 + 0] = static_cast<uint8_t>(s24 & 0xFF);
                out[i * 3 + 1] = static_cast<uint8_t>((s24 >> 8) & 0xFF);
                out[i * 3 + 2] = static_cast<uint8_t>((s24 >> 16) & 0xFF);
            }
        } else if (src_bps == 16) {
            const auto* s16 = reinterpret_cast<const int16_t*>(src);
            for (int i = 0; i < total_samples; ++i) {
                int32_t s24 = static_cast<int32_t>(s16[i]) << 8;
                out[i * 3 + 0] = 0;
                out[i * 3 + 1] = static_cast<uint8_t>((s24 >> 8) & 0xFF);
                out[i * 3 + 2] = static_cast<uint8_t>((s24 >> 16) & 0xFF);
            }
        }
    } else if (out_bps_ == 32) {
        auto* out = static_cast<float*>(dst);
        if (src_bps == 8) {
            for (int i = 0; i < total_samples; ++i) {
                out[i] = static_cast<float>(static_cast<int>(src[i]) - 128) / 128.0f;
            }
        } else if (src_bps == 16) {
            const auto* s16 = reinterpret_cast<const int16_t*>(src);
            for (int i = 0; i < total_samples; ++i) {
                out[i] = static_cast<float>(s16[i]) / 32768.0f;
            }
        } else if (src_bps == 24) {
            for (int i = 0; i < total_samples; ++i) {
                int32_t s24 = SignExtend24(src + static_cast<size_t>(i) * 3);
                out[i] = static_cast<float>(s24) / 8388608.0f;
            }
        }
    }

    current_sample_ += read_frames;
    if (info_.total_samples > 0 && current_sample_ >= info_.total_samples) {
        eof_ = true;
    }
    return read_frames;
}

void TakStreamDecoder::Downconvert24To16(const uint8_t* src24, int16_t* dst16, int total_samples) {
    for (int i = 0; i < total_samples; ++i) {
        int32_t s24 = SignExtend24(src24 + static_cast<size_t>(i) * 3);
        dst16[i] = Clamp16((s24 + 128) >> 8);
    }
}

int TakStreamDecoder::CurrentPosMs() const {
    if (info_.sample_rate <= 0) return 0;
    return static_cast<int>((current_sample_ * 1000LL) / info_.sample_rate);
}

int TakStreamDecoder::CurrentBitrateKbps(bool live_frame) const {
    if (live_frame && ssd_) {
        const auto& api = GetTakApi();
        if (api.loaded && api.ssd_get_cur_frame_bitrate) {
            int32_t bps = api.ssd_get_cur_frame_bitrate(ssd_);
            if (bps > 0) {
                // tak_SSD_GetCurFrameBitRate returns compressed bits per second
                int kbps = (bps + 500) / 1000;
                return (kbps > 0) ? kbps : 1;
            }
        }
    }
    return info_.avg_bitrate_kbps;
}

}  // namespace takplugin
