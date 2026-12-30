#include "tak_api.h"
#include "../src/text_encoding.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace takplugin {

namespace {

std::mutex g_api_mtx;
std::atomic<bool> g_api_ready{false};
TakApiFunctions g_api;

bool FileExistsW(const std::wstring& path) {
    if (path.empty()) return false;
    DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring GetDirOfPath(const std::wstring& path) {
    auto pos = path.find_last_of(L"\\/");
    return (pos == std::wstring::npos) ? L"" : path.substr(0, pos);
}

HMODULE TryLoadFromDir(const std::wstring& dir, std::wstring& out_path) {
    if (dir.empty()) return nullptr;
    std::wstring p = dir;
    if (p.back() != L'\\' && p.back() != L'/') p.push_back(L'\\');
    p += L"tak_deco_lib.dll";
    if (!FileExistsW(p)) return nullptr;
    HMODULE h = LoadLibraryW(p.c_str());
    if (h) out_path = p;
    return h;
}

HMODULE LoadTakDecoDll(const std::wstring& extra_dir, std::wstring& out_path, bool& out_loaded_by_us) {
    out_loaded_by_us = false;
    if (HMODULE h = GetModuleHandleW(L"tak_deco_lib.dll")) {
        wchar_t buf[MAX_PATH * 2] = {};
        if (GetModuleFileNameW(h, buf, _countof(buf)) > 0) out_path = buf;
        return h;
    }

    if (HMODULE h = TryLoadFromDir(extra_dir, out_path)) {
        out_loaded_by_us = true;
        return h;
    }

    // Plugin DLL directory (Plugins\tak_deco_lib.dll) and its parent (WACUP\tak_deco_lib.dll)
    HMODULE self_mod = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&LoadTakDecoDll), &self_mod) &&
        self_mod) {
        wchar_t mod_path[MAX_PATH * 2] = {};
        if (GetModuleFileNameW(self_mod, mod_path, _countof(mod_path)) > 0) {
            std::wstring mod_dir = GetDirOfPath(mod_path);
            if (HMODULE h = TryLoadFromDir(mod_dir, out_path)) {
                out_loaded_by_us = true;
                return h;
            }
            std::wstring parent_dir = GetDirOfPath(mod_dir);
            if (HMODULE h = TryLoadFromDir(parent_dir, out_path)) {
                out_loaded_by_us = true;
                return h;
            }
        }
    }

    // Host executable directory and its Plugins subdirectory
    wchar_t exe_path[MAX_PATH * 2] = {};
    if (GetModuleFileNameW(nullptr, exe_path, _countof(exe_path)) > 0) {
        std::wstring exe_dir = GetDirOfPath(exe_path);
        if (HMODULE h = TryLoadFromDir(exe_dir, out_path)) {
            out_loaded_by_us = true;
            return h;
        }
        if (HMODULE h = TryLoadFromDir(exe_dir + L"\\Plugins", out_path)) {
            out_loaded_by_us = true;
            return h;
        }
    }

    if (HMODULE h = LoadLibraryW(L"tak_deco_lib.dll")) {
        out_loaded_by_us = true;
        wchar_t buf[MAX_PATH * 2] = {};
        if (GetModuleFileNameW(h, buf, _countof(buf)) > 0) out_path = buf;
        return h;
    }
    return nullptr;
}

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
    if (!h || h == INVALID_HANDLE_VALUE || pos < 0) return kTakFalse;
    LARGE_INTEGER li = {};
    li.QuadPart = pos;
    return SetFilePointerEx(h, li, nullptr, FILE_BEGIN) ? kTakTrue : kTakFalse;
}

int32_t __cdecl IoGetLength(void* user, int64_t* length) {
    HANDLE h = static_cast<HANDLE>(user);
    if (!h || h == INVALID_HANDLE_VALUE || !length) return kTakFalse;
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(h, &sz)) {
        *length = 0;
        return kTakFalse;
    }
    *length = sz.QuadPart;
    return kTakTrue;
}

const TtakStreamIoInterface kWin32Io = {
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

template <typename Fn>
void LoadProc(HMODULE dll, const char* name, Fn& dst) {
    dst = reinterpret_cast<Fn>(GetProcAddress(dll, name));
}

}  // namespace

bool EnsureTakLibraryLoaded(const std::wstring& extra_search_dir) {
    if (g_api_ready.load(std::memory_order_acquire)) return true;

    std::lock_guard<std::mutex> lock(g_api_mtx);
    if (g_api_ready.load(std::memory_order_relaxed)) return true;

    std::wstring dll_path;
    bool loaded_by_us = false;
    HMODULE dll = LoadTakDecoDll(extra_search_dir, dll_path, loaded_by_us);
    if (!dll) return false;

    TakApiFunctions api;
    api.dll = dll;
    api.dll_path = std::move(dll_path);

    LoadProc(dll, "tak_GetLibraryVersion", api.get_library_version);
    LoadProc(dll, "tak_GetCodecName", api.get_codec_name);
    LoadProc(dll, "tak_GetWaveExtensibleSpeakerMask", api.get_speaker_mask);

    LoadProc(dll, "tak_SSD_Create_FromStream", api.ssd_create_from_stream);
    LoadProc(dll, "tak_SSD_Destroy", api.ssd_destroy);
    LoadProc(dll, "tak_SSD_Valid", api.ssd_valid);
    LoadProc(dll, "tak_SSD_State", api.ssd_state);
    LoadProc(dll, "tak_SSD_GetStateInfo", api.ssd_get_state_info);
    LoadProc(dll, "tak_SSD_GetErrorString", api.ssd_get_error_string);
    LoadProc(dll, "tak_SSD_GetStreamInfo", api.ssd_get_stream_info);
    LoadProc(dll, "tak_SSD_GetStreamInfo_V22", api.ssd_get_stream_info_v22);
    LoadProc(dll, "tak_SSD_GetFrameSize", api.ssd_get_frame_size);
    LoadProc(dll, "tak_SSD_GetMD5", api.ssd_get_md5);
    LoadProc(dll, "tak_SSD_GetEncoderInfo", api.ssd_get_encoder_info);
    LoadProc(dll, "tak_SSD_Seek", api.ssd_seek);
    LoadProc(dll, "tak_SSD_ReadAudio", api.ssd_read_audio);
    LoadProc(dll, "tak_SSD_GetReadPos", api.ssd_get_read_pos);
    LoadProc(dll, "tak_SSD_GetCurFrameBitRate", api.ssd_get_cur_frame_bitrate);
    LoadProc(dll, "tak_SSD_GetAPEv2Tag", api.ssd_get_apev2_tag);

    LoadProc(dll, "tak_APE_Valid", api.ape_valid);
    LoadProc(dll, "tak_APE_State", api.ape_state);
    LoadProc(dll, "tak_APE_GetDesc", api.ape_get_desc);
    LoadProc(dll, "tak_APE_GetItemNum", api.ape_get_item_num);
    LoadProc(dll, "tak_APE_GetIndexOfKey", api.ape_get_index_of_key);
    LoadProc(dll, "tak_APE_GetItemDesc", api.ape_get_item_desc);
    LoadProc(dll, "tak_APE_GetItemKey", api.ape_get_item_key);
    LoadProc(dll, "tak_APE_GetItemValue", api.ape_get_item_value);

    // Core SSD decoding functions are mandatory
    if (!api.ssd_create_from_stream || !api.ssd_destroy || !api.ssd_valid ||
        !api.ssd_get_stream_info || !api.ssd_seek || !api.ssd_read_audio) {
        if (loaded_by_us) {
            FreeLibrary(dll);
        }
        return false;
    }

    api.loaded = true;
    g_api = std::move(api);
    g_api_ready.store(true, std::memory_order_release);
    return true;
}

const TakApiFunctions& GetTakApi() {
    if (g_api_ready.load(std::memory_order_acquire)) {
        return g_api;
    }
    std::lock_guard<std::mutex> lock(g_api_mtx);
    if (g_api_ready.load(std::memory_order_relaxed)) {
        return g_api;
    }
    static const TakApiFunctions kEmptyApi;
    return kEmptyApi;
}

const TtakStreamIoInterface* GetWin32TakStreamIo() {
    return &kWin32Io;
}

bool IsTakExtension(const std::wstring& path) {
    auto dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = path.substr(dot + 1);
    for (wchar_t& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return ext == L"tak";
}

std::wstring FormatTakVersion(int32_t packed_ver) {
    int maj = (packed_ver >> 16) & 0xFF;
    int min = (packed_ver >> 8) & 0xFF;
    int pat = packed_ver & 0xFF;
    wchar_t buf[32];
    wsprintfW(buf, L"%d.%d.%d", maj, min, pat);
    return buf;
}

std::wstring FormatTakPreset(int32_t preset, int32_t evaluation) {
    const wchar_t* ev = L"";
    if (evaluation == 1) ev = L"e";
    else if (evaluation == 2) ev = L"m";

    const wchar_t* name = L"Custom";
    switch (preset) {
        case 0: name = L"Turbo"; break;
        case 1: name = L"Fast"; break;
        case 2: name = L"Normal"; break;
        case 3: name = L"High"; break;
        case 4: name = L"Extra"; break;
        case 5: name = L"Insane"; break;
        default: break;
    }
    wchar_t buf[64];
    _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"-p%d%ls (%ls)", preset, ev, name);
    return buf;
}

std::wstring FormatTakSpeakerMask(uint32_t mask, int channels) {
    if (channels == 1) return L"Mono";
    if (channels == 2 && (mask == 0 || mask == 0x3)) return L"Stereo";
    if (mask == 0) {
        wchar_t buf[32];
        wsprintfW(buf, L"%d ch", channels);
        return buf;
    }
    if (channels == 6 && (mask == 0x3F || mask == 0x60F)) return L"5.1 Surround";
    if (channels == 8 && (mask == 0x63F)) return L"7.1 Surround";
    if (channels == 4 && (mask == 0x33 || mask == 0x603)) return L"Quad";

    wchar_t buf[48];
    _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%d ch (mask 0x%X)", channels, mask);
    return buf;
}

std::wstring FormatMd5Hex(const uint8_t md5[16]) {
    static const wchar_t kHex[] = L"0123456789abcdef";
    std::wstring out;
    out.reserve(32);
    for (int i = 0; i < 16; ++i) {
        out.push_back(kHex[(md5[i] >> 4) & 0xF]);
        out.push_back(kHex[md5[i] & 0xF]);
    }
    return out;
}

std::wstring Utf8ToWide(const char* data, size_t len) {
    return wacup_text::DecodeTextSmart(data, len);
}

std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int len = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), &out[0], len, nullptr, nullptr);
    return out;
}

}  // namespace takplugin
