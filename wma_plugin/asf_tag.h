#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace wmaplugin {

struct AsfCoverArtInfo {
    bool present = false;
    std::wstring mime_type;
    std::wstring format_name;
    std::wstring description;
    size_t image_bytes = 0;
};

struct AsfTagItem {
    std::wstring name;
    std::wstring value;
    uint16_t data_type = 0;  // 0=Unicode, 1=Binary, 2=BOOL, 3=DWORD, 4=QWORD, 5=WORD
};

struct AsfTagCollection {
    bool has_header = false;
    bool has_tags = false;
    bool has_audio_stream = false;
    bool is_lossless = false;
    bool is_vbr = false;

    uint16_t format_tag = 0;          // 0x0161=WMA v8, 0x0162=WMA Pro, 0x0163=WMA Lossless, 0x000A=WMA Voice
    std::wstring codec_name;
    int sample_rate = 0;
    int channels = 0;
    int bits_per_sample = 16;
    int avg_bitrate_kbps = 0;
    int duration_ms = 0;
    uint64_t file_size = 0;

    // Content Description Object fields
    std::wstring content_title;
    std::wstring content_author;
    std::wstring content_copyright;
    std::wstring content_description;
    std::wstring content_rating;

    // Extended Content Description + Header Extension Metadata items
    std::vector<AsfTagItem> items;
    AsfCoverArtInfo cover_art;

    std::wstring FindAttr(const wchar_t* name) const;
    bool QueryExtendedField(const char* winamp_field, std::wstring& out_val) const;
};

std::string WideToUtf8(const std::wstring& ws);
std::wstring Utf8ToWide(const char* s, size_t len);

// Fast pure-C++ ASF header parser (File Properties, Stream Properties, Content Description,
// Extended Content Description, and Header Extension Metadata/Metadata Library objects).
bool ReadAsfHeaderAndTags(const std::wstring& path, AsfTagCollection& out_tags);

// Writes standard WMA metadata updates safely via Windows Shell IPropertyStore (GPS_READWRITE).
bool WriteWmaPropertyUpdates(const std::wstring& path,
                             const std::vector<std::pair<std::string, std::wstring>>& updates);

const wchar_t* FormatWmaCodecName(uint16_t format_tag);

}  // namespace wmaplugin
