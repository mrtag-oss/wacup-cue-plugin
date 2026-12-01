#include "wacup_decoder.h"
#include "cue_parser.h"

#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#define UNICODE_INPUT_PLUGIN
#include "../sdk/Winamp/in2.h"

namespace cuesheet {

namespace {

HMODULE g_self_module = nullptr;

typedef In_Module* (__cdecl *GetInModule2Fn)();
typedef int (__cdecl *GetExtendedFileInfoWFn)(const wchar_t* fn, const char* data, wchar_t* dest, size_t destlen);
typedef intptr_t (__cdecl *ExtReadOpenWFn)(const wchar_t* fn, int* size, int* bps, int* nch, int* srate);
typedef intptr_t (__cdecl *ExtReadGetDataFn)(intptr_t handle, char* dest, size_t len, int* killswitch);
typedef int (__cdecl *ExtReadSetTimeFn)(intptr_t handle, int millisecs);
typedef void (__cdecl *ExtReadCloseFn)(intptr_t handle);

struct WacupPluginProcs {
    HMODULE hmod = nullptr;
    GetExtendedFileInfoWFn get_ext_info = nullptr;
    ExtReadOpenWFn ext_open = nullptr;
    ExtReadGetDataFn ext_getdata = nullptr;
    ExtReadSetTimeFn ext_settime = nullptr;
    ExtReadCloseFn ext_close = nullptr;
};

bool ExtensionMatchesFileExtensions(const char* ext_list, const std::string& target_ext_lower) {
    if (!ext_list || target_ext_lower.empty()) return false;

    const char* p = ext_list;
    while (*p) {
        // First string is semicolon-separated extensions (e.g. "APE;MAC" or "MP3;MP2;MP1")
        const char* seg = p;
        while (*seg) {
            const char* semi = seg;
            while (*semi && *semi != ';') ++semi;
            size_t len = static_cast<size_t>(semi - seg);
            if (len == target_ext_lower.size()) {
                bool match = true;
                for (size_t i = 0; i < len; ++i) {
                    char c = seg[i];
                    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                    if (c != target_ext_lower[i]) {
                        match = false;
                        break;
                    }
                }
                if (match) return true;
            }
            seg = (*semi == ';') ? (semi + 1) : semi;
        }
        // Skip extensions string
        p += std::strlen(p) + 1;
        if (!*p) break;
        // Skip description string
        p += std::strlen(p) + 1;
    }
    return false;
}

std::string WideToAsciiLower(const std::wstring& ws) {
    std::string out;
    out.reserve(ws.size());
    for (wchar_t ch : ws) {
        if (ch >= L'A' && ch <= L'Z') out.push_back(static_cast<char>(ch - L'A' + 'a'));
        else if (ch < 128) out.push_back(static_cast<char>(ch));
    }
    return out;
}

bool ShouldSkipPluginName(const wchar_t* name) {
    if (!name) return true;
    static const wchar_t* kSkip[] = {
        L"in_cuesheet.dll", L"in_cue.dll", L"in_zip.dll", L"in_text.dll",
        L"in_url.dll", L"in_capture.dll", L"in_cdda.dll", L"in_audio.dll"
    };
    for (const wchar_t* s : kSkip) {
        if (_wcsicmp(name, s) == 0) return true;
    }
    return false;
}

bool FindWacupPluginForFile(const std::wstring& path, WacupPluginProcs& out_procs) {
    out_procs = WacupPluginProcs{};
    std::string ext = WideToAsciiLower(GetFileExtensionLower(path));
    if (ext.empty() || ext == "cue") {
        return false;
    }

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, GetCurrentProcessId());
    if (snap == INVALID_HANDLE_VALUE) {
        return false;
    }

    MODULEENTRY32W me = {};
    me.dwSize = sizeof(me);
    bool found = false;

    if (Module32FirstW(snap, &me)) {
        do {
            if (me.hModule == g_self_module) continue;
            if (_wcsnicmp(me.szModule, L"in_", 3) != 0) continue;
            if (ShouldSkipPluginName(me.szModule)) continue;

            auto get_mod = reinterpret_cast<GetInModule2Fn>(GetProcAddress(me.hModule, "winampGetInModule2"));
            if (!get_mod) continue;

            In_Module* mod = get_mod();
            if (!mod || !mod->FileExtensions) continue;

            if (!ExtensionMatchesFileExtensions(mod->FileExtensions, ext)) {
                continue;
            }

            WacupPluginProcs procs;
            procs.hmod = me.hModule;
            procs.get_ext_info = reinterpret_cast<GetExtendedFileInfoWFn>(
                GetProcAddress(me.hModule, "winampGetExtendedFileInfoW"));
            procs.ext_open = reinterpret_cast<ExtReadOpenWFn>(
                GetProcAddress(me.hModule, "winampGetExtendedRead_openW"));
            procs.ext_getdata = reinterpret_cast<ExtReadGetDataFn>(
                GetProcAddress(me.hModule, "winampGetExtendedRead_getData"));
            procs.ext_settime = reinterpret_cast<ExtReadSetTimeFn>(
                GetProcAddress(me.hModule, "winampGetExtendedRead_setTime"));
            procs.ext_close = reinterpret_cast<ExtReadCloseFn>(
                GetProcAddress(me.hModule, "winampGetExtendedRead_close"));

            if (procs.ext_open && procs.ext_getdata && procs.ext_close) {
                out_procs = procs;
                found = true;
                break;
            }
            if (!out_procs.hmod && procs.get_ext_info) {
                out_procs = procs;
            }
        } while (Module32NextW(snap, &me));
    }

    CloseHandle(snap);
    return found || (out_procs.hmod != nullptr);
}

struct GenericProbeCacheEntry {
    uint64_t mtime = 0;
    uint64_t size = 0;
    AudioFormatInfo info;
};

std::mutex g_generic_probe_mutex;
std::unordered_map<std::wstring, GenericProbeCacheEntry> g_generic_probe_cache;

uint32_t ReadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t ReadLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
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

} // namespace

void SetSelfPluginModule(HMODULE hmod) {
    g_self_module = hmod;
}

bool ProbeWavFile(const std::wstring& path, AudioFormatInfo& out_info) {
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad) ||
        (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
        return false;
    }

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    uint8_t riff[12] = {};
    if (!ReadExactBytes(h, riff, 12) ||
        std::memcmp(riff, "RIFF", 4) != 0 ||
        std::memcmp(riff + 8, "WAVE", 4) != 0) {
        CloseHandle(h);
        return false;
    }

    AudioFormatInfo info;
    info.file_size = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    info.codec_name = L"WAV";

    bool got_fmt = false;
    bool got_data = false;
    uint32_t block_align = 0;
    uint32_t data_bytes = 0;

    for (int i = 0; i < 64; ++i) {
        uint8_t chdr[8] = {};
        if (!ReadExactBytes(h, chdr, 8)) break;
        uint32_t csize = ReadLE32(chdr + 4);

        if (std::memcmp(chdr, "fmt ", 4) == 0 && csize >= 16) {
            uint8_t fmt[16] = {};
            if (!ReadExactBytes(h, fmt, 16)) break;
            info.channels = ReadLE16(fmt + 2);
            info.sample_rate = ReadLE32(fmt + 4);
            block_align = ReadLE16(fmt + 12);
            info.bits_per_sample = ReadLE16(fmt + 14);
            got_fmt = true;
            if (csize > 16) {
                LARGE_INTEGER skip = {};
                skip.QuadPart = static_cast<LONGLONG>(csize - 16 + (csize & 1));
                SetFilePointerEx(h, skip, nullptr, FILE_CURRENT);
            }
        } else if (std::memcmp(chdr, "data", 4) == 0) {
            data_bytes = csize;
            got_data = true;
            break;
        } else {
            LARGE_INTEGER skip = {};
            skip.QuadPart = static_cast<LONGLONG>(csize + (csize & 1));
            if (!SetFilePointerEx(h, skip, nullptr, FILE_CURRENT)) break;
        }
    }

    CloseHandle(h);
    if (!got_fmt || !got_data || info.sample_rate == 0 || info.channels == 0 || block_align == 0) {
        return false;
    }

    info.total_samples = static_cast<int64_t>(data_bytes / block_align);
    info.duration_ms = SamplesToMs(info.total_samples, info.sample_rate);
    if (info.duration_ms > 0) {
        info.bitrate_kbps = static_cast<int>((info.file_size * 8ULL) / static_cast<uint64_t>(info.duration_ms));
    }
    out_info = info;
    return true;
}

bool QueryUnderlyingMetadata(const std::wstring& path, const char* key, std::wstring& out_val) {
    out_val.clear();
    WacupPluginProcs procs;
    if (!FindWacupPluginForFile(path, procs) || !procs.get_ext_info) {
        return false;
    }
    wchar_t buf[512] = {};
    if (procs.get_ext_info(path.c_str(), key, buf, 512) && buf[0] != 0) {
        out_val = buf;
        return true;
    }
    return false;
}

bool ProbeViaWacupPlugin(const std::wstring& path, AudioFormatInfo& out_info) {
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
        std::lock_guard<std::mutex> lock(g_generic_probe_mutex);
        auto it = g_generic_probe_cache.find(key);
        if (it != g_generic_probe_cache.end() && it->second.mtime == mtime && it->second.size == fsize) {
            out_info = it->second.info;
            return true;
        }
    }

    WacupPluginProcs procs;
    if (!FindWacupPluginForFile(path, procs)) {
        return false;
    }

    AudioFormatInfo info;
    info.file_size = fsize;
    std::wstring ext = GetFileExtensionLower(path);
    for (wchar_t& ch : ext) {
        if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
    }
    info.codec_name = ext;

    if (procs.get_ext_info) {
        wchar_t buf[128] = {};
        if (procs.get_ext_info(path.c_str(), "length", buf, 128) && buf[0]) {
            info.duration_ms = _wtoi64(buf);
        }
        buf[0] = 0;
        if (procs.get_ext_info(path.c_str(), "bitrate", buf, 128) && buf[0]) {
            info.bitrate_kbps = _wtoi(buf);
        }
        buf[0] = 0;
        if (procs.get_ext_info(path.c_str(), "srate", buf, 128) && buf[0]) {
            info.sample_rate = static_cast<uint32_t>(_wtoi(buf));
        }
        buf[0] = 0;
        if (procs.get_ext_info(path.c_str(), "nch", buf, 128) && buf[0]) {
            info.channels = static_cast<uint32_t>(_wtoi(buf));
        }
        buf[0] = 0;
        if (procs.get_ext_info(path.c_str(), "bps", buf, 128) && buf[0]) {
            info.bits_per_sample = static_cast<uint32_t>(_wtoi(buf));
        }
    }

    if ((info.duration_ms <= 0 || info.sample_rate == 0 || info.channels == 0) &&
        procs.ext_open && procs.ext_close) {
        int size = -1, bps = 0, nch = 0, srate = 0;
        intptr_t h = procs.ext_open(path.c_str(), &size, &bps, &nch, &srate);
        if (h) {
            if (srate > 0) info.sample_rate = static_cast<uint32_t>(srate);
            if (nch > 0) info.channels = static_cast<uint32_t>(nch);
            if (bps > 0) info.bits_per_sample = static_cast<uint32_t>(bps);
            if (size > 0 && info.sample_rate > 0 && info.channels > 0 && info.bits_per_sample > 0) {
                int64_t frame_bytes = static_cast<int64_t>(info.channels) * (info.bits_per_sample / 8);
                if (frame_bytes > 0) {
                    info.total_samples = static_cast<int64_t>(size) / frame_bytes;
                    if (info.duration_ms <= 0) {
                        info.duration_ms = SamplesToMs(info.total_samples, info.sample_rate);
                    }
                }
            }
            procs.ext_close(h);
        }
    }

    if (info.total_samples <= 0 && info.duration_ms > 0 && info.sample_rate > 0) {
        info.total_samples = MsToSamples(info.duration_ms, info.sample_rate);
    }
    if (info.bitrate_kbps <= 0 && info.duration_ms > 0) {
        info.bitrate_kbps = static_cast<int>((fsize * 8ULL) / static_cast<uint64_t>(info.duration_ms));
    }

    if (info.duration_ms <= 0 && info.sample_rate == 0) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_generic_probe_mutex);
        if (g_generic_probe_cache.size() > 128) {
            g_generic_probe_cache.clear();
        }
        g_generic_probe_cache[key] = GenericProbeCacheEntry{mtime, fsize, info};
    }

    out_info = info;
    return true;
}

WacupExtendedDecoder::WacupExtendedDecoder() = default;

WacupExtendedDecoder::~WacupExtendedDecoder() {
    Close();
}

bool WacupExtendedDecoder::Open(const std::wstring& path, int64_t start_frames, int64_t end_frames, int preferred_bps) {
    Close();

    WacupPluginProcs procs;
    if (!FindWacupPluginForFile(path, procs) || !procs.ext_open || !procs.ext_getdata || !procs.ext_close) {
        return false;
    }

    int size = -1;
    int bps = preferred_bps;
    int nch = 0;
    int srate = 0;

    intptr_t h = procs.ext_open(path.c_str(), &size, &bps, &nch, &srate);
    if (!h || srate <= 0 || nch <= 0 || bps <= 0) {
        if (h) procs.ext_close(h);
        return false;
    }

    fn_open_ = procs.ext_open;
    fn_getdata_ = procs.ext_getdata;
    fn_settime_ = procs.ext_settime;
    fn_close_ = procs.ext_close;
    handle_ = h;
    sample_rate_ = static_cast<uint32_t>(srate);
    channels_ = static_cast<uint32_t>(nch);
    bps_ = static_cast<uint32_t>(bps);
    delivered_samples_ = 0;
    eof_ = false;

    start_sample_ = CueFramesToSamples(start_frames, sample_rate_);
    end_sample_ = (end_frames >= 0) ? CueFramesToSamples(end_frames, sample_rate_) : 0;

    AudioFormatInfo info;
    if (ProbeViaWacupPlugin(path, info)) {
        bitrate_kbps_ = info.bitrate_kbps;
        if (end_sample_ <= 0 && info.total_samples > 0) {
            end_sample_ = info.total_samples;
        }
    }

    if (start_frames > 0) {
        if (!SeekToTrackMs(0)) {
            Close();
            return false;
        }
    }
    return true;
}

void WacupExtendedDecoder::Close() {
    if (handle_ && fn_close_) {
        fn_close_(handle_);
    }
    handle_ = 0;
    fn_open_ = nullptr;
    fn_getdata_ = nullptr;
    fn_settime_ = nullptr;
    fn_close_ = nullptr;
    delivered_samples_ = 0;
    eof_ = false;
}

bool WacupExtendedDecoder::SeekToTrackMs(int64_t rel_ms) {
    if (!handle_ || !fn_settime_) return false;
    if (rel_ms < 0) rel_ms = 0;
    int64_t start_ms = SamplesToMs(start_sample_, sample_rate_);
    int64_t abs_ms = start_ms + rel_ms;

    if (!fn_settime_(handle_, static_cast<int>(abs_ms))) {
        return false;
    }
    delivered_samples_ = MsToSamples(rel_ms, sample_rate_);
    eof_ = (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_);
    return true;
}

int WacupExtendedDecoder::ReadPcm(uint8_t* dst, size_t max_bytes, int* killswitch) {
    if (!handle_ || !fn_getdata_ || !dst || max_bytes == 0 || eof_) {
        return 0;
    }

    const size_t frame_bytes = static_cast<size_t>(channels_) * (bps_ / 8);
    if (frame_bytes == 0) return -1;

    size_t want_bytes = (max_bytes / frame_bytes) * frame_bytes;
    if (end_sample_ > 0) {
        int64_t remaining_samples = end_sample_ - (start_sample_ + delivered_samples_);
        if (remaining_samples <= 0) {
            eof_ = true;
            return 0;
        }
        int64_t remaining_bytes = remaining_samples * static_cast<int64_t>(frame_bytes);
        if (static_cast<int64_t>(want_bytes) > remaining_bytes) {
            want_bytes = static_cast<size_t>(remaining_bytes);
        }
    }

    if (want_bytes == 0) {
        eof_ = true;
        return 0;
    }

    int dummy_kill = 0;
    intptr_t got = fn_getdata_(handle_, reinterpret_cast<char*>(dst), want_bytes,
                               killswitch ? killswitch : &dummy_kill);
    if (got <= 0) {
        eof_ = true;
        return static_cast<int>(got);
    }

    delivered_samples_ += static_cast<int64_t>(got) / static_cast<int64_t>(frame_bytes);
    if (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_) {
        eof_ = true;
    }
    return static_cast<int>(got);
}

} // namespace cuesheet
