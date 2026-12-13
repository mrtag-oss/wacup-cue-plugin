#include "asf_tag.h"

#include <windows.h>
#include <objbase.h>
#include <propsys.h>
#include <shobjidl.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cwchar>

namespace wmaplugin {

namespace {

inline uint16_t ReadLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

inline uint32_t ReadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t ReadLE64(const uint8_t* p) {
    return static_cast<uint64_t>(ReadLE32(p)) |
           (static_cast<uint64_t>(ReadLE32(p + 4)) << 32);
}

bool GuidEquals(const uint8_t* raw16, const GUID& g) {
    return std::memcmp(raw16, &g, 16) == 0;
}

// Standard Microsoft ASF Object GUIDs
constexpr GUID kGuidAsfHeader = {
    0x75B22630, 0x668E, 0x11CF, {0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C}};
constexpr GUID kGuidAsfFileProperties = {
    0x8CABDCA1, 0xA947, 0x11CF, {0x8E, 0xE4, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65}};
constexpr GUID kGuidAsfStreamProperties = {
    0xB7DC0791, 0xA9B7, 0x11CF, {0x8E, 0xE6, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65}};
constexpr GUID kGuidAsfAudioMedia = {
    0xF8699E40, 0x5B4D, 0x11CF, {0xA8, 0xFD, 0x00, 0x80, 0x5F, 0x5C, 0x44, 0x2B}};
constexpr GUID kGuidAsfContentDesc = {
    0x75B22633, 0x668E, 0x11CF, {0xA6, 0xD9, 0x00, 0xAA, 0x00, 0x62, 0xCE, 0x6C}};
constexpr GUID kGuidAsfExtContentDesc = {
    0xD2D0A440, 0xE307, 0x11D2, {0x97, 0xF0, 0x00, 0xA0, 0xC9, 0x5E, 0xA8, 0x50}};
constexpr GUID kGuidAsfHeaderExtension = {
    0x5FBF03B5, 0xA92E, 0x11CF, {0x8E, 0xE3, 0x00, 0xC0, 0x0C, 0x20, 0x53, 0x65}};
constexpr GUID kGuidAsfMetadata = {
    0xC5F8CBEA, 0x5BAF, 0x4877, {0x84, 0x67, 0xAA, 0x8C, 0x44, 0xFA, 0x4C, 0xCA}};
constexpr GUID kGuidAsfMetadataLibrary = {
    0x44231C94, 0x9498, 0x49D1, {0xA1, 0x41, 0x1D, 0x13, 0x4E, 0x45, 0x70, 0x54}};

std::wstring DecodeUtf16LeTrimNul(const uint8_t* data, size_t byte_len) {
    if (!data || byte_len < 2) return {};
    size_t wlen = byte_len / 2;
    std::wstring out(wlen, L'\0');
    for (size_t i = 0; i < wlen; ++i) {
        out[i] = static_cast<wchar_t>(ReadLE16(data + i * 2));
    }
    while (!out.empty() && out.back() == L'\0') {
        out.pop_back();
    }
    return out;
}

std::wstring DetectImageFormat(const uint8_t* img, size_t len, const std::wstring& mime) {
    if (len >= 3 && img[0] == 0xFF && img[1] == 0xD8 && img[2] == 0xFF) return L"JPEG";
    if (len >= 8 && img[0] == 0x89 && img[1] == 'P' && img[2] == 'N' && img[3] == 'G') return L"PNG";
    if (len >= 6 && (std::memcmp(img, "GIF87a", 6) == 0 || std::memcmp(img, "GIF89a", 6) == 0)) return L"GIF";
    if (len >= 2 && img[0] == 'B' && img[1] == 'M') return L"BMP";
    if (len >= 12 && std::memcmp(img, "RIFF", 4) == 0 && std::memcmp(img + 8, "WEBP", 4) == 0) return L"WebP";
    if (_wcsicmp(mime.c_str(), L"image/jpeg") == 0 || _wcsicmp(mime.c_str(), L"image/jpg") == 0) return L"JPEG";
    if (_wcsicmp(mime.c_str(), L"image/png") == 0) return L"PNG";
    return L"Binary";
}

void TryParseWmPicture(const uint8_t* data, size_t len, AsfCoverArtInfo& out_art) {
    // WM/Picture binary format: 1-byte type, 4-byte image size, UTF-16LE MIME\0, UTF-16LE desc\0, raw bytes
    if (!data || len < 9) return;
    uint8_t pic_type = data[0];
    uint32_t img_len = ReadLE32(data + 1);
    size_t pos = 5;

    auto read_zstr = [&](std::wstring& dst) -> bool {
        size_t start = pos;
        while (pos + 2 <= len) {
            uint16_t ch = ReadLE16(data + pos);
            pos += 2;
            if (ch == 0) {
                dst = DecodeUtf16LeTrimNul(data + start, pos - start);
                return true;
            }
        }
        return false;
    };

    std::wstring mime, desc;
    if (!read_zstr(mime) || !read_zstr(desc)) return;
    if (pos >= len) return;
    size_t avail = len - pos;
    size_t actual_img = (img_len > 0 && img_len <= avail) ? static_cast<size_t>(img_len) : avail;
    if (actual_img == 0) return;

    // Prefer Front Cover (pic_type == 3) if multiple pictures exist
    if (!out_art.present || pic_type == 3) {
        out_art.present = true;
        out_art.mime_type = mime;
        out_art.description = desc;
        out_art.image_bytes = actual_img;
        out_art.format_name = DetectImageFormat(data + pos, actual_img, mime);
    }
}

void AppendOrMergeAttr(AsfTagCollection& tags, const std::wstring& name, uint16_t dtype,
                       const uint8_t* val, size_t val_len, bool is_metadata_obj) {
    if (name.empty()) return;

    if (_wcsicmp(name.c_str(), L"WM/Picture") == 0 && dtype == 1) {
        TryParseWmPicture(val, val_len, tags.cover_art);
        tags.has_tags = true;
        return;
    }

    if (_wcsicmp(name.c_str(), L"IsVBR") == 0) {
        if ((dtype == 2 || dtype == 3) && val_len >= 2) {
            uint32_t b = (val_len >= 4) ? ReadLE32(val) : ReadLE16(val);
            if (b != 0) tags.is_vbr = true;
        }
        return;
    }

    std::wstring text;
    wchar_t num_buf[64] = {};
    switch (dtype) {
        case 0:  // Unicode string
            text = DecodeUtf16LeTrimNul(val, val_len);
            break;
        case 2:  // BOOL (4 bytes in Extended Content Description, 2 bytes in Metadata/MetadataLibrary)
            if (is_metadata_obj && val_len >= 2) {
                text = (ReadLE16(val) != 0) ? L"1" : L"0";
            } else if (val_len >= 4) {
                text = (ReadLE32(val) != 0) ? L"1" : L"0";
            }
            break;
        case 3:  // DWORD
            if (val_len >= 4) {
                _snwprintf_s(num_buf, _countof(num_buf), _TRUNCATE, L"%u", ReadLE32(val));
                text = num_buf;
            }
            break;
        case 4:  // QWORD
            if (val_len >= 8) {
                _snwprintf_s(num_buf, _countof(num_buf), _TRUNCATE, L"%llu",
                             static_cast<unsigned long long>(ReadLE64(val)));
                text = num_buf;
            }
            break;
        case 5:  // WORD
            if (val_len >= 2) {
                _snwprintf_s(num_buf, _countof(num_buf), _TRUNCATE, L"%u", ReadLE16(val));
                text = num_buf;
            }
            break;
        default:
            return;  // Skip opaque binary / GUID items
    }

    if (text.empty()) return;
    tags.has_tags = true;

    // Merge repeated text attributes (e.g. multiple WM/AlbumArtist or WM/Genre entries) with "; "
    for (auto& existing : tags.items) {
        if (_wcsicmp(existing.name.c_str(), name.c_str()) == 0) {
            if (existing.value == text) return;  // Ignore exact duplicates across ECD + Metadata Library
            if (dtype == 0 && existing.data_type == 0) {
                existing.value += L"; ";
                existing.value += text;
            }
            return;
        }
    }

    AsfTagItem item;
    item.name = name;
    item.value = std::move(text);
    item.data_type = dtype;
    tags.items.push_back(std::move(item));
}

void ParseFileProperties(const uint8_t* payload, size_t len, AsfTagCollection& tags) {
    if (len < 80) return;
    uint64_t play_dur_100ns = ReadLE64(payload + 40);
    uint64_t preroll_ms = ReadLE64(payload + 56);
    uint32_t max_bps = ReadLE32(payload + 76);

    int64_t play_ms = static_cast<int64_t>(play_dur_100ns / 10000ULL);
    int64_t net_ms = play_ms - static_cast<int64_t>(preroll_ms);
    if (net_ms <= 0 && play_ms > 0) net_ms = play_ms;
    if (net_ms > 0 && net_ms < 0x7FFFFFFFLL) {
        tags.duration_ms = static_cast<int>(net_ms);
    }
    if (tags.avg_bitrate_kbps <= 0 && max_bps > 0) {
        tags.avg_bitrate_kbps = static_cast<int>((static_cast<uint64_t>(max_bps) + 500ULL) / 1000ULL);
    }
}

void ParseStreamProperties(const uint8_t* payload, size_t len, AsfTagCollection& tags) {
    if (len < 54 + 16) return;
    if (!GuidEquals(payload, kGuidAsfAudioMedia)) return;

    uint32_t ts_len = ReadLE32(payload + 40);
    if (ts_len < 16 || 54 + static_cast<size_t>(ts_len) > len) return;

    const uint8_t* wfx = payload + 54;
    uint16_t fmt_tag = ReadLE16(wfx + 0);
    uint16_t nch = ReadLE16(wfx + 2);
    uint32_t sr = ReadLE32(wfx + 4);
    uint32_t avg_bytes = ReadLE32(wfx + 8);
    uint16_t bps = ReadLE16(wfx + 14);

    if (fmt_tag == 0xFFFEu && ts_len >= 40) {
        uint16_t valid_bps = ReadLE16(wfx + 18);
        if (valid_bps > 0) bps = valid_bps;
        fmt_tag = ReadLE16(wfx + 24);  // Low 16 bits of WAVEFORMATEXTENSIBLE SubFormat
    }

    if (!tags.has_audio_stream) {
        tags.has_audio_stream = true;
        tags.format_tag = fmt_tag;
        tags.codec_name = FormatWmaCodecName(fmt_tag);
        tags.is_lossless = (fmt_tag == 0x0163u);
        if (sr > 0) tags.sample_rate = static_cast<int>(sr);
        if (nch > 0) tags.channels = static_cast<int>(nch);
        if (bps == 8 || bps == 16 || bps == 24 || bps == 32) {
            tags.bits_per_sample = static_cast<int>(bps);
        }
        if (avg_bytes > 0) {
            tags.avg_bitrate_kbps = static_cast<int>((static_cast<uint64_t>(avg_bytes) * 8ULL + 500ULL) / 1000ULL);
        }
    }
}

void ParseContentDescription(const uint8_t* payload, size_t len, AsfTagCollection& tags) {
    if (len < 10) return;
    uint16_t l_title = ReadLE16(payload + 0);
    uint16_t l_author = ReadLE16(payload + 2);
    uint16_t l_copy = ReadLE16(payload + 4);
    uint16_t l_desc = ReadLE16(payload + 6);
    uint16_t l_rating = ReadLE16(payload + 8);

    size_t pos = 10;
    auto take = [&](uint16_t n, std::wstring& dst) {
        if (n == 0 || pos + n > len) {
            pos = std::min(len, pos + n);
            return;
        }
        std::wstring s = DecodeUtf16LeTrimNul(payload + pos, n);
        pos += n;
        if (!s.empty()) {
            dst = std::move(s);
            tags.has_tags = true;
        }
    };
    take(l_title, tags.content_title);
    take(l_author, tags.content_author);
    take(l_copy, tags.content_copyright);
    take(l_desc, tags.content_description);
    take(l_rating, tags.content_rating);
}

void ParseExtendedContentDescription(const uint8_t* payload, size_t len, AsfTagCollection& tags) {
    if (len < 2) return;
    uint16_t count = ReadLE16(payload);
    size_t pos = 2;
    for (uint16_t i = 0; i < count && pos + 2 <= len; ++i) {
        uint16_t name_len = ReadLE16(payload + pos);
        pos += 2;
        if (pos + name_len + 4 > len) break;
        std::wstring name = DecodeUtf16LeTrimNul(payload + pos, name_len);
        pos += name_len;
        uint16_t dtype = ReadLE16(payload + pos);
        uint16_t val_len = ReadLE16(payload + pos + 2);
        pos += 4;
        if (pos + val_len > len) break;
        AppendOrMergeAttr(tags, name, dtype, payload + pos, val_len, false);
        pos += val_len;
    }
}

void ParseMetadataObject(const uint8_t* payload, size_t len, AsfTagCollection& tags) {
    if (len < 2) return;
    uint16_t count = ReadLE16(payload);
    size_t pos = 2;
    for (uint16_t i = 0; i < count && pos + 12 <= len; ++i) {
        // reserved/lang_index (2), stream_number (2), name_len (2), data_type (2), data_len (4)
        uint16_t name_len = ReadLE16(payload + pos + 4);
        uint16_t dtype = ReadLE16(payload + pos + 6);
        uint32_t val_len = ReadLE32(payload + pos + 8);
        pos += 12;
        if (pos + name_len > len) break;
        std::wstring name = DecodeUtf16LeTrimNul(payload + pos, name_len);
        pos += name_len;
        if (val_len > len - pos) break;
        AppendOrMergeAttr(tags, name, dtype, payload + pos, val_len, true);
        pos += val_len;
    }
}

void ParseHeaderExtension(const uint8_t* payload, size_t len, AsfTagCollection& tags) {
    if (len < 22) return;
    uint32_t ext_size = ReadLE32(payload + 18);
    size_t start = 22;
    size_t end = std::min(len, start + static_cast<size_t>(ext_size));
    size_t pos = start;
    while (pos + 24 <= end) {
        const uint8_t* sub_guid = payload + pos;
        uint64_t sub_size = ReadLE64(payload + pos + 16);
        if (sub_size < 24 || sub_size > end - pos) break;
        const uint8_t* sub_payload = payload + pos + 24;
        size_t sub_plen = static_cast<size_t>(sub_size - 24);
        if (GuidEquals(sub_guid, kGuidAsfMetadata) || GuidEquals(sub_guid, kGuidAsfMetadataLibrary)) {
            ParseMetadataObject(sub_payload, sub_plen, tags);
        }
        pos += static_cast<size_t>(sub_size);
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

// Official Windows Shell PROPERTYKEY definitions for WMA/ASF Property Handler
constexpr GUID kFmtidSummary = {
    0xF29F85E0, 0x4FF9, 0x1068, {0xAB, 0x91, 0x08, 0x00, 0x2B, 0x27, 0xB3, 0xD9}};
constexpr GUID kFmtidMusic = {
    0x56A3372E, 0xCE9C, 0x11D2, {0x9F, 0x0E, 0x00, 0x60, 0x97, 0xC6, 0x86, 0xF6}};
constexpr GUID kFmtidMedia = {
    0x64440492, 0x4C8B, 0x11D1, {0x8B, 0x70, 0x08, 0x00, 0x36, 0xB1, 0x1A, 0x03}};

enum class PropWriteKind {
    String,
    StringVector,
    Uint32
};

bool MapWinampFieldToPropKey(const char* field, PROPERTYKEY& out_key, PropWriteKind& out_kind) {
    if (!field || !field[0]) return false;
    out_kind = PropWriteKind::String;
    if (_stricmp(field, "title") == 0) {
        out_key = {kFmtidSummary, 2};
        return true;
    }
    if (_stricmp(field, "comment") == 0) {
        out_key = {kFmtidSummary, 6};
        return true;
    }
    if (_stricmp(field, "artist") == 0) {
        out_key = {kFmtidMusic, 2};
        out_kind = PropWriteKind::StringVector;
        return true;
    }
    if (_stricmp(field, "album") == 0) {
        out_key = {kFmtidMusic, 4};
        return true;
    }
    if (_stricmp(field, "year") == 0) {
        out_key = {kFmtidMusic, 5};
        out_kind = PropWriteKind::Uint32;
        return true;
    }
    if (_stricmp(field, "track") == 0 || _stricmp(field, "tracknumber") == 0) {
        out_key = {kFmtidMusic, 7};
        out_kind = PropWriteKind::Uint32;
        return true;
    }
    if (_stricmp(field, "genre") == 0) {
        out_key = {kFmtidMusic, 11};
        out_kind = PropWriteKind::StringVector;
        return true;
    }
    if (_stricmp(field, "albumartist") == 0) {
        out_key = {kFmtidMusic, 13};
        return true;
    }
    if (_stricmp(field, "grouping") == 0) {
        out_key = {kFmtidMusic, 33};
        return true;
    }
    if (_stricmp(field, "bpm") == 0) {
        out_key = {kFmtidMusic, 35};
        return true;
    }
    if (_stricmp(field, "disc") == 0 || _stricmp(field, "discnumber") == 0) {
        out_key = {kFmtidMusic, 37};
        return true;
    }
    if (_stricmp(field, "mood") == 0) {
        out_key = {kFmtidMusic, 39};
        return true;
    }
    if (_stricmp(field, "copyright") == 0) {
        out_key = {kFmtidMedia, 11};
        return true;
    }
    if (_stricmp(field, "composer") == 0) {
        out_key = {kFmtidMedia, 19};
        out_kind = PropWriteKind::StringVector;
        return true;
    }
    if (_stricmp(field, "publisher") == 0) {
        out_key = {kFmtidMedia, 30};
        return true;
    }
    return false;
}

typedef HRESULT (STDAPICALLTYPE *SHGetPropertyStoreFromParsingNameFn)(
    PCWSTR pszPath, IBindCtx* pbc, GETPROPERTYSTOREFLAGS flags, REFIID riid, void** ppv);

}  // namespace

std::string WideToUtf8(const std::wstring& ws) {
    if (ws.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), static_cast<int>(ws.size()), &out[0], n, nullptr, nullptr);
    return out;
}

std::wstring Utf8ToWide(const char* s, size_t len) {
    if (!s || len == 0) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0);
    if (n <= 0) {
        n = MultiByteToWideChar(CP_ACP, 0, s, static_cast<int>(len), nullptr, 0);
        if (n <= 0) return {};
        std::wstring out(static_cast<size_t>(n), L'\0');
        MultiByteToWideChar(CP_ACP, 0, s, static_cast<int>(len), &out[0], n);
        return out;
    }
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, static_cast<int>(len), &out[0], n);
    return out;
}

const wchar_t* FormatWmaCodecName(uint16_t format_tag) {
    switch (format_tag) {
        case 0x0160u: return L"WMA v1";
        case 0x0161u: return L"WMA Standard";
        case 0x0162u: return L"WMA Pro";
        case 0x0163u: return L"WMA Lossless";
        case 0x000Au: return L"WMA Voice";
        default:      return L"WMA";
    }
}

std::wstring AsfTagCollection::FindAttr(const wchar_t* name) const {
    if (!name || !name[0]) return {};
    for (const auto& it : items) {
        if (_wcsicmp(it.name.c_str(), name) == 0) {
            return it.value;
        }
    }
    return {};
}

bool AsfTagCollection::QueryExtendedField(const char* winamp_field, std::wstring& out_val) const {
    out_val.clear();
    if (!winamp_field || !winamp_field[0]) return false;

    auto try_attrs = [&](std::initializer_list<const wchar_t*> keys) -> bool {
        for (const wchar_t* k : keys) {
            std::wstring v = FindAttr(k);
            if (!v.empty()) {
                out_val = std::move(v);
                return true;
            }
        }
        return false;
    };

    if (_stricmp(winamp_field, "title") == 0) {
        if (!content_title.empty()) {
            out_val = content_title;
            return true;
        }
        return try_attrs({L"WM/Title", L"Title"});
    }
    if (_stricmp(winamp_field, "artist") == 0) {
        if (!content_author.empty()) {
            out_val = content_author;
            return true;
        }
        return try_attrs({L"Author", L"WM/Author", L"Artist"});
    }
    if (_stricmp(winamp_field, "album") == 0) {
        return try_attrs({L"WM/AlbumTitle", L"Album"});
    }
    if (_stricmp(winamp_field, "albumartist") == 0) {
        return try_attrs({L"WM/AlbumArtist", L"AlbumArtist", L"Album Artist"});
    }
    if (_stricmp(winamp_field, "year") == 0) {
        return try_attrs({L"WM/Year", L"Year", L"WM/OriginalReleaseYear"});
    }
    if (_stricmp(winamp_field, "genre") == 0) {
        return try_attrs({L"WM/Genre", L"Genre"});
    }
    if (_stricmp(winamp_field, "comment") == 0) {
        if (!content_description.empty()) {
            out_val = content_description;
            return true;
        }
        return try_attrs({L"Description", L"WM/Text", L"Comment"});
    }
    if (_stricmp(winamp_field, "copyright") == 0) {
        if (!content_copyright.empty()) {
            out_val = content_copyright;
            return true;
        }
        return try_attrs({L"Copyright"});
    }
    if (_stricmp(winamp_field, "composer") == 0) return try_attrs({L"WM/Composer", L"Composer"});
    if (_stricmp(winamp_field, "publisher") == 0) return try_attrs({L"WM/Publisher", L"Publisher"});
    if (_stricmp(winamp_field, "bpm") == 0) return try_attrs({L"WM/BeatsPerMinute", L"BPM"});
    if (_stricmp(winamp_field, "conductor") == 0) return try_attrs({L"WM/Conductor"});
    if (_stricmp(winamp_field, "lyricist") == 0) return try_attrs({L"WM/Writer"});
    if (_stricmp(winamp_field, "remixer") == 0) return try_attrs({L"WM/ModifiedBy"});
    if (_stricmp(winamp_field, "isrc") == 0) return try_attrs({L"WM/ISRC", L"ISRC"});
    if (_stricmp(winamp_field, "grouping") == 0) return try_attrs({L"WM/ContentGroupDescription"});
    if (_stricmp(winamp_field, "mood") == 0) return try_attrs({L"WM/Mood"});
    if (_stricmp(winamp_field, "encodedby") == 0) return try_attrs({L"WM/EncodedBy"});
    if (_stricmp(winamp_field, "tool") == 0) return try_attrs({L"WM/ToolName"});
    if (_stricmp(winamp_field, "lyrics") == 0) return try_attrs({L"WM/Lyrics"});
    if (_stricmp(winamp_field, "replaygain_track_gain") == 0) return try_attrs({L"replaygain_track_gain"});
    if (_stricmp(winamp_field, "replaygain_track_peak") == 0) return try_attrs({L"replaygain_track_peak"});
    if (_stricmp(winamp_field, "replaygain_album_gain") == 0) return try_attrs({L"replaygain_album_gain"});
    if (_stricmp(winamp_field, "replaygain_album_peak") == 0) return try_attrs({L"replaygain_album_peak"});

    if (_stricmp(winamp_field, "track") == 0 || _stricmp(winamp_field, "tracknumber") == 0) {
        std::wstring raw = FindAttr(L"WM/TrackNumber");
        if (!raw.empty()) {
            std::wstring num, tot;
            SplitSlashPair(raw, num, tot);
            if (!num.empty()) {
                out_val = num;
                return true;
            }
        }
        // Older WMP stored 0-based WM/Track
        std::wstring t0 = FindAttr(L"WM/Track");
        if (!t0.empty()) {
            wchar_t* end = nullptr;
            long v = std::wcstol(t0.c_str(), &end, 10);
            if (end && end != t0.c_str() && v >= 0) {
                wchar_t buf[32];
                _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%ld", v + 1);
                out_val = buf;
                return true;
            }
        }
        return false;
    }
    if (_stricmp(winamp_field, "tracks") == 0 || _stricmp(winamp_field, "totaltracks") == 0) {
        if (try_attrs({L"WM/TrackTotal", L"TotalTracks"})) return true;
        std::wstring raw = FindAttr(L"WM/TrackNumber");
        if (!raw.empty()) {
            std::wstring num, tot;
            SplitSlashPair(raw, num, tot);
            if (!tot.empty()) {
                out_val = tot;
                return true;
            }
        }
        return false;
    }
    if (_stricmp(winamp_field, "disc") == 0 || _stricmp(winamp_field, "discnumber") == 0) {
        std::wstring raw = FindAttr(L"WM/PartOfSet");
        if (raw.empty()) return false;
        std::wstring num, tot;
        SplitSlashPair(raw, num, tot);
        if (!num.empty()) {
            out_val = num;
            return true;
        }
        return false;
    }
    if (_stricmp(winamp_field, "discs") == 0 || _stricmp(winamp_field, "totaldiscs") == 0) {
        std::wstring raw = FindAttr(L"WM/PartOfSet");
        if (raw.empty()) return false;
        std::wstring num, tot;
        SplitSlashPair(raw, num, tot);
        if (!tot.empty()) {
            out_val = tot;
            return true;
        }
        return false;
    }
    if (_stricmp(winamp_field, "rating") == 0) {
        std::wstring r = FindAttr(L"WM/SharedUserRating");
        if (r.empty()) r = content_rating;
        if (!r.empty()) {
            long v = std::wcstol(r.c_str(), nullptr, 10);
            int stars = 0;
            if (v >= 99) stars = 5;
            else if (v >= 75) stars = 4;
            else if (v >= 50) stars = 3;
            else if (v >= 25) stars = 2;
            else if (v >= 1 && v <= 5) stars = static_cast<int>(v);
            else if (v > 0) stars = 1;
            if (stars > 0) {
                wchar_t buf[16];
                _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%d", stars);
                out_val = buf;
                return true;
            }
        }
        return false;
    }
    return false;
}

bool ReadAsfHeaderAndTags(const std::wstring& path, AsfTagCollection& out_tags) {
    out_tags = AsfTagCollection{};
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;

    LARGE_INTEGER fsz = {};
    if (GetFileSizeEx(h, &fsz) && fsz.QuadPart > 0) {
        out_tags.file_size = static_cast<uint64_t>(fsz.QuadPart);
    }

    uint8_t top[30] = {};
    DWORD got = 0;
    if (!ReadFile(h, top, sizeof(top), &got, nullptr) || got < 30 ||
        !GuidEquals(top, kGuidAsfHeader)) {
        CloseHandle(h);
        return false;
    }

    uint64_t hdr_size = ReadLE64(top + 16);
    uint32_t obj_count = ReadLE32(top + 24);
    if (hdr_size < 30 || hdr_size > 16ULL * 1024ULL * 1024ULL) {
        CloseHandle(h);
        return false;
    }

    size_t body_len = static_cast<size_t>(hdr_size - 30);
    std::vector<uint8_t> body(body_len);
    size_t total_read = 0;
    while (total_read < body_len) {
        DWORD chunk = 0;
        DWORD want = static_cast<DWORD>(std::min<size_t>(body_len - total_read, 1024 * 1024));
        if (!ReadFile(h, body.data() + total_read, want, &chunk, nullptr) || chunk == 0) {
            break;
        }
        total_read += chunk;
    }
    CloseHandle(h);

    out_tags.has_header = true;
    size_t pos = 0;
    for (uint32_t i = 0; i < obj_count && pos + 24 <= total_read; ++i) {
        const uint8_t* obj_guid = body.data() + pos;
        uint64_t obj_size = ReadLE64(body.data() + pos + 16);
        if (obj_size < 24 || obj_size > total_read - pos) break;
        const uint8_t* payload = body.data() + pos + 24;
        size_t plen = static_cast<size_t>(obj_size - 24);

        if (GuidEquals(obj_guid, kGuidAsfFileProperties)) {
            ParseFileProperties(payload, plen, out_tags);
        } else if (GuidEquals(obj_guid, kGuidAsfStreamProperties)) {
            ParseStreamProperties(payload, plen, out_tags);
        } else if (GuidEquals(obj_guid, kGuidAsfContentDesc)) {
            ParseContentDescription(payload, plen, out_tags);
        } else if (GuidEquals(obj_guid, kGuidAsfExtContentDesc)) {
            ParseExtendedContentDescription(payload, plen, out_tags);
        } else if (GuidEquals(obj_guid, kGuidAsfHeaderExtension)) {
            ParseHeaderExtension(payload, plen, out_tags);
        }
        pos += static_cast<size_t>(obj_size);
    }

    if (out_tags.codec_name.empty()) {
        out_tags.codec_name = L"WMA";
    }
    if (out_tags.avg_bitrate_kbps <= 0 && out_tags.duration_ms > 0 && out_tags.file_size > 0) {
        out_tags.avg_bitrate_kbps = static_cast<int>(
            (out_tags.file_size * 8ULL) / static_cast<uint64_t>(out_tags.duration_ms));
    }
    return true;
}

bool WriteWmaPropertyUpdates(const std::wstring& path,
                             const std::vector<std::pair<std::string, std::wstring>>& updates) {
    if (path.empty() || updates.empty()) return true;

    HMODULE h_shell = LoadLibraryW(L"shell32.dll");
    if (!h_shell) return false;
    auto fn_get_store = reinterpret_cast<SHGetPropertyStoreFromParsingNameFn>(
        GetProcAddress(h_shell, "SHGetPropertyStoreFromParsingName"));
    if (!fn_get_store) {
        FreeLibrary(h_shell);
        return false;
    }

    HRESULT com_hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    bool did_com = (com_hr == S_OK || com_hr == S_FALSE);

    // Ensure full path because SHGetPropertyStoreFromParsingName requires an absolute path.
    wchar_t full_buf[4096] = {};
    DWORD full_len = GetFullPathNameW(path.c_str(), _countof(full_buf), full_buf, nullptr);
    const wchar_t* target_path = (full_len > 0 && full_len < _countof(full_buf)) ? full_buf : path.c_str();

    IPropertyStore* store = nullptr;
    HRESULT hr = fn_get_store(target_path, nullptr, GPS_READWRITE, IID_IPropertyStore,
                              reinterpret_cast<void**>(&store));
    bool ok = false;
    if (SUCCEEDED(hr) && store) {
        bool any_applied = false;
        for (const auto& kv : updates) {
            PROPERTYKEY pkey = {};
            PropWriteKind kind = PropWriteKind::String;
            if (!MapWinampFieldToPropKey(kv.first.c_str(), pkey, kind)) {
                continue;
            }

            PROPVARIANT pv;
            PropVariantInit(&pv);
            if (kv.second.empty()) {
                pv.vt = VT_EMPTY;
            } else if (kind == PropWriteKind::Uint32) {
                std::wstring first, second;
                SplitSlashPair(kv.second, first, second);
                wchar_t* end = nullptr;
                unsigned long num = std::wcstoul(first.c_str(), &end, 10);
                if (end && end != first.c_str()) {
                    pv.vt = VT_UI4;
                    pv.ulVal = static_cast<ULONG>(num);
                } else {
                    pv.vt = VT_EMPTY;
                }
            } else if (kind == PropWriteKind::StringVector) {
                size_t bytes = (kv.second.size() + 1) * sizeof(wchar_t);
                wchar_t* copy = static_cast<wchar_t*>(CoTaskMemAlloc(bytes));
                LPWSTR* vec = static_cast<LPWSTR*>(CoTaskMemAlloc(sizeof(LPWSTR)));
                if (!copy || !vec) {
                    if (copy) CoTaskMemFree(copy);
                    if (vec) CoTaskMemFree(vec);
                    continue;
                }
                std::memcpy(copy, kv.second.c_str(), bytes);
                vec[0] = copy;
                pv.vt = VT_VECTOR | VT_LPWSTR;
                pv.calpwstr.cElems = 1;
                pv.calpwstr.pElems = vec;
            } else {
                size_t bytes = (kv.second.size() + 1) * sizeof(wchar_t);
                wchar_t* copy = static_cast<wchar_t*>(CoTaskMemAlloc(bytes));
                if (!copy) {
                    continue;
                }
                std::memcpy(copy, kv.second.c_str(), bytes);
                pv.vt = VT_LPWSTR;
                pv.pwszVal = copy;
            }

            if (SUCCEEDED(store->SetValue(pkey, pv))) {
                any_applied = true;
            }
            PropVariantClear(&pv);
        }

        if (any_applied) {
            ok = SUCCEEDED(store->Commit());
        } else {
            ok = true;
        }
        store->Release();
    }

    if (did_com) {
        CoUninitialize();
    }
    FreeLibrary(h_shell);
    return ok;
}

}  // namespace wmaplugin
