#pragma once

#include <windows.h>

#include <cstdint>
#include <string>

namespace takplugin {

// Official TAK 2.3.3 SDK packed C ABI definitions (matches tak_deco_lib.h / tak_deco_lib.pas).
#pragma pack(push, 1)

constexpr int32_t kTakFalse = 0;
constexpr int32_t kTakTrue = 1;
constexpr int32_t kTakResOk = 0;

constexpr int32_t kTakCpuNone = 0x0000;
constexpr int32_t kTakCpuAny = 0x03FF;

constexpr int32_t kTakAudioDataTypePcm = 0;
constexpr int32_t kTakChannelNumMax = 16;

constexpr int32_t kTakSsdOptOpenWriteable = 0x00000001;
constexpr int32_t kTakSsdOptBufferInput = 0x00000002;
constexpr int32_t kTakSsdOptSequentialRead = 0x00000004;
constexpr int32_t kTakSsdOptSkipDamagedFrames = 0x00000008;
constexpr int32_t kTakSsdOptCheckMd5 = 0x00000010;

constexpr int32_t kTakResSsdMetaDataMissing = 1;
constexpr int32_t kTakResSsdMetaDataDamaged = 2;
constexpr int32_t kTakResSsdFrameDamaged = 3;
constexpr int32_t kTakResSsdFatalErrorFirst = 4;

constexpr int32_t kTakApeItemTypeText = 0;
constexpr int32_t kTakApeItemTypeBinary = 1;
constexpr int32_t kTakApeItemTypeExternal = 2;

struct TtakAudioFormat {
    int32_t DataType;
    int32_t SampleRate;
    int32_t SampleBits;
    int32_t ChannelNum;
    int32_t BlockSize;
};

struct TtakAudioFormatEx {
    int32_t DataType;
    int32_t SampleRate;
    int32_t SampleBits;
    int32_t ChannelNum;
    int32_t BlockSize;

    int32_t HasExtension;
    int32_t ValidBitsPerSample;
    int32_t HasSpeakerAssignment;
    uint8_t SpeakerAssignment[kTakChannelNumMax];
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

struct Ttak_str_StreamInfo_V22 {
    Ttak_str_EncoderInfo Encoder;
    Ttak_str_SizeInfo Sizes;
    TtakAudioFormatEx Audio;
};

struct Ttak_str_MetaEncoderInfo {
    int32_t Version;
    int32_t Preset;
    int32_t Evaluation;
};

struct TtakSSDDamageItem {
    int64_t SamplePosition;
    int64_t SampleSize;
};

typedef void(__cdecl* TSSDDamageCallback)(void* user, TtakSSDDamageItem* damage);

struct TtakSSDOptions {
    int32_t Cpu;
    int32_t Flags;
};

struct TtakSSDResult {
    int32_t OpenResult;
    int32_t SumResult;
    int64_t StreamSampleNum;
    int64_t ReadSampleNum;
    int64_t DamagedSampleNum;
    int32_t SkippedDataBlockNum;
};

struct TtakAPEv2ItemDesc {
    int32_t ItemType;
    uint32_t Flags;
    uint32_t KeySize;
    uint32_t ValueSize;
    int32_t ValueNum;
};

struct TtakAPEv2TagDesc {
    uint32_t Version;
    uint32_t Flags;
    int64_t StreamPos;
    int64_t TotSize;
};

struct TtakStreamIoInterface {
    int32_t(__cdecl* CanRead)(void* user);
    int32_t(__cdecl* CanWrite)(void* user);
    int32_t(__cdecl* CanSeek)(void* user);
    int32_t(__cdecl* Read)(void* user, void* buf, int32_t num, int32_t* read_num);
    int32_t(__cdecl* Write)(void* user, const void* buf, int32_t num);
    int32_t(__cdecl* Flush)(void* user);
    int32_t(__cdecl* Truncate)(void* user);
    int32_t(__cdecl* Seek)(void* user, int64_t pos);
    int32_t(__cdecl* GetLength)(void* user, int64_t* length);
};

#pragma pack(pop)

static_assert(sizeof(TtakAudioFormat) == 20, "TtakAudioFormat size");
static_assert(sizeof(TtakAudioFormatEx) == 48, "TtakAudioFormatEx size");
static_assert(sizeof(Ttak_str_StreamInfo) == 44, "Ttak_str_StreamInfo size");
static_assert(sizeof(Ttak_str_StreamInfo_V22) == 72, "Ttak_str_StreamInfo_V22 size");
static_assert(sizeof(Ttak_str_MetaEncoderInfo) == 12, "Ttak_str_MetaEncoderInfo size");
static_assert(sizeof(TtakSSDOptions) == 8, "TtakSSDOptions size");
static_assert(sizeof(TtakSSDResult) == 36, "TtakSSDResult size");
static_assert(sizeof(TtakAPEv2ItemDesc) == 20, "TtakAPEv2ItemDesc size");
static_assert(sizeof(TtakAPEv2TagDesc) == 24, "TtakAPEv2TagDesc size");

struct TakApiFunctions {
    HMODULE dll = nullptr;
    std::wstring dll_path;
    bool loaded = false;

    int32_t(__cdecl* get_library_version)(int32_t* ver, int32_t* compat) = nullptr;
    int32_t(__cdecl* get_codec_name)(int32_t codec, char* name, int32_t name_size) = nullptr;
    int32_t(__cdecl* get_speaker_mask)(TtakAudioFormatEx* fmt, uint32_t* mask) = nullptr;

    void*(__cdecl* ssd_create_from_stream)(const TtakStreamIoInterface* io, void* user,
                                           const TtakSSDOptions* opts, TSSDDamageCallback dmg_cb,
                                           void* cb_user) = nullptr;
    void(__cdecl* ssd_destroy)(void* dec) = nullptr;
    int32_t(__cdecl* ssd_valid)(void* dec) = nullptr;
    int32_t(__cdecl* ssd_state)(void* dec) = nullptr;
    int32_t(__cdecl* ssd_get_state_info)(void* dec, TtakSSDResult* info) = nullptr;
    int32_t(__cdecl* ssd_get_error_string)(int32_t err, char* str, int32_t str_size) = nullptr;
    int32_t(__cdecl* ssd_get_stream_info)(void* dec, Ttak_str_StreamInfo* info) = nullptr;
    int32_t(__cdecl* ssd_get_stream_info_v22)(void* dec, Ttak_str_StreamInfo_V22* info) = nullptr;
    int32_t(__cdecl* ssd_get_frame_size)(void* dec) = nullptr;
    int32_t(__cdecl* ssd_get_md5)(void* dec, uint8_t md5[16]) = nullptr;
    int32_t(__cdecl* ssd_get_encoder_info)(void* dec, Ttak_str_MetaEncoderInfo* info) = nullptr;
    int32_t(__cdecl* ssd_seek)(void* dec, int64_t sample_pos) = nullptr;
    int32_t(__cdecl* ssd_read_audio)(void* dec, void* samples, int32_t sample_num, int32_t* read_num) = nullptr;
    int64_t(__cdecl* ssd_get_read_pos)(void* dec) = nullptr;
    int32_t(__cdecl* ssd_get_cur_frame_bitrate)(void* dec) = nullptr;
    void*(__cdecl* ssd_get_apev2_tag)(void* dec) = nullptr;

    int32_t(__cdecl* ape_valid)(void* tag) = nullptr;
    int32_t(__cdecl* ape_state)(void* tag) = nullptr;
    int32_t(__cdecl* ape_get_desc)(void* tag, TtakAPEv2TagDesc* desc) = nullptr;
    int32_t(__cdecl* ape_get_item_num)(void* tag) = nullptr;
    int32_t(__cdecl* ape_get_index_of_key)(void* tag, const char* key, int32_t* idx) = nullptr;
    int32_t(__cdecl* ape_get_item_desc)(void* tag, int32_t idx, TtakAPEv2ItemDesc* desc) = nullptr;
    int32_t(__cdecl* ape_get_item_key)(void* tag, int32_t idx, char* key, int32_t max_size, int32_t* size) = nullptr;
    int32_t(__cdecl* ape_get_item_value)(void* tag, int32_t idx, void* val, int32_t max_size, int32_t* size) = nullptr;
};

// Loads tak_deco_lib.dll (matching architecture) once and caches the function table.
bool EnsureTakLibraryLoaded(const std::wstring& extra_search_dir = L"");

// Returns loaded function table (check .loaded before use).
const TakApiFunctions& GetTakApi();

// Win32 HANDLE-backed TtakStreamIoInterface (full Unicode path & shared read support).
const TtakStreamIoInterface* GetWin32TakStreamIo();

// Helper utilities
bool IsTakExtension(const std::wstring& path);
std::wstring FormatTakVersion(int32_t packed_ver);
std::wstring FormatTakPreset(int32_t preset, int32_t evaluation);
std::wstring FormatTakSpeakerMask(uint32_t mask, int channels);
std::wstring FormatMd5Hex(const uint8_t md5[16]);
std::wstring Utf8ToWide(const char* data, size_t len);
std::string WideToUtf8(const std::wstring& ws);

}  // namespace takplugin
