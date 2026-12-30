#include "tak_decoder.h"
#include "cue_parser.h"
#include "debug_log.h"

#include <windows.h>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace cuesheet {

namespace {

// Official TAK SDK 2.3.3 packed C ABI structures (from tak_deco_lib.h / tak_deco_lib.pas).
#pragma pack(push, 1)

constexpr int32_t kTakFalse = 0;
constexpr int32_t kTakTrue = 1;
constexpr int32_t kTakResOk = 0;
constexpr int32_t kTakCpuAny = 0x03FF;
constexpr int32_t kTakSsdOptBufferInput = 0x00000002;
constexpr int32_t kTakAudioDataTypePcm = 0;

struct TtakAudioFormat {
    int32_t DataType;
    int32_t SampleRate;
    int32_t SampleBits;
    int32_t ChannelNum;
    int32_t BlockSize;
};

struct Ttak_str_EncoderInfo {
    int32_t Codec;
    int32_t Profile;
};

struct Ttak_str_SizeInfo {
    int32_t FrameSize;
    int32_t FrameSizeInSamples;
    int64_t SampleNum;
};

struct Ttak_str_StreamInfo {
    Ttak_str_EncoderInfo Encoder;
    Ttak_str_SizeInfo Sizes;
    TtakAudioFormat Audio;
};

struct TtakSSDOptions {
    int32_t Cpu;
    int32_t Flags;
};

struct TtakStreamIoInterface {
    int32_t (__cdecl *CanRead)(void* user);
    int32_t (__cdecl *CanWrite)(void* user);
    int32_t (__cdecl *CanSeek)(void* user);
    int32_t (__cdecl *Read)(void* user, void* buf, int32_t num, int32_t* read_num);
    int32_t (__cdecl *Write)(void* user, const void* buf, int32_t num);
    int32_t (__cdecl *Flush)(void* user);
    int32_t (__cdecl *Truncate)(void* user);
    int32_t (__cdecl *Seek)(void* user, int64_t pos);
    int32_t (__cdecl *GetLength)(void* user, int64_t* length);
};

#pragma pack(pop)

static_assert(sizeof(Ttak_str_StreamInfo) == 44, "Ttak_str_StreamInfo packed size mismatch");
static_assert(sizeof(TtakSSDOptions) == 8, "TtakSSDOptions packed size mismatch");

struct TakApi {
    HMODULE dll = nullptr;
    bool loaded = false;

    void* (__cdecl *ssd_create_from_stream)(const TtakStreamIoInterface* io, void* user,
                                            const TtakSSDOptions* opts, void* dmg_cb, void* cb_user) = nullptr;
    void (__cdecl *ssd_destroy)(void* dec) = nullptr;
    int32_t (__cdecl *ssd_valid)(void* dec) = nullptr;
    int32_t (__cdecl *ssd_get_stream_info)(void* dec, Ttak_str_StreamInfo* info) = nullptr;
    int32_t (__cdecl *ssd_seek)(void* dec, int64_t sample_pos) = nullptr;
    int32_t (__cdecl *ssd_read_audio)(void* dec, void* samples, int32_t sample_num, int32_t* read_num) = nullptr;
};

std::mutex g_tak_mutex;
TakApi g_tak;

struct TakProbeCacheEntry {
    uint64_t mtime = 0;
    uint64_t size = 0;
    AudioFormatInfo info;
};

std::mutex g_tak_probe_mutex;
std::unordered_map<std::wstring, TakProbeCacheEntry> g_tak_probe_cache;

HMODULE TryLoadTakDll(const std::wstring& search_dir, bool& loaded_by_us) {
    loaded_by_us = false;
    if (HMODULE h = GetModuleHandleW(L"tak_deco_lib.dll")) {
        return h;
    }

    auto try_path = [&](const std::wstring& dir) -> HMODULE {
        if (dir.empty()) return nullptr;
        std::wstring p = dir;
        if (p.back() != L'\\' && p.back() != L'/') p.push_back(L'\\');
        p += L"tak_deco_lib.dll";
        if (FileExistsW(p)) {
            if (HMODULE h = LoadLibraryW(p.c_str())) {
                loaded_by_us = true;
                DebugLog(L"Loaded tak_deco_lib.dll from %ls", p.c_str());
                return h;
            }
        }
        return nullptr;
    };

    if (HMODULE h = try_path(search_dir)) {
        return h;
    }

    // Check directory containing our plugin DLL (Plugins\tak_deco_lib.dll) and its parent (WACUP\tak_deco_lib.dll)
    HMODULE self_mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&TryLoadTakDll), &self_mod) &&
        self_mod) {
        wchar_t mod_path[MAX_PATH] = {};
        if (GetModuleFileNameW(self_mod, mod_path, MAX_PATH) > 0) {
            std::wstring mod_dir = GetDirectoryOfPath(mod_path);
            if (HMODULE h = try_path(mod_dir)) {
                return h;
            }
            std::wstring parent_dir = GetDirectoryOfPath(mod_dir);
            if (HMODULE h = try_path(parent_dir)) {
                return h;
            }
        }
    }

    // Check executable directory (wacup.exe folder) and its Plugins subfolder
    wchar_t exe_path[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0) {
        std::wstring exe_dir = GetDirectoryOfPath(exe_path);
        if (HMODULE h = try_path(exe_dir)) {
            return h;
        }
        if (HMODULE h = try_path(exe_dir + L"\\Plugins")) {
            return h;
        }
    }

    // Standard DLL search path fallback
    if (HMODULE h = LoadLibraryW(L"tak_deco_lib.dll")) {
        loaded_by_us = true;
        DebugLog(L"Loaded tak_deco_lib.dll from system search path");
        return h;
    }
    return nullptr;
}

// Win32 HANDLE-backed TtakStreamIoInterface (full Unicode paths, FILE_SHARE_READ|WRITE|DELETE)
int32_t __cdecl IoCanRead(void*) { return kTakTrue; }
int32_t __cdecl IoCanWrite(void*) { return kTakFalse; }
int32_t __cdecl IoCanSeek(void*) { return kTakTrue; }

int32_t __cdecl IoRead(void* user, void* buf, int32_t num, int32_t* read_num) {
    HANDLE h = static_cast<HANDLE>(user);
    if (!h || h == INVALID_HANDLE_VALUE || !buf || !read_num || num < 0) {
        if (read_num) *read_num = 0;
        return kTakFalse;
    }
    if (num == 0) {
        *read_num = 0;
        return kTakTrue;
    }
    DWORD got = 0;
    if (!ReadFile(h, buf, static_cast<DWORD>(num), &got, nullptr)) {
        *read_num = 0;
        return kTakFalse;
    }
    *read_num = static_cast<int32_t>(got);
    return kTakTrue;
}

int32_t __cdecl IoSeek(void* user, int64_t pos) {
    HANDLE h = static_cast<HANDLE>(user);
    if (!h || h == INVALID_HANDLE_VALUE || pos < 0) {
        return kTakFalse;
    }
    LARGE_INTEGER li = {};
    li.QuadPart = pos;
    return SetFilePointerEx(h, li, nullptr, FILE_BEGIN) ? kTakTrue : kTakFalse;
}

int32_t __cdecl IoGetLength(void* user, int64_t* length) {
    HANDLE h = static_cast<HANDLE>(user);
    if (!h || h == INVALID_HANDLE_VALUE || !length) {
        return kTakFalse;
    }
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(h, &sz)) {
        *length = 0;
        return kTakFalse;
    }
    *length = sz.QuadPart;
    return kTakTrue;
}

const TtakStreamIoInterface kWin32StreamIo = {
    IoCanRead,
    IoCanWrite,
    IoCanSeek,
    IoRead,
    nullptr,
    nullptr,
    nullptr,
    IoSeek,
    IoGetLength
};

inline int16_t Clamp16(int32_t v) {
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return static_cast<int16_t>(v);
}

inline int32_t Clamp24(int32_t v) {
    if (v > 8388607) return 8388607;
    if (v < -8388608) return -8388608;
    return v;
}

} // namespace

bool IsTakExtension(const std::wstring& ext_lower) {
    return ext_lower == L"tak";
}

bool EnsureTakDecoLibLoaded(const std::wstring& search_dir) {
    std::lock_guard<std::mutex> lock(g_tak_mutex);
    if (g_tak.loaded) {
        return true;
    }

    bool loaded_by_us = false;
    HMODULE dll = TryLoadTakDll(search_dir, loaded_by_us);
    if (!dll) {
        return false;
    }

    TakApi api;
    api.dll = dll;
    api.ssd_create_from_stream = reinterpret_cast<decltype(api.ssd_create_from_stream)>(
        GetProcAddress(dll, "tak_SSD_Create_FromStream"));
    api.ssd_destroy = reinterpret_cast<decltype(api.ssd_destroy)>(
        GetProcAddress(dll, "tak_SSD_Destroy"));
    api.ssd_valid = reinterpret_cast<decltype(api.ssd_valid)>(
        GetProcAddress(dll, "tak_SSD_Valid"));
    api.ssd_get_stream_info = reinterpret_cast<decltype(api.ssd_get_stream_info)>(
        GetProcAddress(dll, "tak_SSD_GetStreamInfo"));
    api.ssd_seek = reinterpret_cast<decltype(api.ssd_seek)>(
        GetProcAddress(dll, "tak_SSD_Seek"));
    api.ssd_read_audio = reinterpret_cast<decltype(api.ssd_read_audio)>(
        GetProcAddress(dll, "tak_SSD_ReadAudio"));

    if (!api.ssd_create_from_stream || !api.ssd_destroy || !api.ssd_valid ||
        !api.ssd_get_stream_info || !api.ssd_seek || !api.ssd_read_audio) {
        if (loaded_by_us) {
            FreeLibrary(dll);
        }
        return false;
    }

    api.loaded = true;
    g_tak = api;
    return true;
}

bool ProbeTakFile(const std::wstring& path, AudioFormatInfo& out_info) {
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
        std::lock_guard<std::mutex> lock(g_tak_probe_mutex);
        auto it = g_tak_probe_cache.find(key);
        if (it != g_tak_probe_cache.end() && it->second.mtime == mtime && it->second.size == fsize) {
            out_info = it->second.info;
            return true;
        }
    }

    if (!EnsureTakDecoLibLoaded()) {
        return false;
    }

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    TtakSSDOptions opts = {kTakCpuAny, kTakSsdOptBufferInput};
    void* ssd = g_tak.ssd_create_from_stream(&kWin32StreamIo, h, &opts, nullptr, nullptr);
    if (!ssd || !g_tak.ssd_valid(ssd)) {
        if (ssd) g_tak.ssd_destroy(ssd);
        CloseHandle(h);
        return false;
    }

    Ttak_str_StreamInfo si = {};
    int32_t res = g_tak.ssd_get_stream_info(ssd, &si);
    g_tak.ssd_destroy(ssd);
    CloseHandle(h);

    if (res != kTakResOk || si.Audio.DataType != kTakAudioDataTypePcm ||
        si.Audio.SampleRate <= 0 || si.Audio.ChannelNum <= 0 || si.Audio.SampleBits <= 0) {
        return false;
    }

    AudioFormatInfo info;
    info.sample_rate = static_cast<uint32_t>(si.Audio.SampleRate);
    info.channels = static_cast<uint32_t>(si.Audio.ChannelNum);
    info.bits_per_sample = static_cast<uint32_t>(si.Audio.SampleBits);
    info.total_samples = si.Sizes.SampleNum;
    info.duration_ms = SamplesToMs(info.total_samples, info.sample_rate);
    info.file_size = fsize;
    info.codec_name = L"TAK";
    if (info.duration_ms > 0) {
        info.bitrate_kbps = static_cast<int>((fsize * 8ULL) / static_cast<uint64_t>(info.duration_ms));
    }

    {
        std::lock_guard<std::mutex> lock(g_tak_probe_mutex);
        if (g_tak_probe_cache.size() > 128) {
            g_tak_probe_cache.clear();
        }
        g_tak_probe_cache[key] = TakProbeCacheEntry{mtime, fsize, info};
    }

    out_info = info;
    return true;
}

TakTrackDecoder::TakTrackDecoder() = default;

TakTrackDecoder::~TakTrackDecoder() {
    Close();
}

bool TakTrackDecoder::Open(const std::wstring& path, int64_t start_sample, int64_t end_sample, int preferred_bps) {
    Close();

    if (!EnsureTakDecoLibLoaded()) {
        return false;
    }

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

    TtakSSDOptions opts = {kTakCpuAny, kTakSsdOptBufferInput};
    void* ssd = g_tak.ssd_create_from_stream(&kWin32StreamIo, h, &opts, nullptr, nullptr);
    if (!ssd || !g_tak.ssd_valid(ssd)) {
        if (ssd) g_tak.ssd_destroy(ssd);
        CloseHandle(h);
        return false;
    }

    Ttak_str_StreamInfo si = {};
    if (g_tak.ssd_get_stream_info(ssd, &si) != kTakResOk ||
        si.Audio.DataType != kTakAudioDataTypePcm ||
        si.Audio.SampleRate <= 0 || si.Audio.ChannelNum <= 0 ||
        (si.Audio.SampleBits != 8 && si.Audio.SampleBits != 16 && si.Audio.SampleBits != 24) ||
        si.Audio.BlockSize <= 0) {
        g_tak.ssd_destroy(ssd);
        CloseHandle(h);
        return false;
    }

    file_handle_ = h;
    ssd_ = ssd;
    file_size_ = fsize;
    sample_rate_ = static_cast<uint32_t>(si.Audio.SampleRate);
    channels_ = static_cast<uint32_t>(si.Audio.ChannelNum);
    src_bps_ = static_cast<uint32_t>(si.Audio.SampleBits);
    src_block_size_ = static_cast<uint32_t>(si.Audio.BlockSize);
    total_file_samples_ = si.Sizes.SampleNum;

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
    if (total_file_samples_ > 0 && start_sample > total_file_samples_) {
        start_sample = total_file_samples_;
    }
    start_sample_ = start_sample;

    if (end_sample < 0 || (total_file_samples_ > 0 && end_sample > total_file_samples_)) {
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

void TakTrackDecoder::Close() {
    if (ssd_) {
        g_tak.ssd_destroy(ssd_);
        ssd_ = nullptr;
    }
    if (file_handle_) {
        CloseHandle(static_cast<HANDLE>(file_handle_));
        file_handle_ = nullptr;
    }
    file_size_ = 0;
    sample_rate_ = 0;
    channels_ = 0;
    src_bps_ = 16;
    src_block_size_ = 4;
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

bool TakTrackDecoder::ContinueToRange(int64_t new_start_sample, int64_t new_end_sample) {
    if (!ssd_ || stream_eof_ || end_sample_ <= 0 || delivered_samples_ <= 0) {
        return false;
    }
    if ((start_sample_ + delivered_samples_) != end_sample_ || new_start_sample != end_sample_) {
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
    eof_ = (end_sample_ > 0 && start_sample_ >= end_sample_);
    return true;
}

bool TakTrackDecoder::SeekToTrackSample(int64_t rel_sample) {
    if (!ssd_) return false;
    stream_eof_ = false;
    int64_t track_len = end_sample_ - start_sample_;
    if (rel_sample < 0) rel_sample = 0;
    if (track_len > 0 && rel_sample > track_len) rel_sample = track_len;

    int64_t target_abs = start_sample_ + rel_sample;
    if (end_sample_ > 0 && target_abs >= end_sample_) {
        delivered_samples_ = rel_sample;
        eof_ = true;
        return true;
    }

    if (g_tak.ssd_seek(ssd_, target_abs) != kTakResOk) {
        return false;
    }

    delivered_samples_ = rel_sample;
    eof_ = false;
    return true;
}

int TakTrackDecoder::ReadPcm(uint8_t* dst, size_t max_bytes) {
    if (!ssd_ || !dst || max_bytes == 0 || eof_) {
        return 0;
    }

    const size_t out_frame_bytes = static_cast<size_t>(channels_) * (output_bps_ / 8);
    if (out_frame_bytes == 0) return -1;

    int64_t remaining_samples = end_sample_ - (start_sample_ + delivered_samples_);
    if (end_sample_ > 0 && remaining_samples <= 0) {
        eof_ = true;
        return 0;
    }

    int64_t max_samples = static_cast<int64_t>(max_bytes / out_frame_bytes);
    if (max_samples <= 0) return 0;

    int64_t want_samples = (end_sample_ > 0) ? std::min(remaining_samples, max_samples) : max_samples;
    if (want_samples > 65536) want_samples = 65536;

    // Fast zero-copy path when source bit depth matches output (16->16 or 24->24)
    if (src_bps_ == output_bps_ && src_block_size_ == out_frame_bytes) {
        int32_t read_num = 0;
        int32_t res = g_tak.ssd_read_audio(ssd_, dst, static_cast<int32_t>(want_samples), &read_num);
        if (res != kTakResOk && read_num <= 0) {
            stream_eof_ = true;
            eof_ = true;
            return -1;
        }
        if (read_num <= 0) {
            stream_eof_ = true;
            eof_ = true;
            return 0;
        }
        delivered_samples_ += read_num;
        if (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_) {
            eof_ = true;
        }
        return static_cast<int>(static_cast<size_t>(read_num) * out_frame_bytes);
    }

    // Conversion path (8-bit unsigned -> 16/24-bit, or 16 <-> 24-bit)
    size_t raw_bytes = static_cast<size_t>(want_samples) * src_block_size_;
    if (raw_buf_.size() < raw_bytes) {
        raw_buf_.resize(raw_bytes);
    }
    int32_t read_num = 0;
    int32_t res = g_tak.ssd_read_audio(ssd_, raw_buf_.data(), static_cast<int32_t>(want_samples), &read_num);
    if (res != kTakResOk && read_num <= 0) {
        stream_eof_ = true;
        eof_ = true;
        return -1;
    }
    if (read_num <= 0) {
        stream_eof_ = true;
        eof_ = true;
        return 0;
    }

    uint8_t* out = dst;
    const size_t src_sample_bytes = src_bps_ / 8;
    for (int32_t s = 0; s < read_num; ++s) {
        const uint8_t* frame = raw_buf_.data() + static_cast<size_t>(s) * src_block_size_;
        for (uint32_t c = 0; c < channels_; ++c) {
            const uint8_t* sp = frame + c * src_sample_bytes;
            int32_t sample24 = 0;
            if (src_bps_ == 8) {
                sample24 = static_cast<int32_t>(static_cast<uint32_t>(static_cast<int32_t>(sp[0]) - 128) << 16);
            } else if (src_bps_ == 16) {
                int16_t s16 = static_cast<int16_t>(static_cast<uint16_t>(sp[0]) | (static_cast<uint16_t>(sp[1]) << 8));
                sample24 = static_cast<int32_t>(static_cast<uint32_t>(static_cast<int32_t>(s16)) << 8);
            } else if (src_bps_ == 24) {
                uint32_t u = static_cast<uint32_t>(sp[0]) |
                             (static_cast<uint32_t>(sp[1]) << 8) |
                             (static_cast<uint32_t>(sp[2]) << 16);
                if (u & 0x800000u) u |= 0xFF000000u;
                sample24 = static_cast<int32_t>(u);
            }

            if (output_bps_ == 24) {
                uint32_t v = static_cast<uint32_t>(Clamp24(sample24));
                out[0] = static_cast<uint8_t>(v & 0xFFu);
                out[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
                out[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
                out += 3;
            } else {
                uint16_t v = static_cast<uint16_t>(Clamp16(sample24 >> 8));
                out[0] = static_cast<uint8_t>(v & 0xFFu);
                out[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
                out += 2;
            }
        }
    }

    delivered_samples_ += read_num;
    if (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_) {
        eof_ = true;
    }
    return static_cast<int>(static_cast<size_t>(read_num) * out_frame_bytes);
}

} // namespace cuesheet
