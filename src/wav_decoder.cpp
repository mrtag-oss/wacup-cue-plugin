#include "wav_decoder.h"
#include "cue_parser.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace cuesheet {

namespace {

uint16_t ReadLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t ReadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t ReadLE64(const uint8_t* p) {
    return static_cast<uint64_t>(ReadLE32(p)) |
           (static_cast<uint64_t>(ReadLE32(p + 4)) << 32);
}

bool ReadExactBytes(HANDLE h, void* buf, DWORD len) {
    uint8_t* dst = static_cast<uint8_t*>(buf);
    DWORD total = 0;
    while (total < len) {
        DWORD got = 0;
        if (!ReadFile(h, dst + total, len - total, &got, nullptr) || got == 0) {
            return false;
        }
        total += got;
    }
    return true;
}

struct WavHeader {
    uint16_t format_tag = 0;
    bool is_float = false;
    uint32_t channels = 0;
    uint32_t sample_rate = 0;
    uint32_t bits_per_sample = 0;
    uint32_t block_align = 0;
    uint64_t data_offset = 0;
    uint64_t data_bytes = 0;
    uint64_t file_size = 0;
};

// KSDATAFORMAT_SUBTYPE_PCM & KSDATAFORMAT_SUBTYPE_IEEE_FLOAT tail bytes
const uint8_t kGuidTail[12] = {0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

bool ParseWavHeader(HANDLE h, uint64_t file_size, WavHeader& out) {
    out = WavHeader{};
    out.file_size = file_size;

    uint8_t riff[12] = {};
    if (!ReadExactBytes(h, riff, 12)) {
        return false;
    }
    bool is_rf64 = (std::memcmp(riff, "RF64", 4) == 0);
    if ((!is_rf64 && std::memcmp(riff, "RIFF", 4) != 0) ||
        std::memcmp(riff + 8, "WAVE", 4) != 0) {
        return false;
    }

    bool got_fmt = false;
    bool got_data = false;
    uint64_t rf64_data_size = 0;

    for (int i = 0; i < 128; ++i) {
        uint8_t chdr[8] = {};
        if (!ReadExactBytes(h, chdr, 8)) break;
        uint32_t csize = ReadLE32(chdr + 4);

        if (is_rf64 && std::memcmp(chdr, "ds64", 4) == 0 && csize >= 24) {
            uint8_t ds64[24] = {};
            if (!ReadExactBytes(h, ds64, 24)) break;
            rf64_data_size = ReadLE64(ds64 + 8);
            uint64_t skip_len = (static_cast<uint64_t>(csize) - 24ULL) + (csize & 1u);
            if (skip_len > 0) {
                LARGE_INTEGER skip = {};
                skip.QuadPart = static_cast<LONGLONG>(skip_len);
                if (!SetFilePointerEx(h, skip, nullptr, FILE_CURRENT)) break;
            }
        } else if (std::memcmp(chdr, "fmt ", 4) == 0 && csize >= 16) {
            uint32_t to_read = std::min<uint32_t>(csize, 40);
            uint8_t fmt[40] = {};
            if (!ReadExactBytes(h, fmt, to_read)) break;

            uint16_t tag = ReadLE16(fmt + 0);
            out.channels = ReadLE16(fmt + 2);
            out.sample_rate = ReadLE32(fmt + 4);
            out.block_align = ReadLE16(fmt + 12);
            out.bits_per_sample = ReadLE16(fmt + 14);
            out.format_tag = tag;

            if (tag == 0xFFFE && to_read >= 40) {
                // WAVE_FORMAT_EXTENSIBLE
                uint16_t valid_bits = ReadLE16(fmt + 18);
                (void)valid_bits;
                uint32_t sub_tag = ReadLE32(fmt + 24);
                if (std::memcmp(fmt + 28, kGuidTail, 12) == 0) {
                    if (sub_tag == 1) {
                        out.format_tag = 1;
                    } else if (sub_tag == 3) {
                        out.format_tag = 3;
                    }
                }
            }

            out.is_float = (out.format_tag == 3);
            got_fmt = true;

            uint64_t skip_len = (static_cast<uint64_t>(csize) - to_read) + (csize & 1u);
            if (skip_len > 0) {
                LARGE_INTEGER skip = {};
                skip.QuadPart = static_cast<LONGLONG>(skip_len);
                if (!SetFilePointerEx(h, skip, nullptr, FILE_CURRENT)) break;
            }
        } else if (std::memcmp(chdr, "data", 4) == 0) {
            LARGE_INTEGER cur = {};
            LARGE_INTEGER zero = {};
            if (!SetFilePointerEx(h, zero, &cur, FILE_CURRENT)) break;
            out.data_offset = static_cast<uint64_t>(cur.QuadPart);
            if (is_rf64 && csize == 0xFFFFFFFFu && rf64_data_size > 0) {
                out.data_bytes = rf64_data_size;
            } else {
                out.data_bytes = csize;
            }
            if (out.data_offset < file_size) {
                uint64_t avail = file_size - out.data_offset;
                if (out.data_bytes == 0 || out.data_bytes > avail) {
                    out.data_bytes = avail;
                }
            } else {
                out.data_bytes = 0;
            }
            got_data = true;
            break;
        } else {
            LARGE_INTEGER skip = {};
            skip.QuadPart = static_cast<LONGLONG>(static_cast<uint64_t>(csize) + (csize & 1u));
            if (!SetFilePointerEx(h, skip, nullptr, FILE_CURRENT)) break;
        }
    }

    if (!got_fmt || !got_data) return false;
    if (out.format_tag != 1 && out.format_tag != 3) return false;
    if (out.sample_rate == 0 || out.channels == 0 || out.channels > 8 || out.block_align == 0) return false;
    if (out.is_float) {
        if (out.bits_per_sample != 32 && out.bits_per_sample != 64) return false;
    } else {
        if (out.bits_per_sample != 8 && out.bits_per_sample != 16 &&
            out.bits_per_sample != 24 && out.bits_per_sample != 32) {
            return false;
        }
    }
    if (out.block_align < out.channels * (out.bits_per_sample / 8)) return false;
    return true;
}

inline int32_t Clamp24(int32_t v) {
    if (v > 8388607) return 8388607;
    if (v < -8388608) return -8388608;
    return v;
}

inline int16_t Clamp16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return static_cast<int16_t>(v);
}

inline void WriteSample(uint8_t*& out, int32_t sample24, uint32_t out_bps) {
    if (out_bps == 24) {
        uint32_t v = static_cast<uint32_t>(Clamp24(sample24));
        out[0] = static_cast<uint8_t>(v & 0xFFu);
        out[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        out[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        out += 3;
    } else {
        uint16_t s = static_cast<uint16_t>(Clamp16(sample24 >> 8));
        out[0] = static_cast<uint8_t>(s & 0xFFu);
        out[1] = static_cast<uint8_t>((s >> 8) & 0xFFu);
        out += 2;
    }
}

} // namespace

bool IsWavExtension(const std::wstring& ext_lower) {
    return ext_lower == L"wav" || ext_lower == L"wave";
}

bool ProbeWavFile(const std::wstring& path, AudioFormatInfo& out_info) {
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }

    uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    WavHeader hdr;
    bool ok = ParseWavHeader(h, fsize, hdr);
    CloseHandle(h);
    if (!ok) {
        return false;
    }

    AudioFormatInfo info;
    info.sample_rate = hdr.sample_rate;
    info.channels = hdr.channels;
    info.bits_per_sample = hdr.bits_per_sample;
    info.total_samples = static_cast<int64_t>(hdr.data_bytes / hdr.block_align);
    info.duration_ms = SamplesToMs(info.total_samples, info.sample_rate);
    info.file_size = fsize;
    info.codec_name = L"WAV";
    if (info.duration_ms > 0) {
        info.bitrate_kbps = static_cast<int>((fsize * 8ULL) / static_cast<uint64_t>(info.duration_ms));
    }
    out_info = info;
    return true;
}

WavTrackDecoder::WavTrackDecoder() = default;

WavTrackDecoder::~WavTrackDecoder() {
    Close();
}

bool WavTrackDecoder::Open(const std::wstring& path, int64_t start_sample, int64_t end_sample, int preferred_bps) {
    Close();

    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }
    uint64_t fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    WavHeader hdr;
    if (!ParseWavHeader(h, fsize, hdr)) {
        CloseHandle(h);
        return false;
    }

    file_handle_ = h;
    data_offset_ = hdr.data_offset;
    data_bytes_ = hdr.data_bytes;
    sample_rate_ = hdr.sample_rate;
    channels_ = hdr.channels;
    src_bps_ = hdr.bits_per_sample;
    src_block_align_ = hdr.block_align;
    src_is_float_ = hdr.is_float;
    total_file_samples_ = static_cast<int64_t>(data_bytes_ / src_block_align_);

    if (preferred_bps == 16 || preferred_bps == 24) {
        output_bps_ = static_cast<uint32_t>(preferred_bps);
    } else if (!src_is_float_ && src_bps_ > 16) {
        output_bps_ = 24;
    } else {
        output_bps_ = 16;
    }

    int64_t total_ms = SamplesToMs(total_file_samples_, sample_rate_);
    bitrate_kbps_ = (total_ms > 0) ? static_cast<int>((fsize * 8ULL) / static_cast<uint64_t>(total_ms)) : 0;

    if (start_sample < 0) start_sample = 0;
    if (start_sample > total_file_samples_) start_sample = total_file_samples_;
    start_sample_ = start_sample;

    if (end_sample < 0 || end_sample > total_file_samples_) {
        end_sample_ = total_file_samples_;
    } else {
        end_sample_ = std::max(start_sample_, end_sample);
    }

    if (!SeekToTrackSample(0)) {
        Close();
        return false;
    }
    return true;
}

void WavTrackDecoder::Close() {
    if (file_handle_) {
        CloseHandle(static_cast<HANDLE>(file_handle_));
        file_handle_ = nullptr;
    }
    data_offset_ = 0;
    data_bytes_ = 0;
    sample_rate_ = 0;
    channels_ = 0;
    src_bps_ = 0;
    src_block_align_ = 0;
    src_is_float_ = false;
    output_bps_ = 16;
    total_file_samples_ = 0;
    bitrate_kbps_ = 0;
    start_sample_ = 0;
    end_sample_ = 0;
    delivered_samples_ = 0;
    eof_ = false;
    stream_eof_ = false;
    raw_buf_.clear();
}

bool WavTrackDecoder::ContinueToRange(int64_t new_start_sample, int64_t new_end_sample) {
    if (!file_handle_ || stream_eof_ || end_sample_ <= 0 || delivered_samples_ <= 0) {
        return false;
    }
    if ((start_sample_ + delivered_samples_) != end_sample_ || new_start_sample != end_sample_) {
        return false;
    }

    int64_t clamped_end = 0;
    if (new_end_sample < 0 || new_end_sample > total_file_samples_) {
        clamped_end = total_file_samples_;
    } else {
        clamped_end = std::max(new_start_sample, new_end_sample);
    }

    start_sample_ = new_start_sample;
    end_sample_ = clamped_end;
    delivered_samples_ = 0;
    eof_ = (start_sample_ >= end_sample_);
    return true;
}

bool WavTrackDecoder::SeekToTrackSample(int64_t rel_sample) {
    if (!file_handle_) return false;
    stream_eof_ = false;
    int64_t track_len = end_sample_ - start_sample_;
    if (rel_sample < 0) rel_sample = 0;
    if (rel_sample > track_len) rel_sample = track_len;

    int64_t abs_sample = start_sample_ + rel_sample;
    LARGE_INTEGER pos = {};
    pos.QuadPart = static_cast<LONGLONG>(data_offset_ + static_cast<uint64_t>(abs_sample) * src_block_align_);
    if (!SetFilePointerEx(static_cast<HANDLE>(file_handle_), pos, nullptr, FILE_BEGIN)) {
        return false;
    }

    delivered_samples_ = rel_sample;
    eof_ = (abs_sample >= end_sample_);
    return true;
}

int WavTrackDecoder::ReadPcm(uint8_t* dst, size_t max_bytes) {
    if (!file_handle_ || !dst || max_bytes == 0 || eof_) {
        return 0;
    }

    const size_t out_frame_bytes = static_cast<size_t>(channels_) * (output_bps_ / 8);
    if (out_frame_bytes == 0 || src_block_align_ == 0) return -1;

    int64_t remaining_samples = end_sample_ - (start_sample_ + delivered_samples_);
    if (remaining_samples <= 0) {
        eof_ = true;
        return 0;
    }

    constexpr size_t kMaxOutBytes = 16u * 1024u * 1024u;
    constexpr size_t kMaxRawBytes = 4u * 1024u * 1024u;
    int64_t max_frames_out = static_cast<int64_t>(std::min<size_t>(max_bytes, kMaxOutBytes) / out_frame_bytes);
    int64_t max_frames_raw = static_cast<int64_t>(kMaxRawBytes / src_block_align_);
    if (max_frames_out <= 0 || max_frames_raw <= 0) return 0;

    int64_t frames_to_read = std::min(remaining_samples, std::min(max_frames_out, max_frames_raw));
    size_t raw_bytes_needed = static_cast<size_t>(frames_to_read) * src_block_align_;

    // Fast zero-copy path when source matches output format directly (16-bit or 24-bit packed PCM)
    if (!src_is_float_ && src_bps_ == output_bps_ && src_block_align_ == out_frame_bytes) {
        DWORD got = 0;
        if (!ReadFile(static_cast<HANDLE>(file_handle_), dst, static_cast<DWORD>(raw_bytes_needed), &got, nullptr)) {
            stream_eof_ = true;
            eof_ = true;
            return -1;
        }
        if (got == 0) {
            stream_eof_ = true;
            eof_ = true;
            return 0;
        }
        size_t remainder = static_cast<size_t>(got) % src_block_align_;
        if (remainder != 0) {
            LARGE_INTEGER back = {};
            back.QuadPart = -static_cast<LONGLONG>(remainder);
            SetFilePointerEx(static_cast<HANDLE>(file_handle_), back, nullptr, FILE_CURRENT);
        }
        size_t complete_bytes = static_cast<size_t>(got) - remainder;
        int64_t frames_got = static_cast<int64_t>(complete_bytes / out_frame_bytes);
        if (frames_got == 0) {
            stream_eof_ = true;
            eof_ = true;
            return 0;
        }
        delivered_samples_ += frames_got;
        if (start_sample_ + delivered_samples_ >= end_sample_) {
            eof_ = true;
        }
        return static_cast<int>(complete_bytes);
    }

    // Conversion path (8-bit unsigned, 24<->16-bit, 32-bit int, 32/64-bit IEEE float)
    if (raw_buf_.size() < raw_bytes_needed) {
        raw_buf_.resize(raw_bytes_needed);
    }
    DWORD got = 0;
    if (!ReadFile(static_cast<HANDLE>(file_handle_), raw_buf_.data(), static_cast<DWORD>(raw_bytes_needed), &got, nullptr)) {
        stream_eof_ = true;
        eof_ = true;
        return -1;
    }
    if (got == 0) {
        stream_eof_ = true;
        eof_ = true;
        return 0;
    }

    size_t remainder = static_cast<size_t>(got) % src_block_align_;
    if (remainder != 0) {
        LARGE_INTEGER back = {};
        back.QuadPart = -static_cast<LONGLONG>(remainder);
        SetFilePointerEx(static_cast<HANDLE>(file_handle_), back, nullptr, FILE_CURRENT);
    }

    size_t frames_got = static_cast<size_t>(got) / src_block_align_;
    if (frames_got == 0) {
        stream_eof_ = true;
        eof_ = true;
        return 0;
    }

    uint8_t* out = dst;
    const size_t src_sample_bytes = src_bps_ / 8;
    for (size_t f = 0; f < frames_got; ++f) {
        const uint8_t* frame = raw_buf_.data() + f * src_block_align_;
        for (uint32_t c = 0; c < channels_; ++c) {
            const uint8_t* sp = frame + c * src_sample_bytes;
            int32_t sample24 = 0;
            if (src_is_float_) {
                double fv = 0.0;
                if (src_bps_ == 32) {
                    float f32 = 0.0f;
                    std::memcpy(&f32, sp, 4);
                    fv = static_cast<double>(f32);
                } else {
                    std::memcpy(&fv, sp, 8);
                }
                if (!std::isfinite(fv)) fv = 0.0;
                if (fv > 1.0) fv = 1.0;
                if (fv < -1.0) fv = -1.0;
                sample24 = static_cast<int32_t>(std::lrint(fv * 8388607.0));
            } else if (src_bps_ == 8) {
                sample24 = static_cast<int32_t>(static_cast<uint32_t>(static_cast<int32_t>(sp[0]) - 128) << 16);
            } else if (src_bps_ == 16) {
                int16_t s16 = static_cast<int16_t>(ReadLE16(sp));
                sample24 = static_cast<int32_t>(static_cast<uint32_t>(static_cast<int32_t>(s16)) << 8);
            } else if (src_bps_ == 24) {
                uint32_t u = static_cast<uint32_t>(sp[0]) |
                             (static_cast<uint32_t>(sp[1]) << 8) |
                             (static_cast<uint32_t>(sp[2]) << 16);
                if (u & 0x800000u) u |= 0xFF000000u;
                sample24 = static_cast<int32_t>(u);
            } else if (src_bps_ == 32) {
                int32_t s32 = static_cast<int32_t>(ReadLE32(sp));
                sample24 = s32 >> 8;
            }
            WriteSample(out, sample24, output_bps_);
        }
    }

    delivered_samples_ += static_cast<int64_t>(frames_got);
    if (start_sample_ + delivered_samples_ >= end_sample_) {
        eof_ = true;
    }
    return static_cast<int>(frames_got * out_frame_bytes);
}

} // namespace cuesheet
