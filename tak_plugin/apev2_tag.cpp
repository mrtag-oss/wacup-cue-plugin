#include "apev2_tag.h"
#include "tak_api.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstring>

namespace takplugin {

namespace {

constexpr char kApePreamble[8] = {'A', 'P', 'E', 'T', 'A', 'G', 'E', 'X'};
constexpr uint32_t kApeFlagHasHeader = 0x80000000u;
constexpr uint32_t kApeFlagIsHeader = 0x20000000u;
constexpr uint32_t kApeFlagTypeMask = 0x00000006u;

inline uint32_t ReadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline void WriteLE32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

bool EqualsNoCaseAscii(const std::string& a, const char* b) {
    if (!b) return false;
    size_t blen = std::strlen(b);
    if (a.size() != blen) return false;
    for (size_t i = 0; i < blen; ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool StartsWithNoCaseAscii(const std::string& a, const char* prefix) {
    size_t plen = std::strlen(prefix);
    if (a.size() < plen) return false;
    for (size_t i = 0; i < plen; ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

std::wstring DecodeApeTextBytes(const uint8_t* data, size_t len) {
    if (!data || len == 0) return {};
    // APEv2 multi-value text items separate entries with NUL (0x00); join with "; "
    std::wstring result;
    size_t start = 0;
    while (start < len) {
        size_t end = start;
        while (end < len && data[end] != 0) ++end;
        if (end > start) {
            std::wstring part = Utf8ToWide(reinterpret_cast<const char*>(data + start), end - start);
            if (!part.empty()) {
                if (!result.empty()) result += L"; ";
                result += part;
            }
        }
        start = end + 1;
    }
    return result;
}

std::wstring DetectImageFormatName(const uint8_t* img, size_t len) {
    if (len >= 3 && img[0] == 0xFF && img[1] == 0xD8 && img[2] == 0xFF) return L"JPEG";
    if (len >= 8 && img[0] == 0x89 && img[1] == 'P' && img[2] == 'N' && img[3] == 'G') return L"PNG";
    if (len >= 6 && (std::memcmp(img, "GIF87a", 6) == 0 || std::memcmp(img, "GIF89a", 6) == 0)) return L"GIF";
    if (len >= 2 && img[0] == 'B' && img[1] == 'M') return L"BMP";
    if (len >= 12 && std::memcmp(img, "RIFF", 4) == 0 && std::memcmp(img + 8, "WEBP", 4) == 0) return L"WebP";
    return L"Binary";
}

void PopulateCoverArtInfo(ApeTagCollection& tags) {
    tags.cover_art = ApeCoverArtInfo{};
    const ApeTagItem* best = nullptr;
    for (const auto& it : tags.items) {
        if (it.item_type != kTakApeItemTypeBinary) continue;
        if (!StartsWithNoCaseAscii(it.key, "Cover Art")) continue;
        if (!best || EqualsNoCaseAscii(it.key, "Cover Art (Front)")) {
            best = &it;
            if (EqualsNoCaseAscii(it.key, "Cover Art (Front)")) break;
        }
    }
    if (!best || best->raw_value.empty()) return;

    // APEv2 binary cover art format: <UTF-8 description>\0<raw image bytes>
    const uint8_t* p = best->raw_value.data();
    size_t n = best->raw_value.size();
    size_t nul = 0;
    while (nul < n && p[nul] != 0) ++nul;
    if (nul + 1 < n) {
        tags.cover_art.present = true;
        tags.cover_art.item_key = best->key;
        tags.cover_art.description = Utf8ToWide(reinterpret_cast<const char*>(p), nul);
        tags.cover_art.image_bytes = n - (nul + 1);
        tags.cover_art.format_name = DetectImageFormatName(p + nul + 1, tags.cover_art.image_bytes);
    } else {
        tags.cover_art.present = true;
        tags.cover_art.item_key = best->key;
        tags.cover_art.image_bytes = n;
        tags.cover_art.format_name = DetectImageFormatName(p, n);
    }
}

void SplitSlashPair(const std::wstring& val, std::wstring& first, std::wstring& second) {
    auto pos = val.find(L'/');
    if (pos == std::wstring::npos) {
        first = val;
        second.clear();
    } else {
        first = val.substr(0, pos);
        second = val.substr(pos + 1);
    }
    auto trim = [](std::wstring& s) {
        size_t a = 0;
        while (a < s.size() && (s[a] == L' ' || s[a] == L'\t')) ++a;
        size_t b = s.size();
        while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t')) --b;
        s = s.substr(a, b - a);
    };
    trim(first);
    trim(second);
}

bool ReadExactAt(HANDLE h, int64_t offset, void* buf, DWORD len) {
    LARGE_INTEGER li = {};
    li.QuadPart = offset;
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    DWORD total = 0;
    while (total < len) {
        DWORD got = 0;
        if (!ReadFile(h, static_cast<uint8_t*>(buf) + total, len - total, &got, nullptr) || got == 0) {
            return false;
        }
        total += got;
    }
    return true;
}

bool WriteExactAt(HANDLE h, int64_t offset, const void* buf, DWORD len) {
    LARGE_INTEGER li = {};
    li.QuadPart = offset;
    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) return false;
    DWORD total = 0;
    while (total < len) {
        DWORD wr = 0;
        if (!WriteFile(h, static_cast<const uint8_t*>(buf) + total, len - total, &wr, nullptr) || wr == 0) {
            return false;
        }
        total += wr;
    }
    return true;
}

struct DiskApeLocation {
    bool found = false;
    bool unsupported_or_malformed = false;
    bool has_id3v1 = false;
    uint8_t id3v1[128] = {};
    int64_t file_size = 0;
    int64_t tag_start = 0;      // First byte of APEv2 (header if present, else items)
    int64_t tag_end = 0;        // Byte right after APEv2 footer (= file_size or file_size - 128)
    uint32_t version = 2000;
    uint32_t items_size = 0;    // Bytes of item entries only (excluding header & footer)
    uint32_t item_count = 0;
    int64_t items_offset = 0;
};

bool LocateApeV2OnHandle(HANDLE h, DiskApeLocation& loc) {
    loc = DiskApeLocation{};
    LARGE_INTEGER fsz = {};
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < 4) return false;
    loc.file_size = fsz.QuadPart;

    int64_t search_end = loc.file_size;
    if (loc.file_size >= 128) {
        uint8_t tail128[128] = {};
        if (ReadExactAt(h, loc.file_size - 128, tail128, 128) &&
            tail128[0] == 'T' && tail128[1] == 'A' && tail128[2] == 'G') {
            loc.has_id3v1 = true;
            std::memcpy(loc.id3v1, tail128, 128);
            search_end = loc.file_size - 128;
        }
    }

    loc.tag_start = search_end;
    loc.tag_end = search_end;

    if (search_end < 32) return true;  // Valid file without APEv2

    uint8_t footer[32] = {};
    if (!ReadExactAt(h, search_end - 32, footer, 32)) return false;
    if (std::memcmp(footer, kApePreamble, 8) != 0) {
        return true;  // No APEv2 footer at end
    }

    uint32_t ver = ReadLE32(footer + 8);
    uint32_t tag_sz = ReadLE32(footer + 12);    // Items + footer (32), excludes header
    uint32_t item_cnt = ReadLE32(footer + 16);
    uint32_t flags = ReadLE32(footer + 20);

    if ((ver != 1000 && ver != 2000) || tag_sz < 32 || tag_sz > (16u * 1024u * 1024u) ||
        item_cnt > 1024 || (flags & kApeFlagIsHeader) != 0) {
        loc.unsupported_or_malformed = true;
        return true;  // Oversized or malformed APEv2 footer; do not silently append duplicate tag
    }

    int64_t items_off = search_end - static_cast<int64_t>(tag_sz);
    if (items_off < 4) {
        loc.unsupported_or_malformed = true;
        return true;  // Would collide with "tBaK" magic
    }

    int64_t start_off = items_off;
    if ((flags & kApeFlagHasHeader) != 0 && items_off >= 36) {
        uint8_t hdr[32] = {};
        if (ReadExactAt(h, items_off - 32, hdr, 32) &&
            std::memcmp(hdr, kApePreamble, 8) == 0) {
            start_off = items_off - 32;
        }
    }

    loc.found = true;
    loc.version = ver;
    loc.tag_start = start_off;
    loc.tag_end = search_end;
    loc.items_offset = items_off;
    loc.items_size = tag_sz - 32;
    loc.item_count = item_cnt;
    return true;
}

bool ParseApeItemsFromBuffer(const uint8_t* data, size_t size, uint32_t item_count,
                             std::vector<ApeTagItem>& out_items) {
    out_items.clear();
    size_t pos = 0;
    for (uint32_t i = 0; i < item_count && pos + 8 <= size; ++i) {
        uint32_t val_size = ReadLE32(data + pos);
        uint32_t item_flags = ReadLE32(data + pos + 4);
        pos += 8;

        size_t key_start = pos;
        while (pos < size && data[pos] != 0) ++pos;
        if (pos >= size) return false;
        std::string key(reinterpret_cast<const char*>(data + key_start), pos - key_start);
        ++pos;  // skip NUL terminator

        if (val_size > size - pos) return false;
        ApeTagItem item;
        item.key = std::move(key);
        item.flags = item_flags;
        item.item_type = static_cast<int32_t>((item_flags & kApeFlagTypeMask) >> 1);
        item.raw_value.assign(data + pos, data + pos + val_size);
        if (item.item_type == kTakApeItemTypeText || item.item_type == kTakApeItemTypeExternal) {
            item.text_value = DecodeApeTextBytes(item.raw_value.data(), item.raw_value.size());
        }
        out_items.push_back(std::move(item));
        pos += val_size;
    }
    return true;
}

std::vector<uint8_t> SerializeApeV2Tag(const std::vector<ApeTagItem>& items) {
    if (items.empty()) return {};

    std::vector<uint8_t> body;
    uint32_t count = 0;
    for (const auto& it : items) {
        if (it.key.size() < 2 || it.key.size() > 255) continue;
        // Validate printable ASCII 0x20..0x7E per APEv2 spec
        bool valid_key = true;
        for (char c : it.key) {
            unsigned char uc = static_cast<unsigned char>(c);
            if (uc < 0x20 || uc > 0x7E) {
                valid_key = false;
                break;
            }
        }
        if (!valid_key) continue;

        size_t base = body.size();
        body.resize(base + 8 + it.key.size() + 1 + it.raw_value.size());
        WriteLE32(body.data() + base, static_cast<uint32_t>(it.raw_value.size()));
        WriteLE32(body.data() + base + 4, it.flags);
        std::memcpy(body.data() + base + 8, it.key.data(), it.key.size());
        body[base + 8 + it.key.size()] = 0;
        if (!it.raw_value.empty()) {
            std::memcpy(body.data() + base + 8 + it.key.size() + 1, it.raw_value.data(), it.raw_value.size());
        }
        ++count;
    }

    if (count == 0) return {};

    uint32_t tag_size = static_cast<uint32_t>(body.size() + 32);  // Items + Footer
    std::vector<uint8_t> out(32 + body.size() + 32, 0);

    // Header (32 bytes)
    std::memcpy(out.data(), kApePreamble, 8);
    WriteLE32(out.data() + 8, 2000u);
    WriteLE32(out.data() + 12, tag_size);
    WriteLE32(out.data() + 16, count);
    WriteLE32(out.data() + 20, kApeFlagHasHeader | kApeFlagIsHeader);

    // Items
    std::memcpy(out.data() + 32, body.data(), body.size());

    // Footer (32 bytes)
    uint8_t* foot = out.data() + 32 + body.size();
    std::memcpy(foot, kApePreamble, 8);
    WriteLE32(foot + 8, 2000u);
    WriteLE32(foot + 12, tag_size);
    WriteLE32(foot + 16, count);
    WriteLE32(foot + 20, kApeFlagHasHeader);

    return out;
}

}  // namespace

std::wstring ApeTagCollection::FindText(const char* key) const {
    if (!key || !key[0]) return {};
    for (const auto& it : items) {
        if (it.item_type == kTakApeItemTypeBinary) continue;
        if (EqualsNoCaseAscii(it.key, key)) {
            return it.text_value;
        }
    }
    return {};
}

bool ApeTagCollection::QueryExtendedField(const char* winamp_field, std::wstring& out_val) const {
    out_val.clear();
    if (!winamp_field || !winamp_field[0]) return false;

    auto try_keys = [&](std::initializer_list<const char*> keys) -> bool {
        for (const char* k : keys) {
            std::wstring v = FindText(k);
            if (!v.empty()) {
                out_val = std::move(v);
                return true;
            }
        }
        return false;
    };

    if (_stricmp(winamp_field, "title") == 0) return try_keys({"Title"});
    if (_stricmp(winamp_field, "artist") == 0) return try_keys({"Artist"});
    if (_stricmp(winamp_field, "album") == 0) return try_keys({"Album"});
    if (_stricmp(winamp_field, "albumartist") == 0) {
        return try_keys({"Album Artist", "AlbumArtist", "ALBUM_ARTIST"});
    }
    if (_stricmp(winamp_field, "year") == 0) return try_keys({"Year", "Date"});
    if (_stricmp(winamp_field, "genre") == 0) return try_keys({"Genre"});
    if (_stricmp(winamp_field, "comment") == 0) return try_keys({"Comment"});
    if (_stricmp(winamp_field, "composer") == 0) return try_keys({"Composer"});
    if (_stricmp(winamp_field, "publisher") == 0) return try_keys({"Publisher", "Label"});
    if (_stricmp(winamp_field, "bpm") == 0) return try_keys({"BPM"});
    if (_stricmp(winamp_field, "conductor") == 0) return try_keys({"Conductor"});
    if (_stricmp(winamp_field, "lyricist") == 0) return try_keys({"Lyricist"});
    if (_stricmp(winamp_field, "remixer") == 0) return try_keys({"Remixer", "MixArtist"});
    if (_stricmp(winamp_field, "isrc") == 0) return try_keys({"ISRC"});
    if (_stricmp(winamp_field, "copyright") == 0) return try_keys({"Copyright"});
    if (_stricmp(winamp_field, "grouping") == 0) return try_keys({"Grouping"});
    if (_stricmp(winamp_field, "mood") == 0) return try_keys({"Mood"});
    if (_stricmp(winamp_field, "encodedby") == 0) return try_keys({"EncodedBy", "Encoded By"});
    if (_stricmp(winamp_field, "tool") == 0) return try_keys({"Tool", "Encoder"});
    if (_stricmp(winamp_field, "cuesheet") == 0) return try_keys({"Cuesheet"});

    if (_stricmp(winamp_field, "track") == 0 || _stricmp(winamp_field, "tracknumber") == 0) {
        std::wstring raw;
        if (!try_keys({"Track", "TrackNumber"})) return false;
        raw = out_val;
        std::wstring num, tot;
        SplitSlashPair(raw, num, tot);
        out_val = num;
        return !out_val.empty();
    }
    if (_stricmp(winamp_field, "tracks") == 0 || _stricmp(winamp_field, "totaltracks") == 0) {
        if (try_keys({"TotalTracks", "TrackTotal"})) return true;
        std::wstring raw;
        if (!try_keys({"Track", "TrackNumber"})) return false;
        raw = out_val;
        std::wstring num, tot;
        SplitSlashPair(raw, num, tot);
        out_val = tot;
        return !out_val.empty();
    }
    if (_stricmp(winamp_field, "disc") == 0 || _stricmp(winamp_field, "discnumber") == 0) {
        std::wstring raw;
        if (!try_keys({"Disc", "DiscNumber", "PartOfSet"})) return false;
        raw = out_val;
        std::wstring num, tot;
        SplitSlashPair(raw, num, tot);
        out_val = num;
        return !out_val.empty();
    }
    if (_stricmp(winamp_field, "discs") == 0 || _stricmp(winamp_field, "totaldiscs") == 0) {
        if (try_keys({"TotalDiscs", "DiscTotal"})) return true;
        std::wstring raw;
        if (!try_keys({"Disc", "DiscNumber", "PartOfSet"})) return false;
        raw = out_val;
        std::wstring num, tot;
        SplitSlashPair(raw, num, tot);
        out_val = tot;
        return !out_val.empty();
    }

    if (_stricmp(winamp_field, "replaygain_track_gain") == 0) {
        return try_keys({"REPLAYGAIN_TRACK_GAIN", "ReplayGain_Track_Gain"});
    }
    if (_stricmp(winamp_field, "replaygain_track_peak") == 0) {
        return try_keys({"REPLAYGAIN_TRACK_PEAK", "ReplayGain_Track_Peak"});
    }
    if (_stricmp(winamp_field, "replaygain_album_gain") == 0) {
        return try_keys({"REPLAYGAIN_ALBUM_GAIN", "ReplayGain_Album_Gain"});
    }
    if (_stricmp(winamp_field, "replaygain_album_peak") == 0) {
        return try_keys({"REPLAYGAIN_ALBUM_PEAK", "ReplayGain_Album_Peak"});
    }

    // Fallback: direct case-insensitive lookup on APEv2 key
    std::wstring direct = FindText(winamp_field);
    if (!direct.empty()) {
        out_val = std::move(direct);
        return true;
    }
    return false;
}

std::string MapWinampFieldToApeKey(const char* winamp_field) {
    if (!winamp_field || !winamp_field[0]) return {};
    if (_stricmp(winamp_field, "title") == 0) return "Title";
    if (_stricmp(winamp_field, "artist") == 0) return "Artist";
    if (_stricmp(winamp_field, "album") == 0) return "Album";
    if (_stricmp(winamp_field, "albumartist") == 0) return "Album Artist";
    if (_stricmp(winamp_field, "year") == 0) return "Year";
    if (_stricmp(winamp_field, "genre") == 0) return "Genre";
    if (_stricmp(winamp_field, "comment") == 0) return "Comment";
    if (_stricmp(winamp_field, "track") == 0 || _stricmp(winamp_field, "tracknumber") == 0) return "Track";
    if (_stricmp(winamp_field, "tracks") == 0 || _stricmp(winamp_field, "totaltracks") == 0) return "TotalTracks";
    if (_stricmp(winamp_field, "disc") == 0 || _stricmp(winamp_field, "discnumber") == 0) return "Disc";
    if (_stricmp(winamp_field, "discs") == 0 || _stricmp(winamp_field, "totaldiscs") == 0) return "TotalDiscs";
    if (_stricmp(winamp_field, "composer") == 0) return "Composer";
    if (_stricmp(winamp_field, "publisher") == 0) return "Publisher";
    if (_stricmp(winamp_field, "bpm") == 0) return "BPM";
    if (_stricmp(winamp_field, "conductor") == 0) return "Conductor";
    if (_stricmp(winamp_field, "lyricist") == 0) return "Lyricist";
    if (_stricmp(winamp_field, "remixer") == 0) return "Remixer";
    if (_stricmp(winamp_field, "isrc") == 0) return "ISRC";
    if (_stricmp(winamp_field, "copyright") == 0) return "Copyright";
    if (_stricmp(winamp_field, "grouping") == 0) return "Grouping";
    if (_stricmp(winamp_field, "mood") == 0) return "Mood";
    if (_stricmp(winamp_field, "encodedby") == 0) return "EncodedBy";
    if (_stricmp(winamp_field, "replaygain_track_gain") == 0) return "REPLAYGAIN_TRACK_GAIN";
    if (_stricmp(winamp_field, "replaygain_track_peak") == 0) return "REPLAYGAIN_TRACK_PEAK";
    if (_stricmp(winamp_field, "replaygain_album_gain") == 0) return "REPLAYGAIN_ALBUM_GAIN";
    if (_stricmp(winamp_field, "replaygain_album_peak") == 0) return "REPLAYGAIN_ALBUM_PEAK";
    return std::string(winamp_field);
}

bool ReadApeV2FromTakDecoder(void* ssd, ApeTagCollection& out_tags) {
    out_tags = ApeTagCollection{};
    const auto& api = GetTakApi();
    if (!ssd || !api.loaded || !api.ssd_get_apev2_tag || !api.ape_valid ||
        !api.ape_get_item_num || !api.ape_get_item_desc || !api.ape_get_item_key || !api.ape_get_item_value) {
        return false;
    }

    void* tag = api.ssd_get_apev2_tag(ssd);
    if (!tag || api.ape_valid(tag) == kTakFalse) {
        return false;
    }

    out_tags.has_tag = true;
    if (api.ape_get_desc) {
        TtakAPEv2TagDesc desc = {};
        if (api.ape_get_desc(tag, &desc) == kTakResOk) {
            out_tags.version = desc.Version;
            out_tags.stream_pos = desc.StreamPos;
            out_tags.total_size = desc.TotSize;
        }
    }

    int32_t count = api.ape_get_item_num(tag);
    if (count < 0 || count > 1024) count = 0;

    for (int32_t i = 0; i < count; ++i) {
        TtakAPEv2ItemDesc idesc = {};
        if (api.ape_get_item_desc(tag, i, &idesc) != kTakResOk) continue;
        if (idesc.KeySize == 0 || idesc.KeySize > 512) continue;
        if (idesc.ValueSize > (16u * 1024u * 1024u)) continue;

        std::string key_buf(idesc.KeySize + 1, '\0');
        int32_t key_got = 0;
        if (api.ape_get_item_key(tag, i, &key_buf[0], static_cast<int32_t>(key_buf.size()), &key_got) != kTakResOk) {
            continue;
        }
        key_buf.resize(std::strlen(key_buf.c_str()));

        ApeTagItem item;
        item.key = std::move(key_buf);
        item.item_type = idesc.ItemType;
        item.flags = idesc.Flags;
        if (idesc.ValueSize > 0) {
            item.raw_value.resize(idesc.ValueSize);
            int32_t val_got = 0;
            if (api.ape_get_item_value(tag, i, item.raw_value.data(),
                                       static_cast<int32_t>(item.raw_value.size()), &val_got) != kTakResOk) {
                continue;
            }
            if (val_got >= 0 && static_cast<size_t>(val_got) <= item.raw_value.size()) {
                item.raw_value.resize(static_cast<size_t>(val_got));
            }
        }
        if (item.item_type == kTakApeItemTypeText || item.item_type == kTakApeItemTypeExternal) {
            item.text_value = DecodeApeTextBytes(item.raw_value.data(), item.raw_value.size());
        }
        out_tags.items.push_back(std::move(item));
    }

    PopulateCoverArtInfo(out_tags);
    return true;
}

bool ReadApeV2FromFile(const std::wstring& path, ApeTagCollection& out_tags) {
    out_tags = ApeTagCollection{};
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    DiskApeLocation loc;
    bool ok = LocateApeV2OnHandle(h, loc);
    if (!ok || !loc.found) {
        CloseHandle(h);
        return false;
    }

    std::vector<uint8_t> buf(loc.items_size);
    if (loc.items_size > 0 && !ReadExactAt(h, loc.items_offset, buf.data(), loc.items_size)) {
        CloseHandle(h);
        return false;
    }
    CloseHandle(h);

    if (!ParseApeItemsFromBuffer(buf.data(), buf.size(), loc.item_count, out_tags.items)) {
        out_tags = ApeTagCollection{};
        return false;
    }

    out_tags.has_tag = true;
    out_tags.version = loc.version;
    out_tags.stream_pos = loc.tag_start;
    out_tags.total_size = loc.tag_end - loc.tag_start;
    PopulateCoverArtInfo(out_tags);
    return true;
}

bool WriteApeV2UpdatesToFile(const std::wstring& path,
                             const std::vector<std::pair<std::string, std::wstring>>& winamp_updates) {
    if (path.empty() || winamp_updates.empty()) return false;

    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    // Sanity check: confirm TAK header magic "tBaK" before modifying file tail
    uint8_t magic[4] = {};
    if (!ReadExactAt(h, 0, magic, 4) || std::memcmp(magic, "tBaK", 4) != 0) {
        CloseHandle(h);
        return false;
    }

    DiskApeLocation loc;
    if (!LocateApeV2OnHandle(h, loc) || loc.unsupported_or_malformed) {
        CloseHandle(h);
        return false;
    }

    std::vector<ApeTagItem> items;
    if (loc.found && loc.items_size > 0) {
        std::vector<uint8_t> buf(loc.items_size);
        if (!ReadExactAt(h, loc.items_offset, buf.data(), loc.items_size) ||
            !ParseApeItemsFromBuffer(buf.data(), buf.size(), loc.item_count, items)) {
            CloseHandle(h);
            return false;
        }
    }

    // Apply updates (preserving all untouched items including Cover Art / ReplayGain / custom fields)
    for (const auto& kv : winamp_updates) {
        std::string ape_key = MapWinampFieldToApeKey(kv.first.c_str());
        if (ape_key.size() < 2 || ape_key.size() > 255) continue;

        auto find_existing = [&](const char* k) -> int {
            for (size_t i = 0; i < items.size(); ++i) {
                if (items[i].item_type != kTakApeItemTypeBinary && EqualsNoCaseAscii(items[i].key, k)) {
                    return static_cast<int>(i);
                }
            }
            return -1;
        };

        // Also match alias keys (e.g. AlbumArtist vs Album Artist) so we don't leave duplicates
        int idx = find_existing(ape_key.c_str());
        if (idx < 0 && EqualsNoCaseAscii(ape_key, "Album Artist")) idx = find_existing("AlbumArtist");
        if (idx < 0 && EqualsNoCaseAscii(ape_key, "Track")) idx = find_existing("TrackNumber");
        if (idx < 0 && EqualsNoCaseAscii(ape_key, "Disc")) idx = find_existing("DiscNumber");

        if (kv.second.empty()) {
            if (idx >= 0) {
                items.erase(items.begin() + idx);
            }
        } else {
            std::string u8 = WideToUtf8(kv.second);
            ApeTagItem updated;
            updated.key = ape_key;
            updated.item_type = kTakApeItemTypeText;
            updated.flags = 0;  // UTF-8 text, read-write
            updated.raw_value.assign(u8.begin(), u8.end());
            updated.text_value = kv.second;
            if (idx >= 0) {
                items[static_cast<size_t>(idx)] = std::move(updated);
            } else {
                items.push_back(std::move(updated));
            }
        }
    }

    std::vector<uint8_t> serialized = SerializeApeV2Tag(items);
    if (serialized.size() > (32u * 1024u * 1024u)) {
        CloseHandle(h);
        return false;
    }

    // Preserve original tail bytes so we can restore the file cleanly if a write or truncate fails
    const int64_t orig_tail_len = loc.file_size - loc.tag_start;
    std::vector<uint8_t> orig_tail;
    if (orig_tail_len < 0 || orig_tail_len > (16LL * 1024 * 1024 + 256)) {
        CloseHandle(h);
        return false;
    }
    if (orig_tail_len > 0) {
        orig_tail.resize(static_cast<size_t>(orig_tail_len));
        if (!ReadExactAt(h, loc.tag_start, orig_tail.data(), static_cast<DWORD>(orig_tail.size()))) {
            CloseHandle(h);
            return false;
        }
    }

    auto restore_original_tail = [&]() {
        if (!orig_tail.empty()) {
            WriteExactAt(h, loc.tag_start, orig_tail.data(), static_cast<DWORD>(orig_tail.size()));
        }
        LARGE_INTEGER orig_eof = {};
        orig_eof.QuadPart = loc.file_size;
        if (SetFilePointerEx(h, orig_eof, nullptr, FILE_BEGIN)) {
            SetEndOfFile(h);
        }
        FlushFileBuffers(h);
    };

    int64_t write_pos = loc.tag_start;
    bool ok = true;
    if (!serialized.empty()) {
        if (!WriteExactAt(h, write_pos, serialized.data(), static_cast<DWORD>(serialized.size()))) {
            ok = false;
        } else {
            write_pos += static_cast<int64_t>(serialized.size());
        }
    }
    if (ok && loc.has_id3v1) {
        if (!WriteExactAt(h, write_pos, loc.id3v1, 128)) {
            ok = false;
        } else {
            write_pos += 128;
        }
    }
    if (ok) {
        LARGE_INTEGER eof_li = {};
        eof_li.QuadPart = write_pos;
        ok = (SetFilePointerEx(h, eof_li, nullptr, FILE_BEGIN) != FALSE) &&
             (SetEndOfFile(h) != FALSE);
    }

    if (!ok) {
        restore_original_tail();
    } else {
        FlushFileBuffers(h);
    }
    CloseHandle(h);
    return ok;
}

}  // namespace takplugin
