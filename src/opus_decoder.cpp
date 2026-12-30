#include "opus_decoder.h"
#include "cue_parser.h"
#include "debug_log.h"

#include <windows.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace cuesheet {

namespace {

// Minimal libopus C ABI declarations matching WACUP's libopus.dll (verified on both x86 and x64).
constexpr int kOpusOk = 0;
constexpr int kOpusResetState = 4028;
constexpr int kOpusSampleRate = 48000;
constexpr int kOpusMaxFrameSamples = 5760; // 120 ms @ 48 kHz
constexpr int64_t kOpusPreRollSamples = 3840; // 80 ms @ 48 kHz (RFC 7845 section 4.6)

struct LibOpusApi {
    HMODULE hmod = nullptr;
    void* (__cdecl *decoder_create)(int32_t Fs, int channels, int* error) = nullptr;
    void (__cdecl *decoder_destroy)(void* st) = nullptr;
    int (__cdecl *decoder_ctl)(void* st, int request, ...) = nullptr;
    int (__cdecl *decode)(void* st, const uint8_t* data, int32_t len, int16_t* pcm, int frame_size, int decode_fec) = nullptr;
    void* (__cdecl *ms_decoder_create)(int32_t Fs, int channels, int streams, int coupled_streams,
                                       const uint8_t* mapping, int* error) = nullptr;
    void (__cdecl *ms_decoder_destroy)(void* st) = nullptr;
    int (__cdecl *ms_decoder_ctl)(void* st, int request, ...) = nullptr;
    int (__cdecl *ms_decode_float)(void* st, const uint8_t* data, int32_t len, float* pcm, int frame_size, int decode_fec) = nullptr;
    int (__cdecl *packet_get_nb_samples)(const uint8_t* packet, int32_t len, int32_t Fs) = nullptr;

    bool IsReady() const {
        return decoder_create && decoder_destroy && decoder_ctl && decode && packet_get_nb_samples;
    }
};

std::mutex g_opus_api_mutex;
LibOpusApi g_opus_api;

struct OpusProbeCacheEntry {
    uint64_t mtime = 0;
    uint64_t size = 0;
    bool is_opus = false;
    AudioFormatInfo info;
};

std::mutex g_opus_probe_mutex;
std::unordered_map<std::wstring, OpusProbeCacheEntry> g_opus_probe_cache;

uint16_t ReadLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

int16_t ReadLE16Signed(const uint8_t* p) {
    return static_cast<int16_t>(ReadLE16(p));
}

uint32_t ReadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

int64_t ReadLE64Signed(const uint8_t* p) {
    uint64_t lo = ReadLE32(p);
    uint64_t hi = ReadLE32(p + 4);
    return static_cast<int64_t>(lo | (hi << 32));
}

bool ReadAt(HANDLE h, uint64_t offset, void* buf, DWORD len, DWORD& out_got) {
    out_got = 0;
    LARGE_INTEGER pos = {};
    pos.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, pos, nullptr, FILE_BEGIN)) {
        return false;
    }
    return ReadFile(h, buf, len, &out_got, nullptr) != FALSE;
}

bool ReadExactAt(HANDLE h, uint64_t offset, void* buf, DWORD len) {
    uint8_t* dst = static_cast<uint8_t*>(buf);
    DWORD total = 0;
    while (total < len) {
        DWORD got = 0;
        if (!ReadAt(h, offset + total, dst + total, len - total, got) || got == 0) {
            return false;
        }
        total += got;
    }
    return true;
}

struct OggPageHeaderInfo {
    uint64_t offset = 0;
    uint32_t page_size = 0;
    uint32_t body_size = 0;
    uint8_t header_type = 0;
    uint8_t num_segments = 0;
    int64_t granule_pos = -1;
    uint32_t serial = 0;
    uint32_t seq = 0;
};

// Validates an OggS page header at exact file offset `off`.
// If `require_serial` is true, requires serial == expected_serial.
bool ParseOggPageHeaderAt(HANDLE h, uint64_t file_size, uint64_t off,
                          bool require_serial, uint32_t expected_serial,
                          OggPageHeaderInfo& out_hdr, std::vector<uint8_t>* out_lacing = nullptr) {
    if (off + 27 > file_size) return false;

    uint8_t hdr[27] = {};
    if (!ReadExactAt(h, off, hdr, 27)) return false;
    if (std::memcmp(hdr, "OggS", 4) != 0) return false;
    if (hdr[4] != 0) return false;          // Ogg version must be 0
    if ((hdr[5] & ~0x07u) != 0) return false; // only flags 0x01|0x02|0x04 valid

    uint32_t serial = ReadLE32(hdr + 14);
    if (require_serial && serial != expected_serial) return false;

    uint8_t nseg = hdr[26];
    if (off + 27ULL + nseg > file_size) return false;

    uint8_t lacing[255] = {};
    if (nseg > 0 && !ReadExactAt(h, off + 27ULL, lacing, nseg)) {
        return false;
    }

    uint32_t body_size = 0;
    for (uint8_t i = 0; i < nseg; ++i) {
        body_size += lacing[i];
    }

    uint32_t page_size = 27u + static_cast<uint32_t>(nseg) + body_size;
    if (off + page_size > file_size) return false;

    // Confirm next page starts with "OggS" unless this page ends at EOF
    if (off + page_size < file_size) {
        if (off + page_size + 4 > file_size) return false;
        uint8_t next_magic[4] = {};
        if (!ReadExactAt(h, off + page_size, next_magic, 4) || std::memcmp(next_magic, "OggS", 4) != 0) {
            return false;
        }
    }

    out_hdr.offset = off;
    out_hdr.page_size = page_size;
    out_hdr.body_size = body_size;
    out_hdr.header_type = hdr[5];
    out_hdr.num_segments = nseg;
    out_hdr.granule_pos = ReadLE64Signed(hdr + 6);
    out_hdr.serial = serial;
    out_hdr.seq = ReadLE32(hdr + 18);
    if (out_lacing) {
        out_lacing->assign(lacing, lacing + nseg);
    }
    return true;
}

// Finds the first valid OggS page at or after `start_off` (up to `end_off`) matching `serial`.
bool FindNextPageInRange(HANDLE h, uint64_t file_size, uint64_t start_off, uint64_t end_off,
                         uint32_t serial, OggPageHeaderInfo& out_hdr) {
    if (start_off >= file_size) return false;
    if (end_off > file_size) end_off = file_size;
    if (start_off >= end_off) return false;

    // Fast path: check directly at start_off first
    if (ParseOggPageHeaderAt(h, file_size, start_off, true, serial, out_hdr)) {
        return true;
    }

    constexpr size_t kChunk = 65536;
    std::vector<uint8_t> buf(kChunk + 4);
    uint64_t pos = start_off;

    while (pos < end_off) {
        DWORD to_read = static_cast<DWORD>(std::min<uint64_t>(kChunk, end_off - pos));
        if (to_read < 4) break;
        DWORD got = 0;
        if (!ReadAt(h, pos, buf.data(), to_read, got) || got < 4) break;

        for (DWORD i = 0; i + 4 <= got; ++i) {
            if (buf[i] == 'O' && buf[i + 1] == 'g' && buf[i + 2] == 'g' && buf[i + 3] == 'S') {
                uint64_t cand = pos + i;
                if (ParseOggPageHeaderAt(h, file_size, cand, true, serial, out_hdr)) {
                    return true;
                }
            }
        }
        if (got < to_read) break;
        pos += (got > 3) ? (got - 3) : got;
    }
    return false;
}

// Finds the LAST valid OggS page with granule_pos >= 0 for `serial` by scanning backward from EOF.
bool FindLastGranulePage(HANDLE h, uint64_t file_size, uint64_t data_start,
                         uint32_t serial, OggPageHeaderInfo& out_hdr) {
    uint64_t window = 65536;
    for (int pass = 0; pass < 6; ++pass) {
        uint64_t scan_start = (file_size > window) ? (file_size - window) : data_start;
        if (scan_start < data_start) scan_start = data_start;

        uint64_t scan_len = file_size - scan_start;
        if (scan_len < 27) return false;
        std::vector<uint8_t> buf(static_cast<size_t>(scan_len));
        if (!ReadExactAt(h, scan_start, buf.data(), static_cast<DWORD>(scan_len))) {
            return false;
        }

        for (int64_t i = static_cast<int64_t>(scan_len) - 27; i >= 0; --i) {
            if (buf[static_cast<size_t>(i)] == 'O' &&
                buf[static_cast<size_t>(i + 1)] == 'g' &&
                buf[static_cast<size_t>(i + 2)] == 'g' &&
                buf[static_cast<size_t>(i + 3)] == 'S') {
                OggPageHeaderInfo cand;
                if (ParseOggPageHeaderAt(h, file_size, scan_start + static_cast<uint64_t>(i), true, serial, cand) &&
                    cand.granule_pos >= 0) {
                    out_hdr = cand;
                    return true;
                }
            }
        }
        if (scan_start <= data_start) break;
        window *= 4;
    }
    return false;
}

struct OpusStreamHeader {
    uint32_t serial = 0;
    uint32_t channels = 0;
    uint16_t pre_skip = 0;
    int16_t output_gain_q8 = 0;
    uint8_t mapping_family = 0;
    uint8_t stream_count = 1;
    uint8_t coupled_count = 0;
    std::vector<uint8_t> mapping;
    uint64_t data_start_offset = 0;
    uint64_t last_page_offset = 0;
    int64_t end_granule = 0;
};

// Parses OpusHead (BOS page), skips OpusTags (potentially spanning multiple pages), and locates last page granule.
bool ParseOpusStreamHeaders(HANDLE h, uint64_t file_size, OpusStreamHeader& out_hdr) {
    out_hdr = OpusStreamHeader{};
    OggPageHeaderInfo p0;
    std::vector<uint8_t> lacing0;
    if (!ParseOggPageHeaderAt(h, file_size, 0, false, 0, p0, &lacing0)) {
        return false;
    }
    if ((p0.header_type & 0x02) == 0 || p0.body_size < 19) {
        return false;
    }

    std::vector<uint8_t> body0(p0.body_size);
    if (!ReadExactAt(h, p0.offset + 27ULL + p0.num_segments, body0.data(), p0.body_size)) {
        return false;
    }
    if (std::memcmp(body0.data(), "OpusHead", 8) != 0) {
        return false;
    }
    if ((body0[8] & 0xF0u) != 0) {
        return false; // incompatible major version
    }

    uint8_t channels = body0[9];
    if (channels == 0) return false;

    out_hdr.serial = p0.serial;
    out_hdr.channels = channels;
    out_hdr.pre_skip = ReadLE16(body0.data() + 10);
    out_hdr.output_gain_q8 = ReadLE16Signed(body0.data() + 16);
    out_hdr.mapping_family = body0[18];

    if (out_hdr.mapping_family == 0) {
        if (channels > 2) return false;
        out_hdr.stream_count = 1;
        out_hdr.coupled_count = (channels == 2) ? 1 : 0;
        out_hdr.mapping.assign(channels, 0);
        for (uint8_t i = 0; i < channels; ++i) out_hdr.mapping[i] = i;
    } else {
        if (p0.body_size < 21u + channels) return false;
        out_hdr.stream_count = body0[19];
        out_hdr.coupled_count = body0[20];
        if (out_hdr.stream_count == 0 || out_hdr.coupled_count > out_hdr.stream_count) return false;
        out_hdr.mapping.assign(body0.begin() + 21, body0.begin() + 21 + channels);
    }

    // Advance past OpusTags header packet (can span multiple Ogg pages if large album art is embedded).
    uint64_t off = p0.offset + p0.page_size;
    bool tags_started = false;
    bool tags_finished = false;
    for (int page_guard = 0; page_guard < 4096 && off < file_size; ++page_guard) {
        OggPageHeaderInfo ph;
        std::vector<uint8_t> lacing;
        if (!ParseOggPageHeaderAt(h, file_size, off, true, out_hdr.serial, ph, &lacing)) {
            return false;
        }
        if (!tags_started) {
            if (ph.body_size >= 8) {
                uint8_t magic[8] = {};
                if (ReadExactAt(h, ph.offset + 27ULL + ph.num_segments, magic, 8) &&
                    std::memcmp(magic, "OpusTags", 8) == 0) {
                    tags_started = true;
                }
            }
        }
        off = ph.offset + ph.page_size;
        // A packet finishes on this page if any lacing value < 255
        bool finishes_packet = false;
        for (uint8_t l : lacing) {
            if (l < 255) {
                finishes_packet = true;
                break;
            }
        }
        if (tags_started && finishes_packet) {
            tags_finished = true;
            break;
        }
    }
    if (!tags_finished || off >= file_size) {
        return false;
    }
    out_hdr.data_start_offset = off;

    OggPageHeaderInfo last_pg;
    if (!FindLastGranulePage(h, file_size, out_hdr.data_start_offset, out_hdr.serial, last_pg)) {
        return false;
    }
    out_hdr.last_page_offset = last_pg.offset;
    out_hdr.end_granule = last_pg.granule_pos;
    return true;
}

int16_t FloatToPcm16(float v) {
    if (!std::isfinite(v)) return 0;
    if (v > 1.0f) v = 1.0f;
    else if (v < -1.0f) v = -1.0f;
    int32_t s = static_cast<int32_t>(std::lrint(v * 32767.0f));
    if (s > 32767) s = 32767;
    if (s < -32768) s = -32768;
    return static_cast<int16_t>(s);
}

} // namespace

bool IsOpusExtension(const std::wstring& ext_lower) {
    return ext_lower == L"opus";
}

bool EnsureLibOpusLoaded(const std::wstring& search_dir) {
    std::lock_guard<std::mutex> lock(g_opus_api_mutex);
    if (g_opus_api.IsReady()) {
        return true;
    }

    bool loaded_by_us = false;
    HMODULE h = GetModuleHandleW(L"libopus.dll");
    if (!h) {
        h = LoadLibraryW(L"libopus.dll");
        if (h) loaded_by_us = true;
    }
    if (!h && !search_dir.empty()) {
        std::wstring full = search_dir;
        if (!full.empty() && full.back() != L'\\' && full.back() != L'/') full += L'\\';
        full += L"libopus.dll";
        h = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (h) loaded_by_us = true;
    }
    if (!h) {
        wchar_t exe_path[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0) {
            std::wstring dir = GetDirectoryOfPath(exe_path);
            std::wstring full = dir + L"\\libopus.dll";
            h = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (h) loaded_by_us = true;
        }
    }
    if (!h) {
        HMODULE self_mod = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&EnsureLibOpusLoaded), &self_mod)) {
            wchar_t dll_path[MAX_PATH] = {};
            if (GetModuleFileNameW(self_mod, dll_path, MAX_PATH) > 0) {
                std::wstring parent = GetDirectoryOfPath(GetDirectoryOfPath(dll_path));
                std::wstring full = parent + L"\\libopus.dll";
                h = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
                if (h) loaded_by_us = true;
            }
        }
    }
    if (!h) {
        DebugLog(L"EnsureLibOpusLoaded: failed to load libopus.dll");
        return false;
    }

    LibOpusApi api;
    api.hmod = h;
    api.decoder_create = reinterpret_cast<decltype(api.decoder_create)>(
        GetProcAddress(h, "opus_decoder_create"));
    api.decoder_destroy = reinterpret_cast<decltype(api.decoder_destroy)>(
        GetProcAddress(h, "opus_decoder_destroy"));
    api.decoder_ctl = reinterpret_cast<decltype(api.decoder_ctl)>(
        GetProcAddress(h, "opus_decoder_ctl"));
    api.decode = reinterpret_cast<decltype(api.decode)>(
        GetProcAddress(h, "opus_decode"));
    api.ms_decoder_create = reinterpret_cast<decltype(api.ms_decoder_create)>(
        GetProcAddress(h, "opus_multistream_decoder_create"));
    api.ms_decoder_destroy = reinterpret_cast<decltype(api.ms_decoder_destroy)>(
        GetProcAddress(h, "opus_multistream_decoder_destroy"));
    api.ms_decoder_ctl = reinterpret_cast<decltype(api.ms_decoder_ctl)>(
        GetProcAddress(h, "opus_multistream_decoder_ctl"));
    api.ms_decode_float = reinterpret_cast<decltype(api.ms_decode_float)>(
        GetProcAddress(h, "opus_multistream_decode_float"));
    api.packet_get_nb_samples = reinterpret_cast<decltype(api.packet_get_nb_samples)>(
        GetProcAddress(h, "opus_packet_get_nb_samples"));

    bool ok = api.IsReady();
    if (!ok) {
        if (loaded_by_us) {
            FreeLibrary(h);
        }
        DebugLog(L"EnsureLibOpusLoaded: ready=0 hmod=0x%p", h);
        return false;
    }

    g_opus_api = api;
    DebugLog(L"EnsureLibOpusLoaded: ready=1 hmod=0x%p", h);
    return true;
}

bool ProbeOpusFile(const std::wstring& path, AudioFormatInfo& out_info) {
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
        std::lock_guard<std::mutex> lock(g_opus_probe_mutex);
        auto it = g_opus_probe_cache.find(key);
        if (it != g_opus_probe_cache.end() && it->second.mtime == mtime && it->second.size == fsize) {
            if (!it->second.is_opus) return false;
            out_info = it->second.info;
            return true;
        }
    }

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    OpusStreamHeader hdr;
    bool ok = ParseOpusStreamHeaders(h, fsize, hdr);
    CloseHandle(h);

    if (!ok) {
        std::lock_guard<std::mutex> lock(g_opus_probe_mutex);
        if (g_opus_probe_cache.size() > 128) g_opus_probe_cache.clear();
        g_opus_probe_cache[key] = OpusProbeCacheEntry{mtime, fsize, false, AudioFormatInfo{}};
        return false;
    }

    AudioFormatInfo info;
    info.file_size = fsize;
    info.sample_rate = kOpusSampleRate;
    info.channels = hdr.channels;
    info.bits_per_sample = 16;
    info.total_samples = std::max<int64_t>(0, hdr.end_granule - static_cast<int64_t>(hdr.pre_skip));
    info.duration_ms = SamplesToMs(info.total_samples, kOpusSampleRate);
    info.codec_name = L"OPUS";
    if (info.duration_ms > 0) {
        info.bitrate_kbps = static_cast<int>((fsize * 8ULL) / static_cast<uint64_t>(info.duration_ms));
    }

    {
        std::lock_guard<std::mutex> lock(g_opus_probe_mutex);
        if (g_opus_probe_cache.size() > 128) g_opus_probe_cache.clear();
        g_opus_probe_cache[key] = OpusProbeCacheEntry{mtime, fsize, true, info};
    }

    out_info = info;
    return true;
}

OpusTrackDecoder::OpusTrackDecoder() = default;

OpusTrackDecoder::~OpusTrackDecoder() {
    Close();
}

void OpusTrackDecoder::ClearFifo() {
    pcm_fifo_.clear();
    pcm_fifo_pos_ = 0;
}

bool OpusTrackDecoder::ResetOpusState() {
    if (!decoder_) return false;
    if (is_multistream_) {
        return g_opus_api.ms_decoder_ctl && (g_opus_api.ms_decoder_ctl(decoder_, kOpusResetState) == kOpusOk);
    }
    return g_opus_api.decoder_ctl && (g_opus_api.decoder_ctl(decoder_, kOpusResetState) == kOpusOk);
}

bool OpusTrackDecoder::Open(const std::wstring& path, int64_t start_sample, int64_t end_sample) {
    Close();

    if (!EnsureLibOpusLoaded()) {
        return false;
    }

    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }
    file_size_ = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    OpusStreamHeader hdr;
    if (!ParseOpusStreamHeaders(h, file_size_, hdr)) {
        CloseHandle(h);
        return false;
    }

    int err = 0;
    void* dec = nullptr;
    bool use_ms = (hdr.mapping_family != 0 || hdr.channels > 2);
    if (use_ms) {
        if (!g_opus_api.ms_decoder_create || !g_opus_api.ms_decode_float || !g_opus_api.ms_decoder_destroy) {
            CloseHandle(h);
            return false;
        }
        dec = g_opus_api.ms_decoder_create(kOpusSampleRate, static_cast<int>(hdr.channels),
                                           hdr.stream_count, hdr.coupled_count, hdr.mapping.data(), &err);
    } else {
        dec = g_opus_api.decoder_create(kOpusSampleRate, static_cast<int>(hdr.channels), &err);
    }

    if (!dec || err != kOpusOk) {
        if (dec) {
            if (use_ms) g_opus_api.ms_decoder_destroy(dec);
            else g_opus_api.decoder_destroy(dec);
        }
        CloseHandle(h);
        return false;
    }

    file_handle_ = h;
    decoder_ = dec;
    is_multistream_ = use_ms;
    stream_serial_ = hdr.serial;
    data_start_offset_ = hdr.data_start_offset;
    last_page_offset_ = hdr.last_page_offset;
    channels_ = hdr.channels;
    pre_skip_ = hdr.pre_skip;
    output_gain_q8_ = hdr.output_gain_q8;
    gain_scale_ = (output_gain_q8_ != 0)
                      ? static_cast<float>(std::pow(10.0, static_cast<double>(output_gain_q8_) / (20.0 * 256.0)))
                      : 1.0f;
    end_granule_ = hdr.end_granule;
    total_file_samples_ = std::max<int64_t>(0, end_granule_ - static_cast<int64_t>(pre_skip_));

    int64_t dur_ms = SamplesToMs(total_file_samples_, kOpusSampleRate);
    bitrate_kbps_ = (dur_ms > 0) ? static_cast<int>((file_size_ * 8ULL) / static_cast<uint64_t>(dur_ms)) : 0;

    start_sample_ = std::max<int64_t>(0, start_sample);
    if (start_sample_ > total_file_samples_) start_sample_ = total_file_samples_;

    if (end_sample >= 0) {
        end_sample_ = std::min<int64_t>(end_sample, total_file_samples_);
        if (end_sample_ < start_sample_) end_sample_ = start_sample_;
    } else {
        end_sample_ = total_file_samples_;
    }

    clip_max_granule_ = static_cast<int64_t>(pre_skip_) + end_sample_;
    delivered_samples_ = 0;
    stream_eof_ = false;
    eof_ = (start_sample_ >= end_sample_);

    if (!eof_) {
        if (!SeekToTrackSample(0)) {
            Close();
            return false;
        }
    }

    return true;
}

void OpusTrackDecoder::Close() {
    if (decoder_) {
        if (is_multistream_ && g_opus_api.ms_decoder_destroy) {
            g_opus_api.ms_decoder_destroy(decoder_);
        } else if (!is_multistream_ && g_opus_api.decoder_destroy) {
            g_opus_api.decoder_destroy(decoder_);
        }
        decoder_ = nullptr;
    }
    if (file_handle_) {
        CloseHandle(static_cast<HANDLE>(file_handle_));
        file_handle_ = nullptr;
    }

    is_multistream_ = false;
    file_size_ = 0;
    stream_serial_ = 0;
    data_start_offset_ = 0;
    last_page_offset_ = 0;
    channels_ = 0;
    pre_skip_ = 0;
    output_gain_q8_ = 0;
    gain_scale_ = 1.0f;
    end_granule_ = 0;
    total_file_samples_ = 0;
    bitrate_kbps_ = 0;
    start_sample_ = 0;
    end_sample_ = 0;
    clip_min_granule_ = 0;
    clip_max_granule_ = 0;
    cur_granule_ = -1;
    delivered_samples_ = 0;
    read_offset_ = 0;
    discard_leading_continuation_ = false;
    eof_ = false;
    stream_eof_ = false;
    pending_packet_.clear();
    ClearFifo();
}

bool OpusTrackDecoder::ContinueToRange(int64_t new_start_sample, int64_t new_end_sample) {
    if (!decoder_ || !file_handle_ || end_sample_ <= 0 || delivered_samples_ <= 0) {
        return false;
    }
    if ((start_sample_ + delivered_samples_) != end_sample_ || new_start_sample != end_sample_) {
        return false;
    }
    if (stream_eof_ && pcm_fifo_pos_ >= pcm_fifo_.size()) {
        return false;
    }

    int64_t clamped_end = 0;
    if (new_end_sample >= 0) {
        clamped_end = std::max(new_start_sample, std::min(new_end_sample, total_file_samples_));
    } else {
        clamped_end = total_file_samples_;
    }

    start_sample_ = new_start_sample;
    end_sample_ = clamped_end;
    clip_max_granule_ = static_cast<int64_t>(pre_skip_) + end_sample_;
    delivered_samples_ = 0;
    eof_ = (start_sample_ >= end_sample_);
    return true;
}

bool OpusTrackDecoder::SeekToTrackSample(int64_t rel_sample) {
    if (!decoder_ || !file_handle_) return false;

    if (rel_sample < 0) rel_sample = 0;
    int64_t track_len = TrackSamples();
    if (rel_sample > track_len) rel_sample = track_len;

    int64_t target_abs = start_sample_ + rel_sample;
    int64_t target_granule = static_cast<int64_t>(pre_skip_) + target_abs;

    ClearFifo();
    pending_packet_.clear();
    stream_eof_ = false;

    if (target_granule >= clip_max_granule_) {
        delivered_samples_ = end_sample_ - start_sample_;
        eof_ = true;
        return true;
    }

    ResetOpusState();
    clip_min_granule_ = target_granule;
    delivered_samples_ = rel_sample;
    eof_ = false;

    // RFC 7845 section 4.6: seek at least 80 ms (3840 samples) before target_granule for decoder convergence.
    int64_t preroll_granule = std::max<int64_t>(0, target_granule - kOpusPreRollSamples);
    if (preroll_granule <= 0) {
        read_offset_ = data_start_offset_;
        cur_granule_ = 0;
        discard_leading_continuation_ = false;
        return true;
    }

    // Binary search for the last OggS page whose granule_pos < preroll_granule.
    HANDLE h = static_cast<HANDLE>(file_handle_);
    uint64_t lo = data_start_offset_;
    uint64_t hi = last_page_offset_;
    uint64_t best_next_offset = data_start_offset_;
    int64_t best_prev_granule = 0;

    for (int iter = 0; iter < 64 && lo <= hi; ++iter) {
        uint64_t mid = lo + (hi - lo) / 2;
        OggPageHeaderInfo pg;
        if (!FindNextPageInRange(h, file_size_, mid, hi + 27, stream_serial_, pg)) {
            if (mid <= lo) break;
            hi = mid - 1;
            continue;
        }

        // Advance past pages with granule_pos == -1 (continuation-only pages) to find a real granule
        OggPageHeaderInfo gpg = pg;
        while (gpg.granule_pos < 0 && gpg.offset + gpg.page_size < file_size_) {
            OggPageHeaderInfo nxt;
            if (!ParseOggPageHeaderAt(h, file_size_, gpg.offset + gpg.page_size, true, stream_serial_, nxt)) {
                break;
            }
            gpg = nxt;
        }

        if (gpg.granule_pos >= 0 && gpg.granule_pos < preroll_granule) {
            best_next_offset = gpg.offset + gpg.page_size;
            best_prev_granule = gpg.granule_pos;
            uint64_t next_lo = std::max<uint64_t>(mid + 1, best_next_offset);
            if (next_lo > hi) break;
            lo = next_lo;
        } else {
            // First page at or after mid already has granule >= preroll_granule,
            // so the target page must start strictly before mid.
            if (mid <= lo) break;
            hi = mid - 1;
        }
    }

    read_offset_ = best_next_offset;
    cur_granule_ = best_prev_granule;
    discard_leading_continuation_ = (read_offset_ > data_start_offset_);
    return true;
}

bool OpusTrackDecoder::ReadNextStreamPage(OggPage& out_page) {
    HANDLE h = static_cast<HANDLE>(file_handle_);
    while (read_offset_ < file_size_) {
        OggPageHeaderInfo ph;
        std::vector<uint8_t> lacing;
        if (!ParseOggPageHeaderAt(h, file_size_, read_offset_, false, 0, ph, &lacing)) {
            // Resync forward if needed
            if (!FindNextPageInRange(h, file_size_, read_offset_ + 1, file_size_, stream_serial_, ph)) {
                return false;
            }
            if (!ParseOggPageHeaderAt(h, file_size_, ph.offset, true, stream_serial_, ph, &lacing)) {
                return false;
            }
        }
        read_offset_ = ph.offset + ph.page_size;
        if (ph.serial != stream_serial_) {
            continue;
        }
        out_page.file_offset = ph.offset;
        out_page.page_size = ph.page_size;
        out_page.header_type = ph.header_type;
        out_page.granule_pos = ph.granule_pos;
        out_page.serial = ph.serial;
        out_page.seq = ph.seq;
        out_page.lacing = std::move(lacing);
        out_page.body.resize(ph.body_size);
        if (ph.body_size > 0 && !ReadExactAt(h, ph.offset + 27ULL + ph.num_segments, out_page.body.data(), ph.body_size)) {
            return false;
        }
        return true;
    }
    return false;
}

void OpusTrackDecoder::EmitDecodedPacket(const int16_t* pcm, int nsamp,
                                         int64_t pkt_start_granule, int64_t page_end_granule) {
    if (nsamp <= 0) return;

    int64_t pkt_end_granule = pkt_start_granule + nsamp;
    int64_t eff_end = pkt_end_granule;
    if (page_end_granule >= 0 && eff_end > page_end_granule) {
        eff_end = page_end_granule;
    }

    int64_t emit_start = std::max<int64_t>(pkt_start_granule, clip_min_granule_);
    if (emit_start >= eff_end) {
        return;
    }

    const int64_t skip = emit_start - pkt_start_granule;
    const int64_t count = eff_end - emit_start;
    const size_t ch = channels_;
    const size_t nbytes = static_cast<size_t>(count) * ch * 2;
    const size_t old_size = pcm_fifo_.size();
    pcm_fifo_.resize(old_size + nbytes);

    if (output_gain_q8_ == 0) {
        std::memcpy(pcm_fifo_.data() + old_size,
                    pcm + static_cast<size_t>(skip) * ch, nbytes);
    } else {
        int16_t* dst = reinterpret_cast<int16_t*>(pcm_fifo_.data() + old_size);
        const int16_t* src = pcm + static_cast<size_t>(skip) * ch;
        const size_t total_vals = static_cast<size_t>(count) * ch;
        for (size_t i = 0; i < total_vals; ++i) {
            float v = static_cast<float>(src[i]) * gain_scale_;
            if (v > 32767.0f) v = 32767.0f;
            else if (v < -32768.0f) v = -32768.0f;
            dst[i] = static_cast<int16_t>(std::lrint(v));
        }
    }

    // Keep trailing samples past clip_max_granule_ in pcm_fifo_ for zero-reset gapless continuation.
    clip_min_granule_ = eff_end;
}

bool OpusTrackDecoder::DecodeNextPage() {
    OggPage page;
    if (!ReadNextStreamPage(page)) {
        stream_eof_ = true;
        return false;
    }

    std::vector<std::vector<uint8_t>> finished_packets;
    size_t body_pos = 0;
    bool skipping_cont = discard_leading_continuation_ && ((page.header_type & 0x01) != 0);

    for (uint8_t seg_len : page.lacing) {
        if (body_pos + seg_len > page.body.size()) {
            break;
        }
        if (!skipping_cont) {
            pending_packet_.insert(pending_packet_.end(),
                                   page.body.begin() + static_cast<ptrdiff_t>(body_pos),
                                   page.body.begin() + static_cast<ptrdiff_t>(body_pos + seg_len));
        }
        body_pos += seg_len;

        if (seg_len < 255) {
            if (skipping_cont) {
                skipping_cont = false;
                pending_packet_.clear();
            } else if (!pending_packet_.empty()) {
                finished_packets.push_back(std::move(pending_packet_));
                pending_packet_.clear();
            }
        }
    }
    discard_leading_continuation_ = skipping_cont;

    if (finished_packets.empty()) {
        return true;
    }

    // Compute exact starting granule for this page's finished packets.
    int64_t total_pkt_samples = 0;
    for (const auto& pkt : finished_packets) {
        int nb = g_opus_api.packet_get_nb_samples(pkt.data(), static_cast<int32_t>(pkt.size()), kOpusSampleRate);
        if (nb > 0) total_pkt_samples += nb;
    }

    bool is_eos = (page.header_type & 0x04) != 0;
    int64_t pkt_granule = cur_granule_;
    if (page.granule_pos >= 0 && !is_eos) {
        // Non-EOS pages have exact granule == start_granule + total_pkt_samples;
        // always anchor to page.granule_pos - total_pkt_samples so there is zero drift after any seek!
        pkt_granule = page.granule_pos - total_pkt_samples;
    } else if (pkt_granule < 0) {
        pkt_granule = (page.granule_pos >= 0) ? std::max<int64_t>(0, page.granule_pos - total_pkt_samples) : 0;
    }

    const int64_t page_cutoff = (is_eos && page.granule_pos >= 0) ? page.granule_pos : -1;

    std::vector<int16_t> dec_i16(static_cast<size_t>(kOpusMaxFrameSamples) * channels_);
    std::vector<float> dec_f32;
    if (is_multistream_) {
        dec_f32.resize(static_cast<size_t>(kOpusMaxFrameSamples) * channels_);
    }

    for (const auto& pkt : finished_packets) {
        int nsamp = 0;
        if (is_multistream_) {
            nsamp = g_opus_api.ms_decode_float(decoder_, pkt.data(), static_cast<int32_t>(pkt.size()),
                                               dec_f32.data(), kOpusMaxFrameSamples, 0);
            if (nsamp > 0) {
                const size_t nvals = static_cast<size_t>(nsamp) * channels_;
                for (size_t i = 0; i < nvals; ++i) {
                    dec_i16[i] = FloatToPcm16(dec_f32[i]);
                }
            }
        } else {
            nsamp = g_opus_api.decode(decoder_, pkt.data(), static_cast<int32_t>(pkt.size()),
                                      dec_i16.data(), kOpusMaxFrameSamples, 0);
        }

        if (nsamp > 0) {
            EmitDecodedPacket(dec_i16.data(), nsamp, pkt_granule, page_cutoff);
            pkt_granule += nsamp;
        }
    }

    if (page.granule_pos >= 0) {
        cur_granule_ = page.granule_pos;
    } else {
        cur_granule_ = pkt_granule;
    }
    if (is_eos) {
        stream_eof_ = true;
    }
    return true;
}

int OpusTrackDecoder::ReadPcm(uint8_t* dst, size_t max_bytes) {
    if (!decoder_ || !dst || max_bytes == 0 || eof_) {
        return 0;
    }

    constexpr size_t kMaxReadBytes = 16u * 1024u * 1024u;
    if (max_bytes > kMaxReadBytes) {
        max_bytes = kMaxReadBytes;
    }

    const size_t frame_bytes = static_cast<size_t>(channels_) * 2;
    if (frame_bytes == 0) return -1;

    int64_t remaining_samples = end_sample_ - (start_sample_ + delivered_samples_);
    if (remaining_samples <= 0) {
        eof_ = true;
        return 0;
    }

    size_t want_frames = max_bytes / frame_bytes;
    if (static_cast<int64_t>(want_frames) > remaining_samples) {
        want_frames = static_cast<size_t>(remaining_samples);
    }
    size_t want_bytes = want_frames * frame_bytes;
    if (want_bytes == 0) {
        return 0;
    }

    while (pcm_fifo_pos_ >= pcm_fifo_.size()) {
        ClearFifo();
        if (stream_eof_) {
            eof_ = true;
            return 0;
        }
        if (!DecodeNextPage()) {
            break;
        }
    }

    size_t avail = pcm_fifo_.size() - pcm_fifo_pos_;
    if (avail == 0) {
        if (stream_eof_) {
            eof_ = true;
        }
        return 0;
    }

    size_t to_copy = std::min(avail, want_bytes);
    to_copy = (to_copy / frame_bytes) * frame_bytes;
    if (to_copy == 0) {
        return 0;
    }

    std::memcpy(dst, pcm_fifo_.data() + pcm_fifo_pos_, to_copy);
    pcm_fifo_pos_ += to_copy;
    if (pcm_fifo_pos_ >= pcm_fifo_.size()) {
        ClearFifo();
    }

    delivered_samples_ += static_cast<int64_t>(to_copy / frame_bytes);
    if (start_sample_ + delivered_samples_ >= end_sample_) {
        eof_ = true;
    }
    return static_cast<int>(to_copy);
}

} // namespace cuesheet
