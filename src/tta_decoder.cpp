#include "tta_decoder.h"
#include "cue_parser.h"

#include <windows.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>

namespace cuesheet {

namespace {

constexpr double kTtaFrameTime = 1.04489795918367346939; // 256 / 245 sec

uint16_t ReadLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t ReadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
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

uint32_t ComputeCrc32(const uint8_t* data, size_t len) {
    static const std::array<uint32_t, 256> table = []() {
        std::array<uint32_t, 256> t{};
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int b = 0; b < 8; ++b) {
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            }
            t[i] = c;
        }
        return t;
    }();
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; ++i) {
        crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
    }
    return crc ^ 0xFFFFFFFFu;
}

// Skip optional ID3v2 header(s) at the start of a TTA file.
bool SkipId3v2(HANDLE h, uint64_t& out_offset) {
    out_offset = 0;
    LARGE_INTEGER pos = {};
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) return false;

    for (int iter = 0; iter < 4; ++iter) {
        uint8_t hdr[10] = {};
        DWORD got = 0;
        if (!ReadFile(h, hdr, 10, &got, nullptr) || got < 10) {
            break;
        }
        if (hdr[0] == 'I' && hdr[1] == 'D' && hdr[2] == '3' &&
            hdr[3] < 0xFF && hdr[4] < 0xFF &&
            (hdr[6] & 0x80) == 0 && (hdr[7] & 0x80) == 0 &&
            (hdr[8] & 0x80) == 0 && (hdr[9] & 0x80) == 0) {
            uint32_t sz = (static_cast<uint32_t>(hdr[6]) << 21) |
                          (static_cast<uint32_t>(hdr[7]) << 14) |
                          (static_cast<uint32_t>(hdr[8]) << 7) |
                          static_cast<uint32_t>(hdr[9]);
            uint64_t skip = 10ULL + sz + ((hdr[5] & 0x10) ? 10ULL : 0ULL);
            out_offset += skip;
            LARGE_INTEGER target = {};
            target.QuadPart = static_cast<LONGLONG>(out_offset);
            if (!SetFilePointerEx(h, target, nullptr, FILE_BEGIN)) return false;
        } else {
            break;
        }
    }

    LARGE_INTEGER target = {};
    target.QuadPart = static_cast<LONGLONG>(out_offset);
    return SetFilePointerEx(h, target, nullptr, FILE_BEGIN) != FALSE;
}

struct TtaHeader {
    uint16_t format = 0;
    uint16_t channels = 0;
    uint16_t bps = 0;
    uint32_t sample_rate = 0;
    uint32_t total_samples = 0;
    uint32_t frame_len = 0;
    uint32_t total_frames = 0;
    uint64_t seek_table_offset = 0;
};

bool ParseTtaHeader(HANDLE h, TtaHeader& out) {
    out = TtaHeader{};
    uint64_t base_off = 0;
    if (!SkipId3v2(h, base_off)) return false;

    uint8_t hdr[22] = {};
    if (!ReadExactBytes(h, hdr, 22)) return false;
    if (std::memcmp(hdr, "TTA1", 4) != 0) return false;

    uint32_t crc_calc = ComputeCrc32(hdr, 18);
    uint32_t crc_file = ReadLE32(hdr + 18);
    if (crc_calc != crc_file) return false;

    out.format = ReadLE16(hdr + 4);
    out.channels = ReadLE16(hdr + 6);
    out.bps = ReadLE16(hdr + 8);
    out.sample_rate = ReadLE32(hdr + 10);
    out.total_samples = ReadLE32(hdr + 14);

    if (out.format != 1) return false; // Standard uncompressed PCM TTA1
    if (out.channels == 0 || out.channels > 8) return false;
    if (out.bps != 8 && out.bps != 16 && out.bps != 24) return false;
    if (out.sample_rate == 0 || out.sample_rate > 6553600u || out.total_samples == 0) return false;

    double raw_frame_len = kTtaFrameTime * static_cast<double>(out.sample_rate);
    if (raw_frame_len < 1.0 || raw_frame_len > static_cast<double>(8u * 1024u * 1024u)) return false;
    out.frame_len = static_cast<uint32_t>(raw_frame_len);
    if (out.frame_len == 0 || out.frame_len > 8u * 1024u * 1024u) return false;

    uint32_t last_len = out.total_samples % out.frame_len;
    out.total_frames = (out.total_samples / out.frame_len) + (last_len ? 1u : 0u);
    if (out.total_frames == 0 || out.total_frames > 10000000u) return false;

    out.seek_table_offset = base_off + 22ULL;
    return true;
}

// LSB-first TTA1 bitstream reader over an in-memory frame buffer.
struct TtaBitReader {
    const uint8_t* ptr = nullptr;
    const uint8_t* end = nullptr;
    uint64_t bit_cache = 0;
    uint32_t bit_count = 0;
    bool overflow = false;

    void Init(const uint8_t* data, size_t len) {
        ptr = data;
        end = data + len;
        bit_cache = 0;
        bit_count = 0;
        overflow = false;
    }

    inline uint32_t ReadUnary() {
        uint32_t unary = 0;
        while (true) {
            if (bit_count == 0) {
                if (ptr >= end) {
                    overflow = true;
                    return unary;
                }
                bit_cache = *ptr++;
                bit_count = 8;
            }
            if ((bit_cache & 1ULL) == 0ULL) {
                bit_cache >>= 1;
                --bit_count;
                return unary;
            }
            // Fast path when all remaining bits in cache are 1
            if (bit_count < 64 && bit_cache == ((1ULL << bit_count) - 1ULL)) {
                unary += bit_count;
                bit_count = 0;
                bit_cache = 0;
            } else {
                bit_cache >>= 1;
                --bit_count;
                ++unary;
            }
        }
    }

    inline uint32_t ReadBits(uint32_t nbits) {
        if (nbits == 0) return 0;
        while (bit_count < nbits) {
            if (ptr >= end) {
                overflow = true;
                return 0;
            }
            bit_cache |= static_cast<uint64_t>(*ptr++) << bit_count;
            bit_count += 8;
        }
        uint64_t mask = (nbits >= 32) ? 0xFFFFFFFFULL : ((1ULL << nbits) - 1ULL);
        uint32_t val = static_cast<uint32_t>(bit_cache & mask);
        bit_cache >>= nbits;
        bit_count -= nbits;
        return val;
    }
};

struct TtaRice {
    uint32_t k0 = 10;
    uint32_t k1 = 10;
    uint32_t sum0 = 1u << 14; // shift_16[10]
    uint32_t sum1 = 1u << 14;
};

struct TtaFilter {
    int32_t shift = 9;
    int32_t round = 256;
    int32_t error = 0;
    int32_t qm[8] = {};
    int32_t dx[8] = {};
    int32_t dl[8] = {};
};

struct TtaChannelState {
    TtaFilter flt;
    TtaRice rice;
    int32_t last = 0;
};

constexpr uint32_t kShift16[20] = {
    0x00000010u, 0x00000020u, 0x00000040u, 0x00000080u,
    0x00000100u, 0x00000200u, 0x00000400u, 0x00000800u,
    0x00001000u, 0x00002000u, 0x00004000u, 0x00008000u,
    0x00010000u, 0x00020000u, 0x00040000u, 0x00080000u,
    0x00100000u, 0x00200000u, 0x00400000u, 0x00800000u
};

inline void HybridFilterDecode(TtaFilter& f, int32_t& in) {
    int32_t* pA = f.dl;
    int32_t* pB = f.qm;
    int32_t* pM = f.dx;
    int32_t sum = f.round;

    if (f.error < 0) {
        pB[0] -= pM[0]; pB[1] -= pM[1]; pB[2] -= pM[2]; pB[3] -= pM[3];
        pB[4] -= pM[4]; pB[5] -= pM[5]; pB[6] -= pM[6]; pB[7] -= pM[7];
    } else if (f.error > 0) {
        pB[0] += pM[0]; pB[1] += pM[1]; pB[2] += pM[2]; pB[3] += pM[3];
        pB[4] += pM[4]; pB[5] += pM[5]; pB[6] += pM[6]; pB[7] += pM[7];
    }

    sum += pA[0] * pB[0] + pA[1] * pB[1] + pA[2] * pB[2] + pA[3] * pB[3] +
           pA[4] * pB[4] + pA[5] * pB[5] + pA[6] * pB[6] + pA[7] * pB[7];

    pM[0] = pM[1];
    pM[1] = pM[2];
    pM[2] = pM[3];
    pM[3] = pM[4];
    pM[4] = ((pA[4] >> 30) | 1);
    pM[5] = static_cast<int32_t>(static_cast<uint32_t>((pA[5] >> 30) | 1) << 1);
    pM[6] = static_cast<int32_t>(static_cast<uint32_t>((pA[6] >> 30) | 1) << 1);
    pM[7] = static_cast<int32_t>(static_cast<uint32_t>((pA[7] >> 30) | 1) << 2);

    f.error = in;
    in += (sum >> f.shift);

    pA[0] = pA[1];
    pA[1] = pA[2];
    pA[2] = pA[3];
    pA[3] = pA[4];
    pA[4] = -pA[5];
    pA[5] = -pA[6];
    pA[6] = in - pA[7];
    pA[7] = in;
    pA[5] += pA[6];
    pA[4] += pA[5];
}

inline int16_t Clamp16(int64_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return static_cast<int16_t>(v);
}

inline int32_t Clamp24(int64_t v) {
    if (v > 8388607) return 8388607;
    if (v < -8388608) return -8388608;
    return static_cast<int32_t>(v);
}

} // namespace

bool IsTtaExtension(const std::wstring& ext_lower) {
    return ext_lower == L"tta";
}

bool ProbeTtaFile(const std::wstring& path, AudioFormatInfo& out_info) {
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

    TtaHeader hdr;
    bool ok = ParseTtaHeader(h, hdr);
    CloseHandle(h);
    if (!ok) {
        return false;
    }

    AudioFormatInfo info;
    info.sample_rate = hdr.sample_rate;
    info.channels = hdr.channels;
    info.bits_per_sample = hdr.bps;
    info.total_samples = static_cast<int64_t>(hdr.total_samples);
    info.duration_ms = SamplesToMs(info.total_samples, info.sample_rate);
    info.file_size = fsize;
    info.codec_name = L"TTA";
    if (info.duration_ms > 0) {
        info.bitrate_kbps = static_cast<int>((fsize * 8ULL) / static_cast<uint64_t>(info.duration_ms));
    }
    out_info = info;
    return true;
}

TtaTrackDecoder::TtaTrackDecoder() = default;

TtaTrackDecoder::~TtaTrackDecoder() {
    Close();
}

bool TtaTrackDecoder::Open(const std::wstring& path, int64_t start_sample, int64_t end_sample, int preferred_bps) {
    Close();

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

    TtaHeader hdr;
    if (!ParseTtaHeader(h, hdr)) {
        CloseHandle(h);
        return false;
    }

    // Read seek table (total_frames * 4 bytes) + 4-byte seek table CRC32
    const uint64_t st_bytes_u64 = static_cast<uint64_t>(hdr.total_frames) * 4ULL;
    if (hdr.seek_table_offset > fsize ||
        st_bytes_u64 + 4ULL > fsize - hdr.seek_table_offset ||
        st_bytes_u64 + 4ULL > static_cast<uint64_t>(0xFFFFFFFFu)) {
        CloseHandle(h);
        return false;
    }
    const size_t st_bytes = static_cast<size_t>(st_bytes_u64);
    std::vector<uint8_t> st_buf(st_bytes + 4);
    if (!ReadExactBytes(h, st_buf.data(), static_cast<DWORD>(st_buf.size()))) {
        CloseHandle(h);
        return false;
    }

    uint32_t st_crc_calc = ComputeCrc32(st_buf.data(), st_bytes);
    uint32_t st_crc_file = ReadLE32(st_buf.data() + st_bytes);
    if (st_crc_calc != st_crc_file) {
        CloseHandle(h);
        return false;
    }

    frame_sizes_.resize(hdr.total_frames);
    frame_offsets_.resize(hdr.total_frames);
    uint64_t cur_off = hdr.seek_table_offset + static_cast<uint64_t>(st_buf.size());
    for (uint32_t i = 0; i < hdr.total_frames; ++i) {
        uint32_t fsz = ReadLE32(st_buf.data() + static_cast<size_t>(i) * 4);
        frame_offsets_[i] = cur_off;
        frame_sizes_[i] = fsz;
        cur_off += fsz;
    }

    file_handle_ = h;
    file_size_ = fsize;
    sample_rate_ = hdr.sample_rate;
    channels_ = hdr.channels;
    src_bps_ = hdr.bps;
    frame_len_ = hdr.frame_len;
    total_frames_ = hdr.total_frames;
    total_file_samples_ = static_cast<int64_t>(hdr.total_samples);

    if (preferred_bps == 16 || preferred_bps == 24) {
        output_bps_ = static_cast<uint32_t>(preferred_bps);
    } else if (src_bps_ > 16) {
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

    cur_frame_index_ = UINT32_MAX;
    cur_frame_samples_ = 0;
    cur_frame_pos_ = 0;
    delivered_samples_ = 0;
    eof_ = (start_sample_ >= end_sample_);
    if (!SeekToTrackSample(0)) {
        Close();
        return false;
    }
    return true;
}

void TtaTrackDecoder::Close() {
    if (file_handle_) {
        CloseHandle(static_cast<HANDLE>(file_handle_));
        file_handle_ = nullptr;
    }
    file_size_ = 0;
    sample_rate_ = 0;
    channels_ = 0;
    src_bps_ = 0;
    output_bps_ = 16;
    frame_len_ = 0;
    total_frames_ = 0;
    total_file_samples_ = 0;
    bitrate_kbps_ = 0;
    frame_sizes_.clear();
    frame_offsets_.clear();
    start_sample_ = 0;
    end_sample_ = 0;
    delivered_samples_ = 0;
    eof_ = false;
    stream_eof_ = false;
    cur_frame_index_ = UINT32_MAX;
    cur_frame_samples_ = 0;
    cur_frame_pos_ = 0;
    cur_frame_pcm_.clear();
    frame_raw_buf_.clear();
}

bool TtaTrackDecoder::DecodeFrame(uint32_t frame_index) {
    if (!file_handle_ || frame_index >= total_frames_) return false;
    if (cur_frame_index_ == frame_index && cur_frame_samples_ > 0) {
        return true;
    }

    const uint32_t fsz = frame_sizes_[frame_index];
    if (fsz < 4 || fsz > 64 * 1024 * 1024) return false;

    LARGE_INTEGER pos = {};
    pos.QuadPart = static_cast<LONGLONG>(frame_offsets_[frame_index]);
    if (!SetFilePointerEx(static_cast<HANDLE>(file_handle_), pos, nullptr, FILE_BEGIN)) {
        return false;
    }

    if (frame_raw_buf_.size() < fsz) {
        frame_raw_buf_.resize(fsz);
    }
    if (!ReadExactBytes(static_cast<HANDLE>(file_handle_), frame_raw_buf_.data(), fsz)) {
        return false;
    }

    // Verify frame CRC32 (last 4 bytes of frame)
    uint32_t payload_len = fsz - 4;
    uint32_t crc_calc = ComputeCrc32(frame_raw_buf_.data(), payload_len);
    uint32_t crc_file = ReadLE32(frame_raw_buf_.data() + payload_len);
    if (crc_calc != crc_file) {
        return false;
    }

    uint32_t nsamp = frame_len_;
    if (frame_index == total_frames_ - 1) {
        uint32_t rem = static_cast<uint32_t>(total_file_samples_ % frame_len_);
        if (rem > 0) nsamp = rem;
    }

    const uint32_t byte_size = src_bps_ / 8;
    const int32_t flt_shift = (byte_size == 1) ? 10 : ((byte_size == 2) ? 9 : 10);
    const int32_t pred_shift = (byte_size == 1) ? 4 : 5;

    TtaChannelState ch_state[8];
    for (uint32_t c = 0; c < channels_; ++c) {
        ch_state[c].flt = TtaFilter{};
        ch_state[c].flt.shift = flt_shift;
        ch_state[c].flt.round = 1 << (flt_shift - 1);
        ch_state[c].rice = TtaRice{};
        ch_state[c].last = 0;
    }

    const size_t out_sample_bytes = output_bps_ / 8;
    const size_t out_frame_bytes = static_cast<size_t>(channels_) * out_sample_bytes;
    if (out_frame_bytes == 0 || static_cast<size_t>(nsamp) > SIZE_MAX / out_frame_bytes) {
        return false;
    }
    cur_frame_index_ = UINT32_MAX;
    cur_frame_samples_ = 0;
    cur_frame_pcm_.resize(static_cast<size_t>(nsamp) * out_frame_bytes);
    uint8_t* out = cur_frame_pcm_.data();

    TtaBitReader br;
    br.Init(frame_raw_buf_.data(), payload_len);

    int32_t sample_buf[8] = {};
    for (uint32_t s = 0; s < nsamp; ++s) {
        for (uint32_t c = 0; c < channels_; ++c) {
            TtaChannelState& st = ch_state[c];
            TtaRice& rc = st.rice;

            uint32_t unary = br.ReadUnary();
            uint32_t depth = 0;
            uint32_t k = rc.k0;
            if (unary > 0) {
                depth = 1;
                k = rc.k1;
                --unary;
            }

            uint32_t value = (k > 0) ? ((unary << k) + br.ReadBits(k)) : unary;
            if (depth == 1) {
                rc.sum1 += value - (rc.sum1 >> 4);
                if (rc.k1 > 0 && rc.sum1 < kShift16[rc.k1]) {
                    --rc.k1;
                } else if (rc.k1 < 18 && rc.sum1 > kShift16[rc.k1 + 1]) {
                    ++rc.k1;
                }
                value += (1u << rc.k0);
            }

            rc.sum0 += value - (rc.sum0 >> 4);
            if (rc.k0 > 0 && rc.sum0 < kShift16[rc.k0]) {
                --rc.k0;
            } else if (rc.k0 < 18 && rc.sum0 > kShift16[rc.k0 + 1]) {
                ++rc.k0;
            }

            int32_t val = (value & 1u)
                              ? static_cast<int32_t>((value + 1u) >> 1)
                              : -static_cast<int32_t>(value >> 1);

            HybridFilterDecode(st.flt, val);

            // Fixed first-order predictor: val += ((last << k) - last) >> k
            int64_t pred = (static_cast<int64_t>(st.last) * ((1LL << pred_shift) - 1LL)) >> pred_shift;
            val = static_cast<int32_t>(static_cast<uint32_t>(val) + static_cast<uint32_t>(static_cast<int32_t>(pred)));
            st.last = val;
            sample_buf[c] = val;
        }

        // Multi-channel decorrelation reversal
        if (channels_ > 1) {
            sample_buf[channels_ - 1] += sample_buf[channels_ - 2] / 2;
            for (int c = static_cast<int>(channels_) - 2; c >= 0; --c) {
                sample_buf[c] = sample_buf[c + 1] - sample_buf[c];
            }
        }

        // Write interleaved little-endian PCM
        for (uint32_t c = 0; c < channels_; ++c) {
            int32_t v = sample_buf[c];
            if (output_bps_ == 16) {
                int16_t s16 = 0;
                if (src_bps_ == 8) {
                    s16 = Clamp16(static_cast<int64_t>(v) * 256LL);
                } else if (src_bps_ == 16) {
                    s16 = Clamp16(v);
                } else {
                    s16 = Clamp16(v >> 8);
                }
                uint16_t u16 = static_cast<uint16_t>(s16);
                out[0] = static_cast<uint8_t>(u16 & 0xFFu);
                out[1] = static_cast<uint8_t>((u16 >> 8) & 0xFFu);
                out += 2;
            } else {
                int32_t s24 = 0;
                if (src_bps_ == 8) {
                    s24 = Clamp24(static_cast<int64_t>(v) * 65536LL);
                } else if (src_bps_ == 16) {
                    s24 = Clamp24(static_cast<int64_t>(v) * 256LL);
                } else {
                    s24 = Clamp24(v);
                }
                uint32_t u24 = static_cast<uint32_t>(s24);
                out[0] = static_cast<uint8_t>(u24 & 0xFFu);
                out[1] = static_cast<uint8_t>((u24 >> 8) & 0xFFu);
                out[2] = static_cast<uint8_t>((u24 >> 16) & 0xFFu);
                out += 3;
            }
        }
    }

    if (br.overflow) {
        return false;
    }

    cur_frame_index_ = frame_index;
    cur_frame_samples_ = nsamp;
    return true;
}

bool TtaTrackDecoder::ContinueToRange(int64_t new_start_sample, int64_t new_end_sample) {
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

bool TtaTrackDecoder::SeekToTrackSample(int64_t rel_sample) {
    if (!file_handle_ || frame_len_ == 0) return false;
    int64_t track_len = end_sample_ - start_sample_;
    if (rel_sample < 0) rel_sample = 0;
    if (rel_sample > track_len) rel_sample = track_len;

    int64_t abs_sample = start_sample_ + rel_sample;
    if (abs_sample >= end_sample_) {
        stream_eof_ = false;
        delivered_samples_ = rel_sample;
        eof_ = true;
        return true;
    }

    uint32_t frame_idx = static_cast<uint32_t>(abs_sample / frame_len_);
    uint32_t in_frame = static_cast<uint32_t>(abs_sample % frame_len_);
    if (!DecodeFrame(frame_idx)) {
        return false;
    }
    stream_eof_ = false;
    delivered_samples_ = rel_sample;
    cur_frame_pos_ = in_frame;
    eof_ = false;
    return true;
}

int TtaTrackDecoder::ReadPcm(uint8_t* dst, size_t max_bytes) {
    if (!file_handle_ || !dst || max_bytes == 0 || eof_) {
        return 0;
    }
    constexpr size_t kMaxReadBytes = 16u * 1024u * 1024u;
    if (max_bytes > kMaxReadBytes) {
        max_bytes = kMaxReadBytes;
    }

    const size_t frame_bytes = static_cast<size_t>(channels_) * (output_bps_ / 8);
    if (frame_bytes == 0) return -1;

    size_t max_samples = max_bytes / frame_bytes;
    if (max_samples == 0) return 0;

    int64_t remaining_track = end_sample_ - (start_sample_ + delivered_samples_);
    if (remaining_track <= 0) {
        eof_ = true;
        return 0;
    }

    size_t want_samples = static_cast<size_t>(std::min<int64_t>(remaining_track, static_cast<int64_t>(max_samples)));
    size_t written_samples = 0;

    while (written_samples < want_samples) {
        if (cur_frame_index_ >= total_frames_ || cur_frame_pos_ >= cur_frame_samples_) {
            int64_t abs_sample = start_sample_ + delivered_samples_;
            if (abs_sample >= end_sample_ || abs_sample >= total_file_samples_) {
                if (abs_sample >= total_file_samples_) stream_eof_ = true;
                eof_ = true;
                break;
            }
            uint32_t next_frame = static_cast<uint32_t>(abs_sample / frame_len_);
            uint32_t next_pos = static_cast<uint32_t>(abs_sample % frame_len_);
            if (!DecodeFrame(next_frame)) {
                stream_eof_ = true;
                eof_ = true;
                return written_samples > 0 ? static_cast<int>(written_samples * frame_bytes) : -1;
            }
            cur_frame_pos_ = next_pos;
        }

        size_t avail = static_cast<size_t>(cur_frame_samples_ - cur_frame_pos_);
        size_t take = std::min(avail, want_samples - written_samples);
        std::memcpy(dst + written_samples * frame_bytes,
                    cur_frame_pcm_.data() + static_cast<size_t>(cur_frame_pos_) * frame_bytes,
                    take * frame_bytes);
        cur_frame_pos_ += static_cast<uint32_t>(take);
        written_samples += take;
        delivered_samples_ += static_cast<int64_t>(take);
    }

    if (start_sample_ + delivered_samples_ >= end_sample_) {
        eof_ = true;
    }
    return static_cast<int>(written_samples * frame_bytes);
}

} // namespace cuesheet
