#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace takplugin {

struct ApeTagItem {
    std::string key;                 // UTF-8 / ASCII key (original casing preserved)
    int32_t item_type = 0;           // 0 = UTF-8 text, 1 = binary, 2 = external
    uint32_t flags = 0;              // Raw APEv2 item flags
    std::vector<uint8_t> raw_value;  // Exact raw value bytes
    std::wstring text_value;         // Decoded wide text (for text/external items)
};

struct ApeCoverArtInfo {
    bool present = false;
    std::string item_key;
    std::wstring description;
    std::wstring format_name;  // JPEG, PNG, GIF, BMP, WebP, or Binary
    size_t image_bytes = 0;
};

struct ApeTagCollection {
    bool has_tag = false;
    uint32_t version = 2000;
    int64_t stream_pos = -1;
    int64_t total_size = 0;
    std::vector<ApeTagItem> items;
    ApeCoverArtInfo cover_art;

    // Case-insensitive lookup of text value by APEv2 key.
    std::wstring FindText(const char* key) const;

    // Lookup mapped Winamp/WACUP ExtendedFileInfoW field name (e.g. "title", "artist",
    // "album", "albumartist", "track", "tracks", "disc", "discs", "year", "genre",
    // "comment", "replaygain_track_gain", etc.).
    bool QueryExtendedField(const char* winamp_field, std::wstring& out_val) const;
};

// Reads APEv2 tags from an already-open TAK decoder via official tak_SSD_GetAPEv2Tag API.
bool ReadApeV2FromTakDecoder(void* ssd, ApeTagCollection& out_tags);

// Reads APEv2 tags directly from the tail of a TAK file on disk (used by writer & fallback).
bool ReadApeV2FromFile(const std::wstring& path, ApeTagCollection& out_tags);

// Applies pending Winamp/WACUP field updates (winamp_field -> value; empty value removes key)
// and writes a spec-compliant APEv2 header+items+footer back to the TAK file, preserving
// all untouched items (including binary Cover Art, ReplayGain, Cuesheet) and trailing ID3v1.
bool WriteApeV2UpdatesToFile(const std::wstring& path,
                             const std::vector<std::pair<std::string, std::wstring>>& winamp_updates);

// Maps a Winamp/WACUP metadata field name to canonical APEv2 item key.
std::string MapWinampFieldToApeKey(const char* winamp_field);

}  // namespace takplugin
