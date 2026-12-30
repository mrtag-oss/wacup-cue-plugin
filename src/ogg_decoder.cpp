#include "ogg_decoder.h"
#include "cue_parser.h"
#include "debug_log.h"

#include <windows.h>
#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace cuesheet {

namespace {

// Minimal libvorbisfile C ABI declarations matching WACUP's libvorbis.dll (verified on both x86 and x64).
constexpr int kOvHole = -3;

struct VorbisInfo {
    int version;
    int channels;
    long rate;
    long bitrate_upper;
    long bitrate_nominal;
    long bitrate_lower;
    long bitrate_window;
    void* codec_setup;
};

struct OvCallbacks {
    size_t (__cdecl *read_func)(void* ptr, size_t size, size_t nmemb, void* datasource);
    int (__cdecl *seek_func)(void* datasource, int64_t offset, int whence);
    int (__cdecl *close_func)(void* datasource);
    long (__cdecl *tell_func)(void* datasource);
};

struct LibVorbisApi {
    HMODULE hmod = nullptr;
    int (__cdecl *ov_open_callbacks)(void* datasource, void* vf, const char* initial, long ibytes, OvCallbacks cb) = nullptr;
    int (__cdecl *ov_clear)(void* vf) = nullptr;
    VorbisInfo* (__cdecl *ov_info)(void* vf, int link) = nullptr;
    int64_t (__cdecl *ov_pcm_total)(void* vf, int i) = nullptr;
    int (__cdecl *ov_pcm_seek)(void* vf, int64_t pos) = nullptr;
    long (__cdecl *ov_read)(void* vf, char* buffer, int length, int bigendianp, int word, int sgned, int* bitstream) = nullptr;

    bool IsReady() const {
        return ov_open_callbacks && ov_clear && ov_info && ov_pcm_total && ov_pcm_seek && ov_read;
    }
};

std::mutex g_vorbis_api_mutex;
LibVorbisApi g_vorbis_api;

struct OggProbeCacheEntry {
    uint64_t mtime = 0;
    uint64_t size = 0;
    bool is_vorbis = false;
    AudioFormatInfo info;
};

std::mutex g_ogg_probe_mutex;
std::unordered_map<std::wstring, OggProbeCacheEntry> g_ogg_probe_cache;

size_t __cdecl Win32OvRead(void* ptr, size_t size, size_t nmemb, void* datasource) {
    HANDLE h = static_cast<HANDLE>(datasource);
    if (!h || h == INVALID_HANDLE_VALUE || !ptr || size == 0 || nmemb == 0) {
        return 0;
    }
    size_t total_bytes = size * nmemb;
    if (total_bytes / size != nmemb) {
        return 0;
    }
    DWORD to_read = (total_bytes > 0x40000000u) ? 0x40000000u : static_cast<DWORD>(total_bytes);
    DWORD got = 0;
    if (!ReadFile(h, ptr, to_read, &got, nullptr) || got == 0) {
        return 0;
    }
    return static_cast<size_t>(got) / size;
}

int __cdecl Win32OvSeek(void* datasource, int64_t offset, int whence) {
    HANDLE h = static_cast<HANDLE>(datasource);
    if (!h || h == INVALID_HANDLE_VALUE) {
        return -1;
    }
    DWORD move_method = FILE_BEGIN;
    if (whence == SEEK_CUR) {
        move_method = FILE_CURRENT;
    } else if (whence == SEEK_END) {
        move_method = FILE_END;
    } else if (whence != SEEK_SET) {
        return -1;
    }

    LARGE_INTEGER dist = {};
    dist.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(h, dist, nullptr, move_method)) {
        return -1;
    }
    return 0;
}

long __cdecl Win32OvTell(void* datasource) {
    HANDLE h = static_cast<HANDLE>(datasource);
    if (!h || h == INVALID_HANDLE_VALUE) {
        return -1L;
    }
    LARGE_INTEGER zero = {};
    LARGE_INTEGER cur = {};
    if (!SetFilePointerEx(h, zero, &cur, FILE_CURRENT)) {
        return -1L;
    }
    if (cur.QuadPart < 0 || cur.QuadPart > static_cast<LONGLONG>(LONG_MAX)) {
        return -1L;
    }
    return static_cast<long>(cur.QuadPart);
}

OvCallbacks MakeWin32OvCallbacks() {
    OvCallbacks cb = {};
    cb.read_func = Win32OvRead;
    cb.seek_func = Win32OvSeek;
    cb.close_func = nullptr; // caller owns HANDLE lifetime
    cb.tell_func = Win32OvTell;
    return cb;
}

} // namespace

bool IsOggExtension(const std::wstring& ext_lower) {
    return ext_lower == L"ogg" || ext_lower == L"oga";
}

bool EnsureLibVorbisLoaded(const std::wstring& search_dir) {
    std::lock_guard<std::mutex> lock(g_vorbis_api_mutex);
    if (g_vorbis_api.IsReady()) {
        return true;
    }

    bool loaded_by_us = false;
    HMODULE h = GetModuleHandleW(L"libvorbis.dll");
    if (!h) {
        h = LoadLibraryW(L"libvorbis.dll");
        if (h) loaded_by_us = true;
    }
    if (!h && !search_dir.empty()) {
        std::wstring full = search_dir;
        if (!full.empty() && full.back() != L'\\' && full.back() != L'/') full += L'\\';
        full += L"libvorbis.dll";
        h = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (h) loaded_by_us = true;
    }
    if (!h) {
        wchar_t exe_path[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0) {
            std::wstring dir = GetDirectoryOfPath(exe_path);
            std::wstring full = dir + L"\\libvorbis.dll";
            h = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (h) loaded_by_us = true;
        }
    }
    if (!h) {
        HMODULE self_mod = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&EnsureLibVorbisLoaded), &self_mod)) {
            wchar_t dll_path[MAX_PATH] = {};
            if (GetModuleFileNameW(self_mod, dll_path, MAX_PATH) > 0) {
                std::wstring parent = GetDirectoryOfPath(GetDirectoryOfPath(dll_path));
                std::wstring full = parent + L"\\libvorbis.dll";
                h = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
                if (h) loaded_by_us = true;
            }
        }
    }
    if (!h) {
        DebugLog(L"EnsureLibVorbisLoaded: failed to load libvorbis.dll");
        return false;
    }

    LibVorbisApi api;
    api.hmod = h;
    api.ov_open_callbacks = reinterpret_cast<decltype(api.ov_open_callbacks)>(
        GetProcAddress(h, "ov_open_callbacks"));
    api.ov_clear = reinterpret_cast<decltype(api.ov_clear)>(
        GetProcAddress(h, "ov_clear"));
    api.ov_info = reinterpret_cast<decltype(api.ov_info)>(
        GetProcAddress(h, "ov_info"));
    api.ov_pcm_total = reinterpret_cast<decltype(api.ov_pcm_total)>(
        GetProcAddress(h, "ov_pcm_total"));
    api.ov_pcm_seek = reinterpret_cast<decltype(api.ov_pcm_seek)>(
        GetProcAddress(h, "ov_pcm_seek"));
    api.ov_read = reinterpret_cast<decltype(api.ov_read)>(
        GetProcAddress(h, "ov_read"));

    bool ok = api.IsReady();
    if (!ok) {
        if (loaded_by_us) {
            FreeLibrary(h);
        }
        DebugLog(L"EnsureLibVorbisLoaded: ready=0 hmod=0x%p", h);
        return false;
    }

    g_vorbis_api = api;
    DebugLog(L"EnsureLibVorbisLoaded: ready=1 hmod=0x%p", h);
    return true;
}

bool ProbeOggFile(const std::wstring& path, AudioFormatInfo& out_info) {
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
        std::lock_guard<std::mutex> lock(g_ogg_probe_mutex);
        auto it = g_ogg_probe_cache.find(key);
        if (it != g_ogg_probe_cache.end() && it->second.mtime == mtime && it->second.size == fsize) {
            if (!it->second.is_vorbis) return false;
            out_info = it->second.info;
            return true;
        }
    }

    if (!EnsureLibVorbisLoaded()) {
        return false;
    }

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    alignas(16) uint8_t vf_buf[4096] = {};
    int rc = g_vorbis_api.ov_open_callbacks(h, vf_buf, nullptr, 0, MakeWin32OvCallbacks());
    if (rc != 0) {
        CloseHandle(h);
        // Cache negative result (e.g. Ogg Opus or Ogg FLAC) so fallback decoder runs immediately.
        std::lock_guard<std::mutex> lock(g_ogg_probe_mutex);
        if (g_ogg_probe_cache.size() > 128) g_ogg_probe_cache.clear();
        g_ogg_probe_cache[key] = OggProbeCacheEntry{mtime, fsize, false, AudioFormatInfo{}};
        return false;
    }

    VorbisInfo* vi = g_vorbis_api.ov_info(vf_buf, -1);
    int64_t total_samples = g_vorbis_api.ov_pcm_total(vf_buf, -1);

    AudioFormatInfo info;
    bool valid = (vi && vi->rate > 0 && vi->channels > 0);
    if (valid) {
        info.file_size = fsize;
        info.sample_rate = static_cast<uint32_t>(vi->rate);
        info.channels = static_cast<uint32_t>(vi->channels);
        info.bits_per_sample = 16;
        info.total_samples = (total_samples > 0) ? total_samples : 0;
        info.codec_name = L"OGG";
        if (info.total_samples > 0 && info.sample_rate > 0) {
            info.duration_ms = SamplesToMs(info.total_samples, info.sample_rate);
        }
        if (info.duration_ms > 0) {
            info.bitrate_kbps = static_cast<int>((fsize * 8ULL) / static_cast<uint64_t>(info.duration_ms));
        } else if (vi->bitrate_nominal > 0) {
            info.bitrate_kbps = static_cast<int>(vi->bitrate_nominal / 1000L);
        }
    }

    g_vorbis_api.ov_clear(vf_buf);
    CloseHandle(h);

    if (!valid) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_ogg_probe_mutex);
        if (g_ogg_probe_cache.size() > 128) {
            g_ogg_probe_cache.clear();
        }
        g_ogg_probe_cache[key] = OggProbeCacheEntry{mtime, fsize, true, info};
    }

    out_info = info;
    return true;
}

OggTrackDecoder::OggTrackDecoder() = default;

OggTrackDecoder::~OggTrackDecoder() {
    Close();
}

bool OggTrackDecoder::Open(const std::wstring& path, int64_t start_sample, int64_t end_sample) {
    Close();

    if (!EnsureLibVorbisLoaded()) {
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

    std::memset(vf_buf_, 0, sizeof(vf_buf_));
    if (g_vorbis_api.ov_open_callbacks(h, vf_buf_, nullptr, 0, MakeWin32OvCallbacks()) != 0) {
        CloseHandle(h);
        return false;
    }

    file_handle_ = h;
    vf_open_ = true;

    VorbisInfo* vi = g_vorbis_api.ov_info(vf_buf_, -1);
    if (!vi || vi->rate <= 0 || vi->channels <= 0) {
        Close();
        return false;
    }

    sample_rate_ = static_cast<uint32_t>(vi->rate);
    channels_ = static_cast<uint32_t>(vi->channels);

    int64_t total_samples = g_vorbis_api.ov_pcm_total(vf_buf_, -1);
    total_file_samples_ = (total_samples > 0) ? total_samples : 0;

    if (total_file_samples_ > 0 && sample_rate_ > 0) {
        int64_t dur_ms = SamplesToMs(total_file_samples_, sample_rate_);
        if (dur_ms > 0) {
            bitrate_kbps_ = static_cast<int>((file_size_ * 8ULL) / static_cast<uint64_t>(dur_ms));
        }
    }
    if (bitrate_kbps_ <= 0 && vi->bitrate_nominal > 0) {
        bitrate_kbps_ = static_cast<int>(vi->bitrate_nominal / 1000L);
    }

    start_sample_ = std::max<int64_t>(0, start_sample);
    if (total_file_samples_ > 0 && start_sample_ > total_file_samples_) {
        start_sample_ = total_file_samples_;
    }

    if (end_sample >= 0) {
        end_sample_ = end_sample;
        if (total_file_samples_ > 0 && end_sample_ > total_file_samples_) {
            end_sample_ = total_file_samples_;
        }
        if (end_sample_ < start_sample_) {
            end_sample_ = start_sample_;
        }
    } else {
        end_sample_ = total_file_samples_;
    }

    delivered_samples_ = 0;
    stream_eof_ = false;
    eof_ = (end_sample_ > 0 && start_sample_ >= end_sample_);

    if (!eof_ && start_sample_ > 0) {
        if (!SeekToTrackSample(0)) {
            Close();
            return false;
        }
    }

    return true;
}

void OggTrackDecoder::Close() {
    if (vf_open_ && g_vorbis_api.ov_clear) {
        g_vorbis_api.ov_clear(vf_buf_);
    }
    vf_open_ = false;
    std::memset(vf_buf_, 0, sizeof(vf_buf_));

    if (file_handle_) {
        CloseHandle(static_cast<HANDLE>(file_handle_));
        file_handle_ = nullptr;
    }

    file_size_ = 0;
    sample_rate_ = 0;
    channels_ = 0;
    total_file_samples_ = 0;
    bitrate_kbps_ = 0;
    start_sample_ = 0;
    end_sample_ = 0;
    delivered_samples_ = 0;
    eof_ = false;
    stream_eof_ = false;
}

bool OggTrackDecoder::ContinueToRange(int64_t new_start_sample, int64_t new_end_sample) {
    if (!vf_open_ || stream_eof_ || end_sample_ <= 0 || delivered_samples_ <= 0) {
        return false;
    }
    if ((start_sample_ + delivered_samples_) != end_sample_ || new_start_sample != end_sample_) {
        return false;
    }

    int64_t clamped_end = 0;
    if (new_end_sample >= 0) {
        clamped_end = new_end_sample;
        if (total_file_samples_ > 0 && clamped_end > total_file_samples_) {
            clamped_end = total_file_samples_;
        }
        if (clamped_end < new_start_sample) {
            clamped_end = new_start_sample;
        }
    } else {
        clamped_end = total_file_samples_;
    }

    start_sample_ = new_start_sample;
    end_sample_ = clamped_end;
    delivered_samples_ = 0;
    eof_ = (end_sample_ > 0 && start_sample_ >= end_sample_);
    return true;
}

bool OggTrackDecoder::SeekToTrackSample(int64_t rel_sample) {
    if (!vf_open_) return false;
    stream_eof_ = false;

    if (rel_sample < 0) rel_sample = 0;
    int64_t track_len = TrackSamples();
    if (track_len > 0 && rel_sample > track_len) {
        rel_sample = track_len;
    }

    int64_t target_abs = start_sample_ + rel_sample;
    if (end_sample_ > 0 && target_abs >= end_sample_) {
        delivered_samples_ = end_sample_ - start_sample_;
        eof_ = true;
        return true;
    }

    if (g_vorbis_api.ov_pcm_seek(vf_buf_, target_abs) != 0) {
        return false;
    }

    delivered_samples_ = rel_sample;
    eof_ = (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_);
    return true;
}

int OggTrackDecoder::ReadPcm(uint8_t* dst, size_t max_bytes) {
    if (!vf_open_ || !dst || max_bytes == 0 || eof_) {
        return 0;
    }

    constexpr size_t kMaxReadBytes = 16u * 1024u * 1024u;
    if (max_bytes > kMaxReadBytes) {
        max_bytes = kMaxReadBytes;
    }

    const size_t frame_bytes = static_cast<size_t>(channels_) * 2; // 16-bit signed PCM
    if (frame_bytes == 0) {
        return -1;
    }

    size_t want_frames = max_bytes / frame_bytes;
    if (end_sample_ > 0) {
        int64_t remaining_samples = end_sample_ - (start_sample_ + delivered_samples_);
        if (remaining_samples <= 0) {
            eof_ = true;
            return 0;
        }
        if (static_cast<int64_t>(want_frames) > remaining_samples) {
            want_frames = static_cast<size_t>(remaining_samples);
        }
    }

    size_t want_bytes = want_frames * frame_bytes;
    if (want_bytes == 0) {
        if (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_) {
            eof_ = true;
        }
        return 0;
    }

    int bitstream = 0;
    for (int tries = 0; tries < 8; ++tries) {
        long got = g_vorbis_api.ov_read(vf_buf_, reinterpret_cast<char*>(dst),
                                        static_cast<int>(want_bytes),
                                        0, // little-endian
                                        2, // 16-bit
                                        1, // signed
                                        &bitstream);
        if (got > 0) {
            delivered_samples_ += static_cast<int64_t>(got) / static_cast<int64_t>(frame_bytes);
            if (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_) {
                eof_ = true;
            }
            return static_cast<int>(got);
        }
        if (got == 0) {
            stream_eof_ = true;
            eof_ = true;
            return 0;
        }
        if (got == kOvHole) {
            continue;
        }
        stream_eof_ = true;
        eof_ = true;
        return -1;
    }

    stream_eof_ = true;
    eof_ = true;
    return 0;
}

} // namespace cuesheet
