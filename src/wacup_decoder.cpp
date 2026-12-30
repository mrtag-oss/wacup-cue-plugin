#include "wacup_decoder.h"
#include "cue_parser.h"
#include "debug_log.h"

#include <windows.h>
#include <tlhelp32.h>
#include <algorithm>
#include <cstdint>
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
typedef intptr_t (__cdecl *ExtReadOpenWFn)(const wchar_t* fn, intptr_t* size, int* bps, int* nch, int* srate);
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

bool ExtensionMatchesFileExtensionsA(const char* ext_list, const std::string& target_ext_lower) {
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

bool ExtensionMatchesFileExtensionsW(const wchar_t* ext_list, const std::wstring& target_ext_lower) {
    if (!ext_list || target_ext_lower.empty()) return false;

    const wchar_t* p = ext_list;
    while (*p) {
        // WACUP IN_VER_WACUP (0xFF000102) plugins store FileExtensions as UTF-16LE pairs:
        // L"OGG;OGA\0Ogg Vorbis Audio\0\0"
        const wchar_t* seg = p;
        while (*seg) {
            const wchar_t* semi = seg;
            while (*semi && *semi != L';') ++semi;
            size_t len = static_cast<size_t>(semi - seg);
            if (len == target_ext_lower.size()) {
                bool match = true;
                for (size_t i = 0; i < len; ++i) {
                    wchar_t c = seg[i];
                    if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
                    if (c != target_ext_lower[i]) {
                        match = false;
                        break;
                    }
                }
                if (match) return true;
            }
            seg = (*semi == L';') ? (semi + 1) : semi;
        }
        p += wcslen(p) + 1;
        if (!*p) break;
        p += wcslen(p) + 1;
    }
    return false;
}

bool LooksLikeUtf16AsciiExtList(const char* ext_list) {
    if (!ext_list) return false;
    if ((reinterpret_cast<uintptr_t>(ext_list) & 1u) != 0) return false;
    const auto* b = reinterpret_cast<const unsigned char*>(ext_list);
    // Verify bounded UTF-16LE ASCII pairs [c0, 0, c1, 0] step-by-step before ever calling wcslen,
    // so narrow ANSI strings ("APE\0...", "A\0Desc\0\0", "\0") never cause out-of-bounds wide reads.
    if (b[0] == 0 || b[0] >= 0x80) return false;
    if (b[1] != 0) return false;
    if (b[2] == 0 || b[2] >= 0x80) return false;
    if (b[3] != 0) return false;
    return true;
}

bool ExtensionMatchesModule(const In_Module* mod, const std::wstring& ext_w, const std::string& ext_a) {
    if (!mod || !mod->FileExtensions || mod->FileExtensions[0] == '\0') return false;
    const bool is_utf16_ascii = LooksLikeUtf16AsciiExtList(mod->FileExtensions);
    // WACUP 0xFF000102+ input plugins use UTF-16LE FileExtensions; older Winamp plugins (0x100/0x101) use ANSI char*.
    const int ver_low = (mod->version & 0xFFFF);
    if (ver_low >= 0x102) {
        if (is_utf16_ascii) {
            return ExtensionMatchesFileExtensionsW(reinterpret_cast<const wchar_t*>(mod->FileExtensions), ext_w);
        }
        // Fallback in case a 0x102 plugin stores narrow ANSI FileExtensions
        return ExtensionMatchesFileExtensionsA(mod->FileExtensions, ext_a);
    }
    if (ExtensionMatchesFileExtensionsA(mod->FileExtensions, ext_a)) {
        return true;
    }
    if (is_utf16_ascii) {
        return ExtensionMatchesFileExtensionsW(reinterpret_cast<const wchar_t*>(mod->FileExtensions), ext_w);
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

bool ExtractPluginProcs(HMODULE hmod, WacupPluginProcs& out_procs) {
    WacupPluginProcs procs;
    procs.hmod = hmod;
    procs.get_ext_info = reinterpret_cast<GetExtendedFileInfoWFn>(
        GetProcAddress(hmod, "winampGetExtendedFileInfoW"));
    procs.ext_open = reinterpret_cast<ExtReadOpenWFn>(
        GetProcAddress(hmod, "winampGetExtendedRead_openW"));
    procs.ext_getdata = reinterpret_cast<ExtReadGetDataFn>(
        GetProcAddress(hmod, "winampGetExtendedRead_getData"));
    procs.ext_settime = reinterpret_cast<ExtReadSetTimeFn>(
        GetProcAddress(hmod, "winampGetExtendedRead_setTime"));
    procs.ext_close = reinterpret_cast<ExtReadCloseFn>(
        GetProcAddress(hmod, "winampGetExtendedRead_close"));

    if (procs.ext_open && procs.ext_getdata && procs.ext_close) {
        out_procs = procs;
        return true;
    }
    if (!out_procs.hmod && procs.get_ext_info) {
        out_procs = procs;
    }
    return false;
}

const wchar_t* GuessBundledWacupPluginForExt(const std::string& ext) {
    // WACUP defers populating mod->FileExtensions on its bundled 0xFF000102 input plug-ins
    // until shortly after startup even though the DLLs are already loaded in memory.
    // Match known bundled WACUP plug-in names via GetModuleHandleW as a fast startup fallback.
    if (ext == "wv" || ext == "wvc") return L"in_wv.dll";
    if (ext == "ape" || ext == "mac") return L"in_ape.dll";
    if (ext == "m4a" || ext == "mp4" || ext == "m4b" || ext == "aac" || ext == "alac" || ext == "3gp") return L"in_mp4.dll";
    if (ext == "wma" || ext == "asf") return L"in_what.dll";
    if (ext == "wav" || ext == "wave" || ext == "aif" || ext == "aiff" || ext == "au" || ext == "snd" || ext == "caf" || ext == "w64" || ext == "rf64") return L"in_wave.dll";
    if (ext == "mpc" || ext == "mp+" || ext == "mpp") return L"in_mpc.dll";
    if (ext == "shn") return L"in_shnobi.dll";
    if (ext == "dsf" || ext == "dff") return L"in_dsd.dll";
    if (ext == "flac" || ext == "fla") return L"in_flac.dll";
    if (ext == "ogg" || ext == "oga") return L"in_vorbis.dll";
    if (ext == "opus") return L"in_magnumopus.dll";
    if (ext == "tta") return L"in_tta.dll";
    if (ext == "mka" || ext == "mkv" || ext == "webm") return L"in_webmkv.dll";
    return nullptr;
}

bool ScanLoadedWacupPlugin(const std::wstring& ext_w, const std::string& ext, WacupPluginProcs& out_procs) {
    out_procs = WacupPluginProcs{};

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

            if (!ExtensionMatchesModule(mod, ext_w, ext)) {
                continue;
            }

            if (ExtractPluginProcs(me.hModule, out_procs)) {
                found = true;
                DebugLog(L"FindWacupPluginForFile('.%ls') -> %ls (ver=0x%08X)",
                         ext_w.c_str(), me.szModule, static_cast<unsigned>(mod->version));
                break;
            }
        } while (Module32NextW(snap, &me));
    }

    CloseHandle(snap);
    if (found || out_procs.hmod != nullptr) {
        return true;
    }

    // Fallback for already-loaded bundled WACUP plugins whose FileExtensions list
    // has not been lazily populated yet during early startup / restart.
    const wchar_t* known_dll = GuessBundledWacupPluginForExt(ext);
    if (known_dll) {
        HMODULE hmod = GetModuleHandleW(known_dll);
        if (hmod && hmod != g_self_module) {
            if (ExtractPluginProcs(hmod, out_procs) || out_procs.hmod != nullptr) {
                DebugLog(L"FindWacupPluginForFile('.%ls') -> %ls (early-startup loaded match)",
                         ext_w.c_str(), known_dll);
                return true;
            }
        }
    }

    return false;
}

bool FindWacupPluginForFile(const std::wstring& path, WacupPluginProcs& out_procs) {
    out_procs = WacupPluginProcs{};
    std::wstring ext_w = GetFileExtensionLower(path);
    std::string ext = WideToAsciiLower(ext_w);
    if (ext.empty() || ext == "cue") {
        return false;
    }

    return ScanLoadedWacupPlugin(ext_w, ext, out_procs);
}

struct GenericProbeCacheEntry {
    uint64_t mtime = 0;
    uint64_t size = 0;
    AudioFormatInfo info;
};

std::mutex g_generic_probe_mutex;
std::unordered_map<std::wstring, GenericProbeCacheEntry> g_generic_probe_cache;

} // namespace

void SetSelfPluginModule(HMODULE hmod) {
    g_self_module = hmod;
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
        intptr_t size = -1;
        int bps = 16, nch = 0, srate = 0;
        intptr_t h = procs.ext_open(path.c_str(), &size, &bps, &nch, &srate);
        if (h) {
            if (srate > 0) info.sample_rate = static_cast<uint32_t>(srate);
            if (nch > 0) info.channels = static_cast<uint32_t>(nch);
            if (bps > 0) info.bits_per_sample = static_cast<uint32_t>(bps);
            if (size > 0 && info.sample_rate > 0 && info.channels > 0 &&
                info.bits_per_sample >= 8 && (info.bits_per_sample % 8) == 0) {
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

    intptr_t size = -1;
    int bps = (preferred_bps > 0) ? preferred_bps : 16;
    int nch = 0;
    int srate = 0;

    intptr_t h = procs.ext_open(path.c_str(), &size, &bps, &nch, &srate);
    if (!h || srate <= 0 || nch <= 0 || bps < 8 || (bps % 8) != 0) {
        if (h) procs.ext_close(h);
        return false;
    }

    fn_open_ = procs.ext_open;
    fn_getdata_ = procs.ext_getdata;
    fn_settime_ = procs.ext_settime;
    fn_close_ = procs.ext_close;
    handle_ = h;
    path_ = path;
    preferred_bps_ = (preferred_bps > 0) ? preferred_bps : 16;
    sample_rate_ = static_cast<uint32_t>(srate);
    channels_ = static_cast<uint32_t>(nch);
    bps_ = static_cast<uint32_t>(bps);
    cur_abs_sample_ = 0;
    delivered_samples_ = 0;
    need_initial_skip_ = false;
    eof_ = false;
    stream_eof_ = false;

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
        int64_t abs_ms = SamplesToMs(start_sample_, sample_rate_);
        int r = 0;
        if (fn_settime_) {
            r = fn_settime_(handle_, static_cast<int>(abs_ms));
            if (!r) {
                r = fn_settime_(handle_, static_cast<int>(abs_ms));
            }
        }
        if (r) {
            cur_abs_sample_ = start_sample_;
            delivered_samples_ = 0;
            eof_ = (end_sample_ > 0 && cur_abs_sample_ >= end_sample_);
        } else {
            // Plugin's setTime is a stub (e.g. in_ape.dll, in_mpc.dll, in_shnobi.dll):
            // defer decode-and-skip to the first ReadPcm() on the decode/worker thread
            // so Play() never freezes WACUP's UI thread and Stop()/killswitch cancels immediately.
            need_initial_skip_ = true;
        }
    }
    return true;
}

void WacupExtendedDecoder::Close() {
    if (handle_ && fn_close_) {
        fn_close_(handle_);
    }
    handle_ = 0;
    path_.clear();
    preferred_bps_ = 16;
    fn_open_ = nullptr;
    fn_getdata_ = nullptr;
    fn_settime_ = nullptr;
    fn_close_ = nullptr;
    cur_abs_sample_ = 0;
    delivered_samples_ = 0;
    need_initial_skip_ = false;
    eof_ = false;
    stream_eof_ = false;
}

bool WacupExtendedDecoder::ContinueToRange(int64_t new_start_frames, int64_t new_end_frames) {
    if (!handle_ || stream_eof_ || need_initial_skip_ || end_sample_ <= 0 || delivered_samples_ <= 0 || sample_rate_ == 0) {
        return false;
    }
    int64_t new_start = CueFramesToSamples(new_start_frames, sample_rate_);
    if (cur_abs_sample_ != end_sample_ || new_start != end_sample_) {
        return false;
    }

    int64_t new_end = (new_end_frames >= 0) ? CueFramesToSamples(new_end_frames, sample_rate_) : 0;
    if (new_end <= 0 && !path_.empty()) {
        AudioFormatInfo info;
        if (ProbeViaWacupPlugin(path_, info) && info.total_samples > 0) {
            new_end = info.total_samples;
        }
    }

    start_sample_ = new_start;
    end_sample_ = new_end;
    delivered_samples_ = 0;
    eof_ = (end_sample_ > 0 && cur_abs_sample_ >= end_sample_);
    return true;
}

bool WacupExtendedDecoder::SkipForwardTo(int64_t target_abs, int* killswitch) {
    const size_t frame_bytes = static_cast<size_t>(channels_) * (bps_ / 8);
    if (frame_bytes == 0) return false;

    std::vector<char> skip_buf(262144 - (262144 % frame_bytes));
    int dummy_kill = 0;
    int* kptr = killswitch ? killswitch : &dummy_kill;
    while (cur_abs_sample_ < target_abs) {
        if (*kptr) {
            return false;
        }
        int64_t rem_samples = target_abs - cur_abs_sample_;
        int64_t rem_bytes = rem_samples * static_cast<int64_t>(frame_bytes);
        size_t want = static_cast<size_t>(std::min<int64_t>(rem_bytes, static_cast<int64_t>(skip_buf.size())));
        intptr_t got = fn_getdata_(handle_, skip_buf.data(), want, kptr);
        if (*kptr) {
            return false;
        }
        if (got <= 0) {
            stream_eof_ = true;
            eof_ = true;
            delivered_samples_ = std::max<int64_t>(0, cur_abs_sample_ - start_sample_);
            return true;
        }
        int64_t frames_skipped = static_cast<int64_t>(got) / static_cast<int64_t>(frame_bytes);
        if (frames_skipped <= 0) {
            stream_eof_ = true;
            eof_ = true;
            delivered_samples_ = std::max<int64_t>(0, cur_abs_sample_ - start_sample_);
            break;
        }
        cur_abs_sample_ += frames_skipped;
    }
    return true;
}

bool WacupExtendedDecoder::SeekToTrackMs(int64_t rel_ms, int* killswitch) {
    if (!handle_ || !fn_getdata_) return false;
    if (rel_ms < 0) rel_ms = 0;
    int64_t rel_samples = MsToSamples(rel_ms, sample_rate_);
    int64_t target_abs = start_sample_ + rel_samples;
    int64_t abs_ms = SamplesToMs(target_abs, sample_rate_);
    need_initial_skip_ = false;

    if (fn_settime_) {
        int r = fn_settime_(handle_, static_cast<int>(abs_ms));
        if (!r) {
            // DirectShow/WMF-based plugins (e.g. WACUP's in_what.dll for WMA) can return 0 on the first
            // SetPositions call while actively streaming after getData, then succeed immediately on retry.
            r = fn_settime_(handle_, static_cast<int>(abs_ms));
        }
        if (r) {
            cur_abs_sample_ = target_abs;
            delivered_samples_ = rel_samples;
            stream_eof_ = false;
            eof_ = (end_sample_ > 0 && cur_abs_sample_ >= end_sample_);
            return true;
        }
    }

    // Fallback for WACUP plugins whose winampGetExtendedRead_setTime is a stub returning 0
    // (e.g. in_ape.dll, in_mpc.dll, in_shnobi.dll): reopen if seeking backward, then decode-and-skip forward.
    if (target_abs < cur_abs_sample_) {
        if (!fn_open_ || !fn_close_ || path_.empty()) return false;
        fn_close_(handle_);
        handle_ = 0;
        intptr_t sz = -1;
        int b = preferred_bps_, nc = 0, sr = 0;
        handle_ = fn_open_(path_.c_str(), &sz, &b, &nc, &sr);
        if (!handle_ || sr <= 0 || nc <= 0 || b < 8 || (b % 8) != 0) {
            if (handle_) {
                fn_close_(handle_);
                handle_ = 0;
            }
            return false;
        }
        cur_abs_sample_ = 0;
        stream_eof_ = false;
        eof_ = false;
    }

    if (!SkipForwardTo(target_abs, killswitch)) {
        return false;
    }

    if (!eof_) {
        delivered_samples_ = rel_samples;
        eof_ = (end_sample_ > 0 && cur_abs_sample_ >= end_sample_);
    }
    return true;
}

int WacupExtendedDecoder::ReadPcm(uint8_t* dst, size_t max_bytes, int* killswitch) {
    if (!handle_ || !fn_getdata_ || !dst || max_bytes == 0 || eof_) {
        return 0;
    }

    constexpr size_t kMaxReadBytes = 16u * 1024u * 1024u;
    if (max_bytes > kMaxReadBytes) {
        max_bytes = kMaxReadBytes;
    }

    if (need_initial_skip_) {
        if (!SkipForwardTo(start_sample_, killswitch)) {
            return 0;
        }
        need_initial_skip_ = false;
        delivered_samples_ = 0;
        if (eof_ || (end_sample_ > 0 && cur_abs_sample_ >= end_sample_)) {
            eof_ = true;
            return 0;
        }
    }

    const size_t frame_bytes = static_cast<size_t>(channels_) * (bps_ / 8);
    if (frame_bytes == 0) return -1;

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

    int dummy_kill = 0;
    intptr_t got = fn_getdata_(handle_, reinterpret_cast<char*>(dst), want_bytes,
                               killswitch ? killswitch : &dummy_kill);
    if (got <= 0) {
        stream_eof_ = true;
        eof_ = true;
        return static_cast<int>(got);
    }

    int64_t frames_got = static_cast<int64_t>(got) / static_cast<int64_t>(frame_bytes);
    cur_abs_sample_ += frames_got;
    delivered_samples_ += frames_got;
    if (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_) {
        eof_ = true;
    }
    return static_cast<int>(got);
}

} // namespace cuesheet
