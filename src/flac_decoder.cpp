#include "flac_decoder.h"
#include "cue_parser.h"

#include <windows.h>
#include <algorithm>
#include <cstring>
#include <mutex>
#include <unordered_map>

namespace cuesheet {

namespace {

// Minimal libFLAC C ABI declarations matching libflac.dll (x86 __cdecl).
struct FLAC__StreamDecoder;

enum FLAC__StreamDecoderState {
    FLAC__STREAM_DECODER_SEARCH_FOR_METADATA = 0,
    FLAC__STREAM_DECODER_READ_METADATA = 1,
    FLAC__STREAM_DECODER_SEARCH_FOR_FRAME_SYNC = 2,
    FLAC__STREAM_DECODER_READ_FRAME = 3,
    FLAC__STREAM_DECODER_END_OF_STREAM = 4,
    FLAC__STREAM_DECODER_OGG_ERROR = 5,
    FLAC__STREAM_DECODER_SEEK_ERROR = 6,
    FLAC__STREAM_DECODER_ABORTED = 7,
    FLAC__STREAM_DECODER_MEMORY_ALLOCATION_ERROR = 8,
    FLAC__STREAM_DECODER_UNINITIALIZED = 9
};

enum FLAC__StreamDecoderInitStatus {
    FLAC__STREAM_DECODER_INIT_STATUS_OK = 0
};

enum FLAC__StreamDecoderReadStatus {
    FLAC__STREAM_DECODER_READ_STATUS_CONTINUE = 0,
    FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM = 1,
    FLAC__STREAM_DECODER_READ_STATUS_ABORT = 2
};

enum FLAC__StreamDecoderSeekStatus {
    FLAC__STREAM_DECODER_SEEK_STATUS_OK = 0,
    FLAC__STREAM_DECODER_SEEK_STATUS_ERROR = 1,
    FLAC__STREAM_DECODER_SEEK_STATUS_UNSUPPORTED = 2
};

enum FLAC__StreamDecoderTellStatus {
    FLAC__STREAM_DECODER_TELL_STATUS_OK = 0,
    FLAC__STREAM_DECODER_TELL_STATUS_ERROR = 1,
    FLAC__STREAM_DECODER_TELL_STATUS_UNSUPPORTED = 2
};

enum FLAC__StreamDecoderLengthStatus {
    FLAC__STREAM_DECODER_LENGTH_STATUS_OK = 0,
    FLAC__STREAM_DECODER_LENGTH_STATUS_ERROR = 1,
    FLAC__STREAM_DECODER_LENGTH_STATUS_UNSUPPORTED = 2
};

enum FLAC__StreamDecoderWriteStatus {
    FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE = 0,
    FLAC__STREAM_DECODER_WRITE_STATUS_ABORT = 1
};

enum FLAC__FrameNumberType {
    FLAC__FRAME_NUMBER_TYPE_FRAME_NUMBER = 0,
    FLAC__FRAME_NUMBER_TYPE_SAMPLE_NUMBER = 1
};

// FLAC__FrameHeader layout (identical in MSVC & MinGW/Clang on x86: union at offset 24 is 8-byte aligned).
struct FLAC__FrameHeader {
    uint32_t blocksize;          // offset 0
    uint32_t sample_rate;        // offset 4
    uint32_t channels;           // offset 8
    int channel_assignment;      // offset 12
    uint32_t bits_per_sample;    // offset 16
    int number_type;             // offset 20 (FLAC__FrameNumberType)
    union {
        uint32_t frame_number;
        uint64_t sample_number;
    } number;                    // offset 24
    uint8_t crc;                 // offset 32
};

struct FLAC__Frame {
    FLAC__FrameHeader header;
    // subframes & footer follow; we only access header
};

typedef FLAC__StreamDecoderReadStatus (__cdecl *FLAC__ReadCb)(
    const FLAC__StreamDecoder*, uint8_t*, size_t*, void*);
typedef FLAC__StreamDecoderSeekStatus (__cdecl *FLAC__SeekCb)(
    const FLAC__StreamDecoder*, uint64_t, void*);
typedef FLAC__StreamDecoderTellStatus (__cdecl *FLAC__TellCb)(
    const FLAC__StreamDecoder*, uint64_t*, void*);
typedef FLAC__StreamDecoderLengthStatus (__cdecl *FLAC__LengthCb)(
    const FLAC__StreamDecoder*, uint64_t*, void*);
typedef int (__cdecl *FLAC__EofCb)(
    const FLAC__StreamDecoder*, void*);
typedef FLAC__StreamDecoderWriteStatus (__cdecl *FLAC__WriteCb)(
    const FLAC__StreamDecoder*, const FLAC__Frame*, const int32_t* const*, void*);
typedef void (__cdecl *FLAC__MetadataCb)(
    const FLAC__StreamDecoder*, const void*, void*);
typedef void (__cdecl *FLAC__ErrorCb)(
    const FLAC__StreamDecoder*, int, void*);

struct LibFlacApi {
    HMODULE hmod = nullptr;
    FLAC__StreamDecoder* (__cdecl *decoder_new)() = nullptr;
    void (__cdecl *decoder_delete)(FLAC__StreamDecoder*) = nullptr;
    int (__cdecl *decoder_set_md5_checking)(FLAC__StreamDecoder*, int) = nullptr;
    FLAC__StreamDecoderInitStatus (__cdecl *decoder_init_stream)(
        FLAC__StreamDecoder*,
        FLAC__ReadCb, FLAC__SeekCb, FLAC__TellCb, FLAC__LengthCb, FLAC__EofCb,
        FLAC__WriteCb, FLAC__MetadataCb, FLAC__ErrorCb, void*) = nullptr;
    int (__cdecl *decoder_process_until_end_of_metadata)(FLAC__StreamDecoder*) = nullptr;
    int (__cdecl *decoder_process_single)(FLAC__StreamDecoder*) = nullptr;
    int (__cdecl *decoder_seek_absolute)(FLAC__StreamDecoder*, uint64_t) = nullptr;
    int (__cdecl *decoder_flush)(FLAC__StreamDecoder*) = nullptr;
    int (__cdecl *decoder_finish)(FLAC__StreamDecoder*) = nullptr;
    FLAC__StreamDecoderState (__cdecl *decoder_get_state)(const FLAC__StreamDecoder*) = nullptr;

    bool IsReady() const {
        return decoder_new && decoder_delete && decoder_init_stream &&
               decoder_process_until_end_of_metadata && decoder_process_single &&
               decoder_seek_absolute && decoder_flush && decoder_finish && decoder_get_state;
    }
};

std::mutex g_flac_api_mutex;
LibFlacApi g_flac_api;

struct FlacProbeCacheEntry {
    uint64_t mtime = 0;
    uint64_t size = 0;
    AudioFormatInfo info;
};

std::mutex g_flac_probe_mutex;
std::unordered_map<std::wstring, FlacProbeCacheEntry> g_flac_probe_cache;

uint32_t ReadBE24(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 16) |
           (static_cast<uint32_t>(p[1]) << 8) |
           static_cast<uint32_t>(p[2]);
}

bool ReadExact(HANDLE h, void* buf, DWORD len) {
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

bool EnsureLibFlacLoaded(const std::wstring& search_dir) {
    std::lock_guard<std::mutex> lock(g_flac_api_mutex);
    if (g_flac_api.IsReady()) {
        return true;
    }

    bool loaded_by_us = false;
    HMODULE h = GetModuleHandleW(L"libflac.dll");
    if (!h) {
        h = LoadLibraryW(L"libflac.dll");
        if (h) loaded_by_us = true;
    }
    if (!h && !search_dir.empty()) {
        std::wstring full = search_dir;
        if (!full.empty() && full.back() != L'\\' && full.back() != L'/') full += L'\\';
        full += L"libflac.dll";
        h = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (h) loaded_by_us = true;
    }
    if (!h) {
        // Try directory of host executable (WACUP root)
        wchar_t exe_path[MAX_PATH] = {};
        if (GetModuleFileNameW(nullptr, exe_path, MAX_PATH) > 0) {
            std::wstring dir = GetDirectoryOfPath(exe_path);
            std::wstring full = dir + L"\\libflac.dll";
            h = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (h) loaded_by_us = true;
        }
    }
    if (!h) {
        // Try parent of our own DLL (<WACUP>\Plugins\in_cuesheet.dll -> <WACUP>\libflac.dll)
        HMODULE self_mod = nullptr;
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(&EnsureLibFlacLoaded), &self_mod)) {
            wchar_t dll_path[MAX_PATH] = {};
            if (GetModuleFileNameW(self_mod, dll_path, MAX_PATH) > 0) {
                std::wstring parent = GetDirectoryOfPath(GetDirectoryOfPath(dll_path));
                std::wstring full = parent + L"\\libflac.dll";
                h = LoadLibraryExW(full.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
                if (h) loaded_by_us = true;
            }
        }
    }
    if (!h) {
        return false;
    }

    LibFlacApi api;
    api.hmod = h;
    api.decoder_new = reinterpret_cast<decltype(api.decoder_new)>(
        GetProcAddress(h, "FLAC__stream_decoder_new"));
    api.decoder_delete = reinterpret_cast<decltype(api.decoder_delete)>(
        GetProcAddress(h, "FLAC__stream_decoder_delete"));
    api.decoder_set_md5_checking = reinterpret_cast<decltype(api.decoder_set_md5_checking)>(
        GetProcAddress(h, "FLAC__stream_decoder_set_md5_checking"));
    api.decoder_init_stream = reinterpret_cast<decltype(api.decoder_init_stream)>(
        GetProcAddress(h, "FLAC__stream_decoder_init_stream"));
    api.decoder_process_until_end_of_metadata = reinterpret_cast<decltype(api.decoder_process_until_end_of_metadata)>(
        GetProcAddress(h, "FLAC__stream_decoder_process_until_end_of_metadata"));
    api.decoder_process_single = reinterpret_cast<decltype(api.decoder_process_single)>(
        GetProcAddress(h, "FLAC__stream_decoder_process_single"));
    api.decoder_seek_absolute = reinterpret_cast<decltype(api.decoder_seek_absolute)>(
        GetProcAddress(h, "FLAC__stream_decoder_seek_absolute"));
    api.decoder_flush = reinterpret_cast<decltype(api.decoder_flush)>(
        GetProcAddress(h, "FLAC__stream_decoder_flush"));
    api.decoder_finish = reinterpret_cast<decltype(api.decoder_finish)>(
        GetProcAddress(h, "FLAC__stream_decoder_finish"));
    api.decoder_get_state = reinterpret_cast<decltype(api.decoder_get_state)>(
        GetProcAddress(h, "FLAC__stream_decoder_get_state"));

    if (!api.IsReady()) {
        if (loaded_by_us) {
            FreeLibrary(h);
        }
        return false;
    }

    g_flac_api = api;
    return true;
}

bool ProbeFlacFile(const std::wstring& path, AudioFormatInfo& out_info) {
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
        std::lock_guard<std::mutex> lock(g_flac_probe_mutex);
        auto it = g_flac_probe_cache.find(key);
        if (it != g_flac_probe_cache.end() && it->second.mtime == mtime && it->second.size == fsize) {
            out_info = it->second.info;
            return true;
        }
    }

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    uint8_t magic[4] = {};
    if (!ReadExact(h, magic, 4)) {
        CloseHandle(h);
        return false;
    }

    // Handle optional prepended ID3v2 tag
    if (magic[0] == 'I' && magic[1] == 'D' && magic[2] == '3') {
        uint8_t id3_rest[6] = {};
        if (!ReadExact(h, id3_rest, 6)) {
            CloseHandle(h);
            return false;
        }
        uint32_t id3_size = ((static_cast<uint32_t>(id3_rest[2] & 0x7F)) << 21) |
                            ((static_cast<uint32_t>(id3_rest[3] & 0x7F)) << 14) |
                            ((static_cast<uint32_t>(id3_rest[4] & 0x7F)) << 7) |
                            (static_cast<uint32_t>(id3_rest[5] & 0x7F));
        // Byte 5 of the 10-byte ID3v2 header is id3_rest[1]; bit 0x10 indicates a 10-byte ID3v2.4 footer.
        uint64_t skip_bytes = static_cast<uint64_t>(id3_size) + ((id3_rest[1] & 0x10u) ? 10ULL : 0ULL);
        LARGE_INTEGER skip = {};
        skip.QuadPart = static_cast<LONGLONG>(skip_bytes);
        if (!SetFilePointerEx(h, skip, nullptr, FILE_CURRENT) || !ReadExact(h, magic, 4)) {
            CloseHandle(h);
            return false;
        }
    }

    if (std::memcmp(magic, "fLaC", 4) != 0) {
        CloseHandle(h);
        return false;
    }

    bool found_streaminfo = false;
    AudioFormatInfo info;
    info.file_size = fsize;
    info.codec_name = L"FLAC";

    for (int block_idx = 0; block_idx < 128; ++block_idx) {
        uint8_t hdr[4] = {};
        if (!ReadExact(h, hdr, 4)) {
            break;
        }
        bool is_last = (hdr[0] & 0x80) != 0;
        uint8_t block_type = hdr[0] & 0x7F;
        uint32_t block_len = ReadBE24(hdr + 1);

        if (block_type == 0 && block_len >= 34) {
            uint8_t si[34] = {};
            if (!ReadExact(h, si, 34)) {
                break;
            }
            info.min_blocksize = (static_cast<uint32_t>(si[0]) << 8) | si[1];
            info.max_blocksize = (static_cast<uint32_t>(si[2]) << 8) | si[3];
            // Bytes 10..17 hold 64-bit big-endian bitfield:
            //   [20 bits sample_rate][3 bits channels-1][5 bits bps-1][36 bits total_samples]
            uint64_t bits = 0;
            for (int i = 10; i < 18; ++i) {
                bits = (bits << 8) | si[i];
            }
            info.sample_rate = static_cast<uint32_t>((bits >> 44) & 0xFFFFFULL);
            info.channels = static_cast<uint32_t>(((bits >> 41) & 0x7ULL) + 1);
            info.bits_per_sample = static_cast<uint32_t>(((bits >> 36) & 0x1FULL) + 1);
            info.total_samples = static_cast<int64_t>(bits & 0xFFFFFFFFFULL);

            if (info.sample_rate > 0 && info.total_samples > 0) {
                info.duration_ms = SamplesToMs(info.total_samples, info.sample_rate);
                if (info.duration_ms > 0) {
                    info.bitrate_kbps = static_cast<int>((fsize * 8ULL) / static_cast<uint64_t>(info.duration_ms));
                }
            }
            found_streaminfo = (info.sample_rate > 0 && info.channels > 0 && info.bits_per_sample > 0);
            break;
        } else {
            LARGE_INTEGER skip = {};
            skip.QuadPart = static_cast<LONGLONG>(block_len);
            if (!SetFilePointerEx(h, skip, nullptr, FILE_CURRENT)) {
                break;
            }
        }
        if (is_last) {
            break;
        }
    }

    CloseHandle(h);
    if (!found_streaminfo) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_flac_probe_mutex);
        if (g_flac_probe_cache.size() > 128) {
            g_flac_probe_cache.clear();
        }
        g_flac_probe_cache[key] = FlacProbeCacheEntry{mtime, fsize, info};
    }

    out_info = info;
    return true;
}

struct FlacTrackDecoder::ImplCallbacks {
    static FLAC__StreamDecoderReadStatus __cdecl Read(
        const FLAC__StreamDecoder*, uint8_t* buffer, size_t* bytes, void* client_data) {
        auto* self = static_cast<FlacTrackDecoder*>(client_data);
        if (!self || !self->file_handle_ || *bytes == 0) {
            return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
        }
        DWORD to_read = static_cast<DWORD>(std::min<size_t>(*bytes, 65536));
        DWORD got = 0;
        if (!ReadFile(static_cast<HANDLE>(self->file_handle_), buffer, to_read, &got, nullptr)) {
            *bytes = 0;
            return FLAC__STREAM_DECODER_READ_STATUS_ABORT;
        }
        *bytes = static_cast<size_t>(got);
        return (got == 0) ? FLAC__STREAM_DECODER_READ_STATUS_END_OF_STREAM
                          : FLAC__STREAM_DECODER_READ_STATUS_CONTINUE;
    }

    static FLAC__StreamDecoderSeekStatus __cdecl Seek(
        const FLAC__StreamDecoder*, uint64_t offset, void* client_data) {
        auto* self = static_cast<FlacTrackDecoder*>(client_data);
        if (!self || !self->file_handle_) {
            return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
        }
        LARGE_INTEGER li = {};
        li.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(static_cast<HANDLE>(self->file_handle_), li, nullptr, FILE_BEGIN)) {
            return FLAC__STREAM_DECODER_SEEK_STATUS_ERROR;
        }
        return FLAC__STREAM_DECODER_SEEK_STATUS_OK;
    }

    static FLAC__StreamDecoderTellStatus __cdecl Tell(
        const FLAC__StreamDecoder*, uint64_t* offset, void* client_data) {
        auto* self = static_cast<FlacTrackDecoder*>(client_data);
        if (!self || !self->file_handle_) {
            return FLAC__STREAM_DECODER_TELL_STATUS_ERROR;
        }
        LARGE_INTEGER zero = {}, cur = {};
        if (!SetFilePointerEx(static_cast<HANDLE>(self->file_handle_), zero, &cur, FILE_CURRENT)) {
            return FLAC__STREAM_DECODER_TELL_STATUS_ERROR;
        }
        *offset = static_cast<uint64_t>(cur.QuadPart);
        return FLAC__STREAM_DECODER_TELL_STATUS_OK;
    }

    static FLAC__StreamDecoderLengthStatus __cdecl Length(
        const FLAC__StreamDecoder*, uint64_t* length, void* client_data) {
        auto* self = static_cast<FlacTrackDecoder*>(client_data);
        if (!self) {
            return FLAC__STREAM_DECODER_LENGTH_STATUS_ERROR;
        }
        *length = self->file_size_;
        return FLAC__STREAM_DECODER_LENGTH_STATUS_OK;
    }

    static int __cdecl Eof(const FLAC__StreamDecoder*, void* client_data) {
        auto* self = static_cast<FlacTrackDecoder*>(client_data);
        if (!self || !self->file_handle_) {
            return 1;
        }
        LARGE_INTEGER zero = {}, cur = {};
        if (!SetFilePointerEx(static_cast<HANDLE>(self->file_handle_), zero, &cur, FILE_CURRENT)) {
            return 1;
        }
        return (static_cast<uint64_t>(cur.QuadPart) >= self->file_size_) ? 1 : 0;
    }

    static FLAC__StreamDecoderWriteStatus __cdecl Write(
        const FLAC__StreamDecoder*, const FLAC__Frame* frame, const int32_t* const* buffer, void* client_data) {
        auto* self = static_cast<FlacTrackDecoder*>(client_data);
        if (!self || !frame || !buffer) {
            return FLAC__STREAM_DECODER_WRITE_STATUS_ABORT;
        }
        self->AppendFramePcm(frame, buffer);
        return FLAC__STREAM_DECODER_WRITE_STATUS_CONTINUE;
    }

    static void __cdecl Metadata(const FLAC__StreamDecoder*, const void*, void*) {
        // Metadata already read quickly and ABI-safely via ProbeFlacFile.
    }

    static void __cdecl Error(const FLAC__StreamDecoder*, int, void* client_data) {
        auto* self = static_cast<FlacTrackDecoder*>(client_data);
        if (self) {
            self->error_ = true;
        }
    }
};

FlacTrackDecoder::FlacTrackDecoder() = default;

FlacTrackDecoder::~FlacTrackDecoder() {
    Close();
}

void FlacTrackDecoder::ClearFifo() {
    pcm_fifo_.clear();
    pcm_fifo_pos_ = 0;
}

bool FlacTrackDecoder::Open(const std::wstring& path, int64_t start_sample, int64_t end_sample, int preferred_bps) {
    Close();

    if (!EnsureLibFlacLoaded()) {
        return false;
    }

    AudioFormatInfo info;
    if (!ProbeFlacFile(path, info)) {
        return false;
    }

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }

    FLAC__StreamDecoder* dec = g_flac_api.decoder_new();
    if (!dec) {
        CloseHandle(h);
        return false;
    }

    if (g_flac_api.decoder_set_md5_checking) {
        g_flac_api.decoder_set_md5_checking(dec, 0);
    }

    file_handle_ = h;
    decoder_ = dec;
    file_size_ = info.file_size;
    sample_rate_ = info.sample_rate;
    channels_ = info.channels;
    native_bps_ = info.bits_per_sample;
    min_blocksize_ = info.min_blocksize;
    total_file_samples_ = info.total_samples;
    bitrate_kbps_ = info.bitrate_kbps;

    if (preferred_bps == 16) {
        output_bps_ = 16;
    } else if (preferred_bps == 24) {
        output_bps_ = 24;
    } else {
        output_bps_ = (native_bps_ > 16) ? 24 : 16;
    }

    start_sample_ = std::max<int64_t>(0, start_sample);
    if (end_sample < 0 || (total_file_samples_ > 0 && end_sample > total_file_samples_)) {
        end_sample_ = total_file_samples_;
    } else {
        end_sample_ = end_sample;
    }
    if (end_sample_ < start_sample_) {
        end_sample_ = start_sample_;
    }

    clip_min_sample_ = start_sample_;
    delivered_samples_ = 0;
    eof_ = (start_sample_ >= end_sample_ && total_file_samples_ > 0);
    stream_eof_ = false;
    error_ = false;
    ClearFifo();

    FLAC__StreamDecoderInitStatus st = g_flac_api.decoder_init_stream(
        dec,
        &ImplCallbacks::Read,
        &ImplCallbacks::Seek,
        &ImplCallbacks::Tell,
        &ImplCallbacks::Length,
        &ImplCallbacks::Eof,
        &ImplCallbacks::Write,
        &ImplCallbacks::Metadata,
        &ImplCallbacks::Error,
        this);

    if (st != FLAC__STREAM_DECODER_INIT_STATUS_OK) {
        Close();
        return false;
    }

    if (!g_flac_api.decoder_process_until_end_of_metadata(dec)) {
        Close();
        return false;
    }

    if (start_sample_ > 0 && !eof_) {
        if (!g_flac_api.decoder_seek_absolute(dec, static_cast<uint64_t>(start_sample_))) {
            Close();
            return false;
        }
    }

    return true;
}

void FlacTrackDecoder::Close() {
    if (decoder_) {
        auto* dec = static_cast<FLAC__StreamDecoder*>(decoder_);
        if (g_flac_api.decoder_finish) {
            g_flac_api.decoder_finish(dec);
        }
        if (g_flac_api.decoder_delete) {
            g_flac_api.decoder_delete(dec);
        }
        decoder_ = nullptr;
    }
    if (file_handle_) {
        CloseHandle(static_cast<HANDLE>(file_handle_));
        file_handle_ = nullptr;
    }
    ClearFifo();
    eof_ = false;
    stream_eof_ = false;
    error_ = false;
}

bool FlacTrackDecoder::ContinueToRange(int64_t new_start_sample, int64_t new_end_sample) {
    if (!decoder_ || error_ || end_sample_ <= 0 || delivered_samples_ <= 0) {
        return false;
    }
    if ((start_sample_ + delivered_samples_) != end_sample_ || new_start_sample != end_sample_) {
        return false;
    }
    if (stream_eof_ && pcm_fifo_pos_ >= pcm_fifo_.size()) {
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
    eof_ = (start_sample_ >= end_sample_ && total_file_samples_ > 0);
    return true;
}

bool FlacTrackDecoder::SeekToTrackSample(int64_t rel_sample) {
    if (!decoder_) return false;
    int64_t max_rel = TrackSamples();
    if (rel_sample < 0) rel_sample = 0;
    if (max_rel > 0 && rel_sample > max_rel) rel_sample = max_rel;

    int64_t abs_target = start_sample_ + rel_sample;
    if (end_sample_ > 0 && abs_target >= end_sample_) {
        ClearFifo();
        clip_min_sample_ = abs_target;
        delivered_samples_ = rel_sample;
        stream_eof_ = false;
        eof_ = true;
        error_ = false;
        return true;
    }

    const int64_t prev_clip_min = clip_min_sample_;
    ClearFifo();
    clip_min_sample_ = abs_target;
    error_ = false;

    auto* dec = static_cast<FLAC__StreamDecoder*>(decoder_);
    FLAC__StreamDecoderState st = g_flac_api.decoder_get_state(dec);
    if (st == FLAC__STREAM_DECODER_SEEK_ERROR || st == FLAC__STREAM_DECODER_END_OF_STREAM) {
        g_flac_api.decoder_flush(dec);
    }

    if (!g_flac_api.decoder_seek_absolute(dec, static_cast<uint64_t>(abs_target))) {
        g_flac_api.decoder_flush(dec);
        if (!g_flac_api.decoder_seek_absolute(dec, static_cast<uint64_t>(abs_target))) {
            ClearFifo();
            clip_min_sample_ = prev_clip_min;
            return false;
        }
    }

    delivered_samples_ = rel_sample;
    stream_eof_ = false;
    eof_ = false;
    return true;
}

void FlacTrackDecoder::AppendFramePcm(const void* frame_ptr, const int32_t* const* buffers) {
    const auto* frame = static_cast<const FLAC__Frame*>(frame_ptr);
    const uint32_t blocksize = frame->header.blocksize;
    const uint32_t nch = frame->header.channels;
    const uint32_t src_bps = frame->header.bits_per_sample;
    if (blocksize == 0 || nch == 0 || nch > 8 || nch != channels_ || src_bps < 4 || src_bps > 32) {
        return;
    }
    for (uint32_t ch = 0; ch < nch; ++ch) {
        if (!buffers[ch]) {
            return;
        }
    }

    int64_t frame_start = 0;
    if (frame->header.number_type == FLAC__FRAME_NUMBER_TYPE_SAMPLE_NUMBER) {
        frame_start = static_cast<int64_t>(frame->header.number.sample_number);
    } else {
        const uint32_t fixed_bs = (min_blocksize_ > 0) ? min_blocksize_ : blocksize;
        frame_start = static_cast<int64_t>(frame->header.number.frame_number) * static_cast<int64_t>(fixed_bs);
    }
    int64_t frame_end = frame_start + static_cast<int64_t>(blocksize);

    int64_t keep_start = std::max(frame_start, clip_min_sample_);
    int64_t keep_end = frame_end;

    if (keep_start >= keep_end) {
        return;
    }

    const uint32_t i_start = static_cast<uint32_t>(keep_start - frame_start);
    const uint32_t i_end = static_cast<uint32_t>(keep_end - frame_start);
    const uint32_t count = i_end - i_start;

    // Compact FIFO if partially consumed
    if (pcm_fifo_pos_ > 0) {
        if (pcm_fifo_pos_ >= pcm_fifo_.size()) {
            pcm_fifo_.clear();
            pcm_fifo_pos_ = 0;
        } else if (pcm_fifo_pos_ > 65536) {
            pcm_fifo_.erase(pcm_fifo_.begin(), pcm_fifo_.begin() + static_cast<ptrdiff_t>(pcm_fifo_pos_));
            pcm_fifo_pos_ = 0;
        }
    }

    const size_t bytes_per_sample = output_bps_ / 8;
    const size_t add_bytes = static_cast<size_t>(count) * nch * bytes_per_sample;
    const size_t old_size = pcm_fifo_.size();
    pcm_fifo_.resize(old_size + add_bytes);
    uint8_t* out = pcm_fifo_.data() + old_size;

    if (output_bps_ == 16) {
        for (uint32_t i = i_start; i < i_end; ++i) {
            for (uint32_t ch = 0; ch < nch; ++ch) {
                int64_t s = static_cast<int64_t>(buffers[ch][i]);
                if (src_bps < 16) {
                    s *= (1LL << (16 - src_bps));
                } else if (src_bps > 16) {
                    s >>= (src_bps - 16);
                }
                if (s > 32767) s = 32767;
                if (s < -32768) s = -32768;
                uint16_t v = static_cast<uint16_t>(static_cast<int16_t>(s));
                out[0] = static_cast<uint8_t>(v & 0xFFu);
                out[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
                out += 2;
            }
        }
    } else {
        // 24-bit signed little-endian PCM
        for (uint32_t i = i_start; i < i_end; ++i) {
            for (uint32_t ch = 0; ch < nch; ++ch) {
                int64_t s = static_cast<int64_t>(buffers[ch][i]);
                if (src_bps < 24) {
                    s *= (1LL << (24 - src_bps));
                } else if (src_bps > 24) {
                    s >>= (src_bps - 24);
                }
                if (s > 8388607) s = 8388607;
                if (s < -8388608) s = -8388608;
                uint32_t v = static_cast<uint32_t>(static_cast<int32_t>(s));
                out[0] = static_cast<uint8_t>(v & 0xFFu);
                out[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
                out[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
                out += 3;
            }
        }
    }

    // Advance clip_min_sample_ so duplicate frames can never repeat samples.
    // Trailing samples past end_sample_ stay in pcm_fifo_ for zero-seek gapless continuation.
    clip_min_sample_ = keep_end;
}

int FlacTrackDecoder::ReadPcm(uint8_t* dst, size_t max_bytes) {
    if (!decoder_ || !dst || max_bytes == 0 || eof_) {
        return 0;
    }

    constexpr size_t kMaxReadBytes = 16u * 1024u * 1024u;
    if (max_bytes > kMaxReadBytes) {
        max_bytes = kMaxReadBytes;
    }

    const size_t frame_bytes = static_cast<size_t>(channels_) * (output_bps_ / 8);
    if (frame_bytes == 0) return -1;
    size_t want_frames = max_bytes / frame_bytes;
    if (want_frames == 0) return 0;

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
    max_bytes = want_frames * frame_bytes;

    auto* dec = static_cast<FLAC__StreamDecoder*>(decoder_);
    while ((pcm_fifo_.size() - pcm_fifo_pos_) < max_bytes && !stream_eof_) {
        error_ = false;
        int ok = g_flac_api.decoder_process_single(dec);
        FLAC__StreamDecoderState st = g_flac_api.decoder_get_state(dec);
        if (!ok || st == FLAC__STREAM_DECODER_END_OF_STREAM ||
            st == FLAC__STREAM_DECODER_ABORTED ||
            st == FLAC__STREAM_DECODER_MEMORY_ALLOCATION_ERROR) {
            stream_eof_ = true;
            break;
        }
    }

    size_t avail = pcm_fifo_.size() - pcm_fifo_pos_;
    size_t to_copy = std::min(avail, max_bytes);
    to_copy = (to_copy / frame_bytes) * frame_bytes;

    if (to_copy > 0) {
        std::memcpy(dst, pcm_fifo_.data() + pcm_fifo_pos_, to_copy);
        pcm_fifo_pos_ += to_copy;
        delivered_samples_ += static_cast<int64_t>(to_copy / frame_bytes);
        if (pcm_fifo_pos_ >= pcm_fifo_.size()) {
            pcm_fifo_.clear();
            pcm_fifo_pos_ = 0;
        }
    }

    if (end_sample_ > 0 && (start_sample_ + delivered_samples_) >= end_sample_) {
        eof_ = true;
    } else if (to_copy == 0 && stream_eof_) {
        eof_ = true;
    }
    return static_cast<int>(to_copy);
}

} // namespace cuesheet
