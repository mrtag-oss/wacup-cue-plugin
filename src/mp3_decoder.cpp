#include "mp3_decoder.h"
#include "cue_parser.h"
#include "debug_log.h"

#include <windows.h>
#include <algorithm>
#include <climits>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace cuesheet {

namespace {

// Minimal libmpg123 C ABI declarations matching WACUP's mpg123.dll (verified on both x86 and x64).
// Note: WACUP builds mpg123.dll with 32-bit Windows `long` for off_t on both x86 and x64.
struct mpg123_handle;

constexpr int kMpg123Done = -12;
constexpr int kMpg123NewFormat = -11;
constexpr int kMpg123NeedMore = -10;
constexpr int kMpg123Ok = 0;

constexpr int kMpg123AddFlags = 2;
constexpr long kMpg123FlagQuiet = 0x20;
constexpr long kMpg123FlagGapless = 0x40;
constexpr long kMpg123FlagSeekBuffer = 0x100;

constexpr int kMpg123Mono = 1;
constexpr int kMpg123Stereo = 2;

constexpr int kMpg123EncSigned16 = 0x0d0;
constexpr int kMpg123EncSigned24 = 0x50c0;

struct mpg123_frameinfo2 {
    int version;      // 0x00
    int layer;        // 0x04 (1, 2, 3)
    long rate;        // 0x08
    int mode;         // 0x0c
    int mode_ext;     // 0x10
    int framesize;    // 0x14
    int flags;        // 0x18
    int emphasis;     // 0x1c
    int bitrate;      // 0x20 (kbps)
    int abr_rate;     // 0x24
    int vbr;          // 0x28 (0=CBR, 1=VBR, 2=ABR)
};

typedef ptrdiff_t (__cdecl *Mpg123ReadHandleFn)(void* handle, void* buf, size_t count);
typedef long (__cdecl *Mpg123SeekHandleFn)(void* handle, long offset, int whence);
typedef void (__cdecl *Mpg123CleanupHandleFn)(void* handle);

struct Mpg123Api {
    HMODULE hmod = nullptr;
    mpg123_handle* (__cdecl *fn_new)(const char* decoder, int* error) = nullptr;
    void (__cdecl *fn_delete)(mpg123_handle* mh) = nullptr;
    int (__cdecl *fn_param2)(mpg123_handle* mh, int type, long value, double fvalue) = nullptr;
    int (__cdecl *fn_format_none)(mpg123_handle* mh) = nullptr;
    int (__cdecl *fn_format2)(mpg123_handle* mh, long rate, int channels, int encodings) = nullptr;
    int (__cdecl *fn_replace_reader_handle)(mpg123_handle* mh,
                                            Mpg123ReadHandleFn r_read,
                                            Mpg123SeekHandleFn r_lseek,
                                            Mpg123CleanupHandleFn cleanup) = nullptr;
    int (__cdecl *fn_open_handle)(mpg123_handle* mh, void* iohandle) = nullptr;
    int (__cdecl *fn_getformat)(mpg123_handle* mh, long* rate, int* channels, int* encoding) = nullptr;
    int (__cdecl *fn_scan)(mpg123_handle* mh) = nullptr;
    long (__cdecl *fn_length)(mpg123_handle* mh) = nullptr;
    long (__cdecl *fn_seek)(mpg123_handle* mh, long sampleoff, int whence) = nullptr;
    int (__cdecl *fn_read)(mpg123_handle* mh, void* outmemory, size_t outmemsize, size_t* done) = nullptr;
    int (__cdecl *fn_info2)(mpg123_handle* mh, mpg123_frameinfo2* mi) = nullptr;
    int (__cdecl *fn_encsize)(int encoding) = nullptr;

    bool IsReady() const {
        return fn_new && fn_delete && fn_format_none && fn_format2 &&
               fn_replace_reader_handle && fn_open_handle && fn_getformat &&
               fn_scan && fn_length && fn_seek && fn_read;
    }
};

std::mutex g_mpg123_api_mutex;
Mpg123Api g_mpg123_api;

struct Mp3ProbeCacheEntry {
    uint64_t mtime = 0;
    uint64_t size = 0;
    AudioFormatInfo info;
};

std::mutex g_mp3_probe_mutex;
std::unordered_map<std::wstring, Mp3ProbeCacheEntry> g_mp3_probe_cache;

ptrdiff_t __cdecl Win32HandleRead(void* iohandle, void* buf, size_t count) {
    HANDLE h = static_cast<HANDLE>(iohandle);
    if (!h || h == INVALID_HANDLE_VALUE || !buf) {
        return -1;
    }
    if (count == 0) {
        return 0;
    }
    DWORD to_read = (count > 0x40000000u) ? 0x40000000u : static_cast<DWORD>(count);
    DWORD got = 0;
    if (!ReadFile(h, buf, to_read, &got, nullptr)) {
        return -1;
    }
    return static_cast<ptrdiff_t>(got);
}

long __cdecl Win32HandleSeek(void* iohandle, long offset, int whence) {
    HANDLE h = static_cast<HANDLE>(iohandle);
    if (!h || h == INVALID_HANDLE_VALUE) {
        return -1L;
    }
    DWORD move_method = FILE_BEGIN;
    if (whence == SEEK_CUR) {
        move_method = FILE_CURRENT;
    } else if (whence == SEEK_END) {
        move_method = FILE_END;
    } else if (whence != SEEK_SET) {
        return -1L;
    }

    LARGE_INTEGER dist = {};
    dist.QuadPart = static_cast<LONGLONG>(offset);
    LARGE_INTEGER new_pos = {};
    if (!SetFilePointerEx(h, dist, &new_pos, move_method)) {
        return -1L;
    }
    if (new_pos.QuadPart < 0 || new_pos.QuadPart > static_cast<LONGLONG>(LONG_MAX)) {
        return -1L;
    }
    return static_cast<long>(new_pos.QuadPart);
}

std::wstring LayerToCodecName(int layer, const std::wstring& path) {
    if (layer == 1) return L"MP1";
    if (layer == 2) return L"MP2";
    if (layer == 3) return L"MP3";
    std::wstring ext = GetFileExtensionLower(path);
    for (wchar_t& ch : ext) {
        if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
    }
    return ext.empty() ? L"MP3" : ext;
}

uint32_t EncodingToBps(int encoding) {
    if (encoding == kMpg123EncSigned24) return 24;
    if (encoding == kMpg123EncSigned16) return 16;
    if (g_mpg123_api.fn_encsize) {
        int sz = g_mpg123_api.fn_encsize(encoding);
        if (sz > 0) return static_cast<uint32_t>(sz * 8);
    }
    return 16;
}

mpg123_handle* CreateConfiguredHandle(HANDLE file_handle, int preferred_bps,
                                      long& out_rate, int& out_channels, int& out_encoding) {
    int err = 0;
    mpg123_handle* mh = g_mpg123_api.fn_new(nullptr, &err);
    if (!mh) {
        DebugLog(L"mpg123_new failed: err=%d", err);
        return nullptr;
    }

    if (g_mpg123_api.fn_param2) {
        g_mpg123_api.fn_param2(mh, kMpg123AddFlags,
                               kMpg123FlagQuiet | kMpg123FlagGapless | kMpg123FlagSeekBuffer, 0.0);
    }

    g_mpg123_api.fn_format_none(mh);
    int desired_enc = (preferred_bps == 24) ? kMpg123EncSigned24 : kMpg123EncSigned16;
    if (g_mpg123_api.fn_format2(mh, 0, kMpg123Mono | kMpg123Stereo, desired_enc) != kMpg123Ok) {
        desired_enc = kMpg123EncSigned16;
        g_mpg123_api.fn_format_none(mh);
        if (g_mpg123_api.fn_format2(mh, 0, kMpg123Mono | kMpg123Stereo, desired_enc) != kMpg123Ok) {
            g_mpg123_api.fn_delete(mh);
            return nullptr;
        }
    }

    if (g_mpg123_api.fn_replace_reader_handle(mh, Win32HandleRead, Win32HandleSeek, nullptr) != kMpg123Ok) {
        g_mpg123_api.fn_delete(mh);
        return nullptr;
    }

    if (g_mpg123_api.fn_open_handle(mh, file_handle) != kMpg123Ok) {
        g_mpg123_api.fn_delete(mh);
        return nullptr;
    }

    out_rate = 0;
    out_channels = 0;
    out_encoding = 0;
    if (g_mpg123_api.fn_getformat(mh, &out_rate, &out_channels, &out_encoding) != kMpg123Ok ||
        out_rate <= 0 || out_channels <= 0) {
        g_mpg123_api.fn_delete(mh);
        return nullptr;
    }

    return mh;
}

} // namespace

bool IsMp3Extension(const std::wstring& ext_lower) {
    return ext_lower == L"mp3" || ext_lower == L"mp2" || ext_lower == L"mp1" || ext_lower == L"mpa";
}

bool EnsureMpg123Loaded(const std::wstring& search_dir) {
    std::lock_guard<std::mutex> lock(g_mpg123_api_mutex);
    if (g_mpg123_api.IsReady()) {
        return true;
    }

    bool loaded_by_us = false;
    HMODULE h = GetModuleHandleW(L"mpg123.dll");
    if (!h) {
        h = LoadLibraryW(L"mpg123.dll");
        if (h) loaded_by_us = true;
    }
    if (!h && !search_dir.empty()) {
        std::wstring full = search_dir;
        if (!full.empty() && full.back() != L'\\' && full.back() != L'/') full += L'\\';
        full += L"mpg123.dll";
        h = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (h) loaded_by_us = true;
    }
    if (!h) {
        // Try directory of host executable (WACUP root)
        wchar_t exe_path[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0) {
            std::wstring dir = GetDirectoryOfPath(exe_path);
            std::wstring full = dir + L"\\mpg123.dll";
            h = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (h) loaded_by_us = true;
        }
    }
    if (!h) {
        // Try parent of our own DLL (<WACUP>\Plugins\in_cuesheet.dll -> <WACUP>\mpg123.dll)
        HMODULE self_mod = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&EnsureMpg123Loaded), &self_mod)) {
            wchar_t dll_path[MAX_PATH] = {};
            if (GetModuleFileNameW(self_mod, dll_path, MAX_PATH) > 0) {
                std::wstring parent = GetDirectoryOfPath(GetDirectoryOfPath(dll_path));
                std::wstring full = parent + L"\\mpg123.dll";
                h = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
                if (h) loaded_by_us = true;
            }
        }
    }
    if (!h) {
        DebugLog(L"EnsureMpg123Loaded: failed to load mpg123.dll");
        return false;
    }

    Mpg123Api api;
    api.hmod = h;
    api.fn_new = reinterpret_cast<decltype(api.fn_new)>(GetProcAddress(h, "mpg123_new"));
    api.fn_delete = reinterpret_cast<decltype(api.fn_delete)>(GetProcAddress(h, "mpg123_delete"));
    api.fn_param2 = reinterpret_cast<decltype(api.fn_param2)>(GetProcAddress(h, "mpg123_param2"));
    api.fn_format_none = reinterpret_cast<decltype(api.fn_format_none)>(GetProcAddress(h, "mpg123_format_none"));
    api.fn_format2 = reinterpret_cast<decltype(api.fn_format2)>(GetProcAddress(h, "mpg123_format2"));
    api.fn_replace_reader_handle = reinterpret_cast<decltype(api.fn_replace_reader_handle)>(
        GetProcAddress(h, "mpg123_replace_reader_handle"));
    api.fn_open_handle = reinterpret_cast<decltype(api.fn_open_handle)>(GetProcAddress(h, "mpg123_open_handle"));
    api.fn_getformat = reinterpret_cast<decltype(api.fn_getformat)>(GetProcAddress(h, "mpg123_getformat"));
    api.fn_scan = reinterpret_cast<decltype(api.fn_scan)>(GetProcAddress(h, "mpg123_scan"));
    api.fn_length = reinterpret_cast<decltype(api.fn_length)>(GetProcAddress(h, "mpg123_length"));
    api.fn_seek = reinterpret_cast<decltype(api.fn_seek)>(GetProcAddress(h, "mpg123_seek"));
    api.fn_read = reinterpret_cast<decltype(api.fn_read)>(GetProcAddress(h, "mpg123_read"));
    api.fn_info2 = reinterpret_cast<decltype(api.fn_info2)>(GetProcAddress(h, "mpg123_info2"));
    api.fn_encsize = reinterpret_cast<decltype(api.fn_encsize)>(GetProcAddress(h, "mpg123_encsize"));

    bool ok = api.IsReady();
    if (!ok) {
        if (loaded_by_us) {
            FreeLibrary(h);
        }
        DebugLog(L"EnsureMpg123Loaded: ready=0 hmod=0x%p", h);
        return false;
    }

    g_mpg123_api = api;
    DebugLog(L"EnsureMpg123Loaded: ready=1 hmod=0x%p", h);
    return true;
}

bool ProbeMp3File(const std::wstring& path, AudioFormatInfo& out_info) {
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
        std::lock_guard<std::mutex> lock(g_mp3_probe_mutex);
        auto it = g_mp3_probe_cache.find(key);
        if (it != g_mp3_probe_cache.end() && it->second.mtime == mtime && it->second.size == fsize) {
            out_info = it->second.info;
            return true;
        }
    }

    if (!EnsureMpg123Loaded()) {
        return false;
    }

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    long rate = 0;
    int channels = 0;
    int encoding = 0;
    mpg123_handle* mh = CreateConfiguredHandle(h, 16, rate, channels, encoding);
    if (!mh) {
        CloseHandle(h);
        return false;
    }

    // Scan frame headers for exact sample count (handles both CBR and VBR MP3s accurately).
    g_mpg123_api.fn_scan(mh);
    long total_samples = g_mpg123_api.fn_length(mh);

    mpg123_frameinfo2 fi = {};
    bool has_info2 = (g_mpg123_api.fn_info2 && g_mpg123_api.fn_info2(mh, &fi) == kMpg123Ok);

    g_mpg123_api.fn_delete(mh);
    CloseHandle(h);

    AudioFormatInfo info;
    info.file_size = fsize;
    info.sample_rate = static_cast<uint32_t>(rate);
    info.channels = static_cast<uint32_t>(channels);
    info.bits_per_sample = EncodingToBps(encoding);
    info.total_samples = (total_samples > 0) ? static_cast<int64_t>(total_samples) : 0;
    info.codec_name = LayerToCodecName(has_info2 ? fi.layer : 3, path);

    if (info.total_samples > 0 && info.sample_rate > 0) {
        info.duration_ms = SamplesToMs(info.total_samples, info.sample_rate);
    }
    if (info.duration_ms > 0) {
        info.bitrate_kbps = static_cast<int>((fsize * 8ULL) / static_cast<uint64_t>(info.duration_ms));
    } else if (has_info2 && fi.bitrate > 0) {
        info.bitrate_kbps = fi.bitrate;
    }

    {
        std::lock_guard<std::mutex> lock(g_mp3_probe_mutex);
        if (g_mp3_probe_cache.size() > 128) {
            g_mp3_probe_cache.clear();
        }
        g_mp3_probe_cache[key] = Mp3ProbeCacheEntry{mtime, fsize, info};
    }

    out_info = info;
    return true;
}

Mp3TrackDecoder::Mp3TrackDecoder() = default;

Mp3TrackDecoder::~Mp3TrackDecoder() {
    Close();
}

bool Mp3TrackDecoder::Open(const std::wstring& path, int64_t start_sample, int64_t end_sample, int preferred_bps) {
    Close();

    if (!EnsureMpg123Loaded()) {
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

    long rate = 0;
    int channels = 0;
    int encoding = 0;
    mpg123_handle* mh = CreateConfiguredHandle(h, preferred_bps, rate, channels, encoding);
    if (!mh) {
        CloseHandle(h);
        return false;
    }

    // Build exact frame seek index so mpg123_seek is sample-accurate even on long VBR MP3 images.
    g_mpg123_api.fn_scan(mh);
    long total_samples = g_mpg123_api.fn_length(mh);

    mpg123_frameinfo2 fi = {};
    bool has_info2 = (g_mpg123_api.fn_info2 && g_mpg123_api.fn_info2(mh, &fi) == kMpg123Ok);

    file_handle_ = h;
    mh_ = mh;
    sample_rate_ = static_cast<uint32_t>(rate);
    channels_ = static_cast<uint32_t>(channels);
    output_bps_ = EncodingToBps(encoding);
    total_file_samples_ = (total_samples > 0) ? static_cast<int64_t>(total_samples) : 0;
    codec_name_ = LayerToCodecName(has_info2 ? fi.layer : 3, path);

    if (total_file_samples_ > 0 && sample_rate_ > 0) {
        int64_t dur_ms = SamplesToMs(total_file_samples_, sample_rate_);
        if (dur_ms > 0) {
            bitrate_kbps_ = static_cast<int>((file_size_ * 8ULL) / static_cast<uint64_t>(dur_ms));
        }
    }
    if (bitrate_kbps_ <= 0 && has_info2 && fi.bitrate > 0) {
        bitrate_kbps_ = fi.bitrate;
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
    skip_samples_ = 0;
    stream_eof_ = false;
    eof_ = (end_sample_ > 0 && start_sample_ >= end_sample_);

    if (!eof_) {
        if (!SeekToTrackSample(0)) {
            Close();
            return false;
        }
    }

    return true;
}

void Mp3TrackDecoder::Close() {
    if (mh_ && g_mpg123_api.fn_delete) {
        g_mpg123_api.fn_delete(static_cast<mpg123_handle*>(mh_));
    }
    mh_ = nullptr;

    if (file_handle_) {
        CloseHandle(static_cast<HANDLE>(file_handle_));
        file_handle_ = nullptr;
    }

    file_size_ = 0;
    sample_rate_ = 0;
    channels_ = 0;
    output_bps_ = 16;
    total_file_samples_ = 0;
    bitrate_kbps_ = 0;
    codec_name_.clear();
    start_sample_ = 0;
    end_sample_ = 0;
    skip_samples_ = 0;
    delivered_samples_ = 0;
    eof_ = false;
    stream_eof_ = false;
}

bool Mp3TrackDecoder::ContinueToRange(int64_t new_start_sample, int64_t new_end_sample) {
    if (!mh_ || stream_eof_ || skip_samples_ > 0 || end_sample_ <= 0 || delivered_samples_ <= 0) {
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

bool Mp3TrackDecoder::SeekToTrackSample(int64_t rel_sample) {
    if (!mh_) return false;
    stream_eof_ = false;

    if (rel_sample < 0) rel_sample = 0;
    int64_t track_len = TrackSamples();
    if (track_len > 0 && rel_sample > track_len) {
        rel_sample = track_len;
    }

    int64_t target_abs = start_sample_ + rel_sample;
    if (target_abs > static_cast<int64_t>(LONG_MAX)) {
        return false;
    }

    if (end_sample_ > 0 && target_abs >= end_sample_) {
        delivered_samples_ = end_sample_ - start_sample_;
        skip_samples_ = 0;
        eof_ = true;
        return true;
    }

    auto* mh = static_cast<mpg123_handle*>(mh_);
    long landed = g_mpg123_api.fn_seek(mh, static_cast<long>(target_abs), SEEK_SET);
    if (landed < 0) {
        return false;
    }

    if (static_cast<int64_t>(landed) < target_abs) {
        skip_samples_ = target_abs - static_cast<int64_t>(landed);
        delivered_samples_ = rel_sample;
    } else {
        skip_samples_ = 0;
        delivered_samples_ = std::max<int64_t>(0, static_cast<int64_t>(landed) - start_sample_);
    }

    eof_ = (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_);
    return true;
}

int Mp3TrackDecoder::ReadPcm(uint8_t* dst, size_t max_bytes) {
    if (!mh_ || !dst || max_bytes == 0 || eof_) {
        return 0;
    }

    constexpr size_t kMaxReadBytes = 16u * 1024u * 1024u;
    if (max_bytes > kMaxReadBytes) {
        max_bytes = kMaxReadBytes;
    }

    size_t frame_bytes = static_cast<size_t>(channels_) * (output_bps_ / 8);
    if (frame_bytes == 0) {
        return -1;
    }

    auto* mh = static_cast<mpg123_handle*>(mh_);

    auto refresh_format = [&]() -> bool {
        long r = 0;
        int ch = 0, enc = 0;
        if (g_mpg123_api.fn_getformat(mh, &r, &ch, &enc) == kMpg123Ok && r > 0 && ch > 0) {
            sample_rate_ = static_cast<uint32_t>(r);
            channels_ = static_cast<uint32_t>(ch);
            output_bps_ = EncodingToBps(enc);
            frame_bytes = static_cast<size_t>(channels_) * (output_bps_ / 8);
            return frame_bytes > 0;
        }
        return frame_bytes > 0;
    };

    // Discard any leading samples if seek landed slightly before the exact target sample.
    if (skip_samples_ > 0) {
        uint8_t discard_buf[4096];
        int zero_reads = 0;
        while (skip_samples_ > 0) {
            const size_t max_discard_frames = sizeof(discard_buf) / frame_bytes;
            if (max_discard_frames == 0) {
                stream_eof_ = true;
                eof_ = true;
                return -1;
            }
            size_t chunk_frames = static_cast<size_t>(
                std::min<int64_t>(skip_samples_, static_cast<int64_t>(max_discard_frames)));
            size_t want = chunk_frames * frame_bytes;
            size_t got = 0;
            int rc = g_mpg123_api.fn_read(mh, discard_buf, want, &got);
            bool made_progress = false;
            if (got > 0) {
                int64_t discarded = static_cast<int64_t>(got / frame_bytes);
                if (discarded > 0) {
                    skip_samples_ = std::max<int64_t>(0, skip_samples_ - discarded);
                    zero_reads = 0;
                    made_progress = true;
                }
            }
            if (rc == kMpg123NewFormat) {
                if (!refresh_format()) {
                    stream_eof_ = true;
                    eof_ = true;
                    return -1;
                }
                if (!made_progress && ++zero_reads >= 8) {
                    stream_eof_ = true;
                    eof_ = true;
                    return 0;
                }
                continue;
            }
            if (made_progress) {
                continue;
            }
            if (rc == kMpg123Done) {
                skip_samples_ = 0;
                stream_eof_ = true;
                eof_ = true;
                return 0;
            }
            if (rc == kMpg123Ok || rc == kMpg123NeedMore) {
                if (++zero_reads >= 8) {
                    stream_eof_ = true;
                    eof_ = true;
                    return 0;
                }
                continue;
            }
            stream_eof_ = true;
            eof_ = true;
            return -1;
        }
    }

    auto compute_want_bytes = [&]() -> size_t {
        size_t want_frames = max_bytes / frame_bytes;
        if (end_sample_ > 0) {
            int64_t remaining_samples = end_sample_ - (start_sample_ + delivered_samples_);
            if (remaining_samples <= 0) {
                return 0;
            }
            if (static_cast<int64_t>(want_frames) > remaining_samples) {
                want_frames = static_cast<size_t>(remaining_samples);
            }
        }
        return want_frames * frame_bytes;
    };

    size_t want_bytes = compute_want_bytes();
    if (want_bytes == 0) {
        if (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_) {
            eof_ = true;
        }
        return 0;
    }

    for (int tries = 0; tries < 8; ++tries) {
        size_t got = 0;
        int rc = g_mpg123_api.fn_read(mh, dst, want_bytes, &got);
        if (got > 0) {
            delivered_samples_ += static_cast<int64_t>(got / frame_bytes);
            if (rc == kMpg123NewFormat) {
                refresh_format();
            }
            if (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_) {
                eof_ = true;
            }
            return static_cast<int>(got);
        }
        if (rc == kMpg123NewFormat) {
            if (!refresh_format()) {
                stream_eof_ = true;
                eof_ = true;
                return -1;
            }
            want_bytes = compute_want_bytes();
            if (want_bytes == 0) {
                if (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_) {
                    eof_ = true;
                }
                return 0;
            }
            continue;
        }
        if (rc == kMpg123Done) {
            stream_eof_ = true;
            eof_ = true;
            return 0;
        }
        if (rc != kMpg123Ok && rc != kMpg123NeedMore) {
            stream_eof_ = true;
            eof_ = true;
            return -1;
        }
    }

    stream_eof_ = true;
    eof_ = true;
    return 0;
}

} // namespace cuesheet
