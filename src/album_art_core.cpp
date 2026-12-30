#include "album_art_core.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <cwctype>

namespace albumart {

namespace {

inline uint16_t ReadBE16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline uint32_t ReadBE24(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 16) |
           (static_cast<uint32_t>(p[1]) << 8) |
           static_cast<uint32_t>(p[2]);
}

inline uint32_t ReadBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

inline uint64_t ReadBE64(const uint8_t* p) {
    return (static_cast<uint64_t>(ReadBE32(p)) << 32) | ReadBE32(p + 4);
}

inline uint16_t ReadLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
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

inline uint32_t ReadSynchsafe32(const uint8_t* p) {
    return ((static_cast<uint32_t>(p[0] & 0x7F)) << 21) |
           ((static_cast<uint32_t>(p[1] & 0x7F)) << 14) |
           ((static_cast<uint32_t>(p[2] & 0x7F)) << 7) |
           static_cast<uint32_t>(p[3] & 0x7F);
}

struct ScopedFile {
    HANDLE h = INVALID_HANDLE_VALUE;
    explicit ScopedFile(const std::wstring& path) {
        h = CreateFileW(path.c_str(), GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    }
    ~ScopedFile() {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    ScopedFile(const ScopedFile&) = delete;
    ScopedFile& operator=(const ScopedFile&) = delete;

    bool Valid() const { return h != INVALID_HANDLE_VALUE; }

    uint64_t Size() const {
        if (!Valid()) return 0;
        LARGE_INTEGER li = {};
        if (!GetFileSizeEx(h, &li) || li.QuadPart < 0) return 0;
        return static_cast<uint64_t>(li.QuadPart);
    }

    bool Seek(uint64_t pos) const {
        LARGE_INTEGER li = {};
        li.QuadPart = static_cast<LONGLONG>(pos);
        return SetFilePointerEx(h, li, nullptr, FILE_BEGIN) != FALSE;
    }

    uint64_t Tell() const {
        LARGE_INTEGER zero = {};
        LARGE_INTEGER cur = {};
        if (!SetFilePointerEx(h, zero, &cur, FILE_CURRENT) || cur.QuadPart < 0) return 0;
        return static_cast<uint64_t>(cur.QuadPart);
    }

    bool ReadExact(void* dst, size_t n) const {
        uint8_t* p = static_cast<uint8_t*>(dst);
        size_t rem = n;
        while (rem > 0) {
            DWORD chunk = static_cast<DWORD>(std::min<size_t>(rem, 1u << 20));
            DWORD got = 0;
            if (!ReadFile(h, p, chunk, &got, nullptr) || got == 0) {
                return false;
            }
            p += got;
            rem -= got;
        }
        return true;
    }

    size_t ReadUpTo(void* dst, size_t n) const {
        uint8_t* p = static_cast<uint8_t*>(dst);
        size_t total = 0;
        while (total < n) {
            DWORD chunk = static_cast<DWORD>(std::min<size_t>(n - total, 1u << 20));
            DWORD got = 0;
            if (!ReadFile(h, p + total, chunk, &got, nullptr) || got == 0) {
                break;
            }
            total += got;
        }
        return total;
    }
};

std::wstring ToLowerW(std::wstring s) {
    if (!s.empty()) {
        CharLowerBuffW(&s[0], static_cast<DWORD>(s.size()));
    }
    return s;
}

std::wstring TrimW(const std::wstring& s) {
    size_t a = 0;
    while (a < s.size() && std::iswspace(s[a])) ++a;
    size_t b = s.size();
    while (b > a && std::iswspace(s[b - 1])) --b;
    return s.substr(a, b - a);
}

std::wstring GetLowerExtNoDot(const std::wstring& path) {
    size_t sl = path.find_last_of(L"\\/");
    size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (sl != std::wstring::npos && dot < sl) || dot + 1 >= path.size()) {
        return L"";
    }
    return ToLowerW(path.substr(dot + 1));
}

std::wstring GetFileStemW(const std::wstring& path) {
    size_t sl = path.find_last_of(L"\\/");
    std::wstring name = (sl == std::wstring::npos) ? path : path.substr(sl + 1);
    size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
        name.resize(dot);
    }
    return name;
}

std::wstring GetDirPathW(const std::wstring& path) {
    size_t sl = path.find_last_of(L"\\/");
    if (sl == std::wstring::npos) return L"";
    return path.substr(0, sl);
}

std::wstring GetLastPathSegmentW(const std::wstring& dir) {
    std::wstring d = dir;
    while (!d.empty() && (d.back() == L'\\' || d.back() == L'/')) d.pop_back();
    size_t sl = d.find_last_of(L"\\/");
    return (sl == std::wstring::npos) ? d : d.substr(sl + 1);
}

bool IsSupportedImageExt(const std::wstring& ext_lower) {
    return ext_lower == L"jpg" || ext_lower == L"jpeg" || ext_lower == L"png" ||
           ext_lower == L"bmp" || ext_lower == L"gif" || ext_lower == L"webp";
}

// ---- Pure C++ FIPS 180-4 SHA-1 ----

struct Sha1State {
    uint32_t h[5] = {0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u};
    uint8_t buf[64] = {};
    size_t buf_len = 0;
    uint64_t total_bytes = 0;

    static inline uint32_t Rol(uint32_t x, unsigned n) {
        return (x << n) | (x >> (32u - n));
    }

    void ProcessBlock(const uint8_t block[64]) {
        uint32_t w[80];
        for (int i = 0; i < 16; ++i) {
            w[i] = ReadBE32(block + i * 4);
        }
        for (int i = 16; i < 80; ++i) {
            w[i] = Rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
        }
        uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
        for (int i = 0; i < 80; ++i) {
            uint32_t f = 0, k = 0;
            if (i < 20) {
                f = (b & c) | ((~b) & d);
                k = 0x5A827999u;
            } else if (i < 40) {
                f = b ^ c ^ d;
                k = 0x6ED9EBA1u;
            } else if (i < 60) {
                f = (b & c) | (b & d) | (c & d);
                k = 0x8F1BBCDCu;
            } else {
                f = b ^ c ^ d;
                k = 0xCA62C1D6u;
            }
            uint32_t tmp = Rol(a, 5) + f + e + k + w[i];
            e = d;
            d = c;
            c = Rol(b, 30);
            b = a;
            a = tmp;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
    }

    void Update(const void* data, size_t len) {
        const uint8_t* p = static_cast<const uint8_t*>(data);
        total_bytes += len;
        if (buf_len > 0) {
            size_t take = std::min(len, 64 - buf_len);
            std::memcpy(buf + buf_len, p, take);
            buf_len += take;
            p += take;
            len -= take;
            if (buf_len == 64) {
                ProcessBlock(buf);
                buf_len = 0;
            }
        }
        while (len >= 64) {
            ProcessBlock(p);
            p += 64;
            len -= 64;
        }
        if (len > 0) {
            std::memcpy(buf, p, len);
            buf_len = len;
        }
    }

    std::array<uint8_t, 20> Final() {
        uint64_t bit_len = total_bytes * 8ULL;
        uint8_t pad = 0x80;
        Update(&pad, 1);
        uint8_t zero = 0;
        while (buf_len != 56) {
            Update(&zero, 1);
        }
        uint8_t len_be[8];
        for (int i = 0; i < 8; ++i) {
            len_be[i] = static_cast<uint8_t>((bit_len >> ((7 - i) * 8)) & 0xFF);
        }
        Update(len_be, 8);
        std::array<uint8_t, 20> out{};
        for (int i = 0; i < 5; ++i) {
            out[i * 4 + 0] = static_cast<uint8_t>((h[i] >> 24) & 0xFF);
            out[i * 4 + 1] = static_cast<uint8_t>((h[i] >> 16) & 0xFF);
            out[i * 4 + 2] = static_cast<uint8_t>((h[i] >> 8) & 0xFF);
            out[i * 4 + 3] = static_cast<uint8_t>(h[i] & 0xFF);
        }
        return out;
    }
};

// ---- Base64 decoder (for Ogg Vorbis / Opus METADATA_BLOCK_PICTURE) ----

bool Base64Decode(const char* src, size_t len, std::vector<uint8_t>& out) {
    static const int8_t kTable[256] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,-1,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-2,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,-1,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1
    };

    out.clear();
    out.reserve((len / 4) * 3 + 3);
    uint32_t acc = 0;
    int bits = 0;
    for (size_t i = 0; i < len; ++i) {
        uint8_t c = static_cast<uint8_t>(src[i]);
        if (c == ' ' || c == '\r' || c == '\n' || c == '\t') continue;
        if (c == '=') break;
        int8_t v = kTable[c];
        if (v < 0) return false;
        acc = (acc << 6) | static_cast<uint32_t>(v);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<uint8_t>((acc >> bits) & 0xFF));
            if (out.size() > kMaxArtworkBytes + 4096) return false;
        }
    }
    return !out.empty();
}

int PictureTypeRank(uint32_t pic_type) {
    if (pic_type == 3) return 100; // Cover (front)
    if (pic_type == 0) return 80;  // Other
    if (pic_type == 1 || pic_type == 2) return 50; // File icon
    if (pic_type == 6) return 40;  // Media (CD)
    if (pic_type == 4) return 20;  // Cover (back)
    return 30;
}

// Parses a FLAC METADATA_BLOCK_PICTURE payload (used by FLAC and Ogg Vorbis/Opus).
bool ParseFlacPictureBlock(const uint8_t* data,
                           size_t len,
                           uint32_t& out_pic_type,
                           std::vector<uint8_t>& out_img,
                           ArtImageInfo& out_info) {
    if (len < 32) return false;
    size_t pos = 0;
    out_pic_type = ReadBE32(data + pos);
    pos += 4;
    uint32_t mime_len = ReadBE32(data + pos);
    pos += 4;
    if (mime_len > len - pos) return false;
    // Skip URL-only "-->" pictures
    if (mime_len == 3 && std::memcmp(data + pos, "-->", 3) == 0) return false;
    pos += mime_len;
    if (len - pos < 4) return false;
    uint32_t desc_len = ReadBE32(data + pos);
    pos += 4;
    if (desc_len > len - pos) return false;
    pos += desc_len;
    if (len - pos < 20) return false;
    pos += 16; // width, height, depth, indexed colors
    uint32_t data_len = ReadBE32(data + pos);
    pos += 4;
    if (data_len == 0 || data_len > kMaxArtworkBytes || data_len > len - pos) return false;

    ArtImageInfo info;
    if (!DetectImageFormatAndSize(data + pos, data_len, info)) return false;
    out_img.assign(data + pos, data + pos + data_len);
    out_info = std::move(info);
    return true;
}

// ---- Embedded format extractors ----

bool ExtractFlacArtwork(const ScopedFile& f, std::vector<uint8_t>& out_bytes, ArtImageInfo& out_info) {
    uint64_t fsize = f.Size();
    if (fsize < 16) return false;
    f.Seek(0);

    uint8_t hdr[10] = {};
    if (!f.ReadExact(hdr, 4)) return false;
    uint64_t pos = 0;
    if (std::memcmp(hdr, "ID3", 3) == 0) {
        if (!f.ReadExact(hdr + 4, 6)) return false;
        uint32_t id3_size = ReadSynchsafe32(hdr + 6);
        pos = 10ULL + id3_size + ((hdr[5] & 0x10) ? 10ULL : 0ULL);
        if (pos + 4 > fsize || !f.Seek(pos) || !f.ReadExact(hdr, 4)) return false;
    }
    if (std::memcmp(hdr, "fLaC", 4) != 0) return false;

    int best_rank = -1;
    std::vector<uint8_t> best_img;
    ArtImageInfo best_info;

    for (int iter = 0; iter < 128; ++iter) {
        uint8_t bh[4] = {};
        if (!f.ReadExact(bh, 4)) break;
        bool is_last = (bh[0] & 0x80) != 0;
        uint8_t btype = bh[0] & 0x7F;
        uint32_t blen = ReadBE24(bh + 1);
        uint64_t next_pos = f.Tell() + blen;
        if (next_pos > fsize) break;

        if (btype == 6 && blen >= 32 && blen <= kMaxArtworkBytes + 4096) {
            std::vector<uint8_t> raw(blen);
            if (f.ReadExact(raw.data(), blen)) {
                uint32_t pic_type = 0;
                std::vector<uint8_t> img;
                ArtImageInfo info;
                if (ParseFlacPictureBlock(raw.data(), raw.size(), pic_type, img, info)) {
                    int rank = PictureTypeRank(pic_type);
                    if (rank > best_rank) {
                        best_rank = rank;
                        best_img = std::move(img);
                        best_info = std::move(info);
                        if (best_rank >= 100) break;
                    }
                }
            }
        }
        if (is_last || !f.Seek(next_pos)) break;
    }

    if (best_img.empty()) return false;
    out_bytes = std::move(best_img);
    out_info = std::move(best_info);
    return true;
}

std::vector<uint8_t> UndoUnsync(const uint8_t* data, size_t len) {
    std::vector<uint8_t> out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(data[i]);
        if (data[i] == 0xFF && i + 1 < len && data[i + 1] == 0x00) {
            ++i;
        }
    }
    return out;
}

bool ExtractId3v2ArtworkAt(const ScopedFile& f,
                           uint64_t base_offset,
                           uint64_t region_size,
                           std::vector<uint8_t>& out_bytes,
                           ArtImageInfo& out_info) {
    uint64_t fsize = f.Size();
    if (base_offset > fsize) return false;
    uint64_t avail = std::min<uint64_t>(region_size, fsize - base_offset);
    if (avail < 20) return false;
    if (!f.Seek(base_offset)) return false;

    uint8_t hdr[10] = {};
    if (!f.ReadExact(hdr, 10)) return false;
    if (std::memcmp(hdr, "ID3", 3) != 0) return false;
    uint8_t ver = hdr[3];
    if (ver < 2 || ver > 4) return false;
    uint8_t tag_flags = hdr[5];
    uint32_t tag_size = ReadSynchsafe32(hdr + 6);
    if (tag_size == 0 || tag_size > kMaxArtworkBytes + 65536 || tag_size > avail - 10ULL) {
        return false;
    }

    std::vector<uint8_t> tag(tag_size);
    if (!f.ReadExact(tag.data(), tag_size)) return false;

    if ((tag_flags & 0x80) != 0 && ver <= 3) {
        tag = UndoUnsync(tag.data(), tag.size());
    }

    size_t pos = 0;
    if (ver >= 3 && (tag_flags & 0x40) != 0) {
        // Extended header
        if (tag.size() - pos < 4) return false;
        uint64_t ext_size = (ver == 4)
                                ? static_cast<uint64_t>(ReadSynchsafe32(tag.data() + pos))
                                : static_cast<uint64_t>(ReadBE32(tag.data() + pos));
        if (ver == 3) ext_size += 4ULL;
        if (ext_size < (ver == 4 ? 6ULL : 10ULL) || ext_size > tag.size() - pos) return false;
        pos += static_cast<size_t>(ext_size);
    }

    auto looks_like_frame_id = [](const uint8_t* p, int id_len) -> bool {
        for (int i = 0; i < id_len; ++i) {
            uint8_t c = p[i];
            if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) return false;
        }
        return true;
    };

    int best_rank = -1;
    std::vector<uint8_t> best_img;
    ArtImageInfo best_info;

    const size_t fhdr_len = (ver == 2) ? 6 : 10;
    while (pos + fhdr_len <= tag.size()) {
        if (tag[pos] == 0) break; // padding
        const int id_len = (ver == 2) ? 3 : 4;
        if (!looks_like_frame_id(tag.data() + pos, id_len)) break;

        uint32_t frame_size = 0;
        uint16_t frame_flags = 0;
        if (ver == 2) {
            frame_size = ReadBE24(tag.data() + pos + 3);
        } else if (ver == 3) {
            frame_size = ReadBE32(tag.data() + pos + 4);
            frame_flags = ReadBE16(tag.data() + pos + 8);
        } else {
            uint32_t ss = ReadSynchsafe32(tag.data() + pos + 4);
            uint32_t raw = ReadBE32(tag.data() + pos + 4);
            frame_size = ss;
            if (ss != raw && raw <= tag.size() - (pos + 10)) {
                bool ss_valid = (ss <= tag.size() - (pos + 10)) &&
                                (pos + 10 + ss == tag.size() ||
                                 (pos + 10 + ss < tag.size() && tag[pos + 10 + ss] == 0) ||
                                 (pos + 10 + ss + 4 <= tag.size() && looks_like_frame_id(tag.data() + pos + 10 + ss, 4)));
                bool raw_valid = (pos + 10 + raw == tag.size() ||
                                  (pos + 10 + raw < tag.size() && tag[pos + 10 + raw] == 0) ||
                                  (pos + 10 + raw + 4 <= tag.size() && looks_like_frame_id(tag.data() + pos + 10 + raw, 4)));
                if (!ss_valid && raw_valid) frame_size = raw;
            }
            frame_flags = ReadBE16(tag.data() + pos + 8);
        }

        const bool is_pic = (ver == 2 && std::memcmp(tag.data() + pos, "PIC", 3) == 0) ||
                            (ver >= 3 && std::memcmp(tag.data() + pos, "APIC", 4) == 0);
        pos += fhdr_len;
        if (frame_size == 0 || frame_size > tag.size() - pos) break;

        if (is_pic) {
            const uint8_t* fdata = tag.data() + pos;
            size_t flen = frame_size;
            std::vector<uint8_t> decoded;
            if (ver == 4) {
                if ((frame_flags & 0x0001) != 0) { // data length indicator
                    if (flen < 4) { pos += frame_size; continue; }
                    fdata += 4;
                    flen -= 4;
                }
                if ((frame_flags & 0x0002) != 0 || (tag_flags & 0x80) != 0) {
                    decoded = UndoUnsync(fdata, flen);
                    fdata = decoded.data();
                    flen = decoded.size();
                }
            }

            if (flen > 12) {
                size_t p = 0;
                uint8_t enc = fdata[p++];
                if (ver == 2) {
                    if (p + 4 > flen) { pos += frame_size; continue; }
                    p += 3; // 3-char image format (JPG/PNG)
                } else {
                    size_t mime_start = p;
                    while (p < flen && fdata[p] != 0) ++p;
                    if (p >= flen) { pos += frame_size; continue; }
                    if (p - mime_start == 3 && std::memcmp(fdata + mime_start, "-->", 3) == 0) {
                        pos += frame_size;
                        continue;
                    }
                    ++p; // skip NUL
                }
                if (p >= flen) { pos += frame_size; continue; }
                uint8_t pic_type = fdata[p++];
                // Skip NUL-terminated description according to text encoding
                if (enc == 1 || enc == 2) {
                    while (p + 1 < flen && !(fdata[p] == 0 && fdata[p + 1] == 0)) p += 2;
                    if (p + 1 < flen) p += 2;
                } else {
                    while (p < flen && fdata[p] != 0) ++p;
                    if (p < flen) ++p;
                }
                if (p < flen) {
                    const uint8_t* img_ptr = fdata + p;
                    size_t img_len = flen - p;
                    ArtImageInfo info;
                    if (DetectImageFormatAndSize(img_ptr, img_len, info)) {
                        int rank = PictureTypeRank(pic_type);
                        if (rank > best_rank) {
                            best_rank = rank;
                            best_img.assign(img_ptr, img_ptr + img_len);
                            best_info = std::move(info);
                            if (best_rank >= 100) break;
                        }
                    }
                }
            }
        }
        pos += frame_size;
    }

    if (best_img.empty()) return false;
    out_bytes = std::move(best_img);
    out_info = std::move(best_info);
    return true;
}

bool ExtractId3v2Artwork(const ScopedFile& f, std::vector<uint8_t>& out_bytes, ArtImageInfo& out_info) {
    return ExtractId3v2ArtworkAt(f, 0, f.Size(), out_bytes, out_info);
}

bool ExtractWavId3Artwork(const ScopedFile& f, std::vector<uint8_t>& out_bytes, ArtImageInfo& out_info) {
    uint64_t fsize = f.Size();
    if (fsize < 20) return false;
    if (!f.Seek(0)) return false;

    uint8_t riff[12] = {};
    if (!f.ReadExact(riff, 12)) return false;
    if (std::memcmp(riff, "ID3", 3) == 0) {
        return ExtractId3v2Artwork(f, out_bytes, out_info);
    }
    if (std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(riff + 8, "WAVE", 4) != 0) {
        return false;
    }

    uint64_t pos = 12;
    for (int iter = 0; iter < 4096 && pos <= fsize && fsize - pos >= 8; ++iter) {
        uint8_t ch[8] = {};
        if (!f.Seek(pos) || !f.ReadExact(ch, 8)) break;
        uint64_t csize = static_cast<uint64_t>(ReadLE32(ch + 4));
        uint64_t data_pos = pos + 8ULL;
        if (csize > fsize - data_pos) break;

        if (std::memcmp(ch, "id3 ", 4) == 0 || std::memcmp(ch, "ID3 ", 4) == 0) {
            if (ExtractId3v2ArtworkAt(f, data_pos, csize, out_bytes, out_info)) {
                return true;
            }
        }

        uint64_t padded = csize + (csize & 1ULL);
        if (padded > fsize - data_pos) break;
        pos = data_pos + padded;
    }
    return false;
}

bool ExtractApev2Artwork(const ScopedFile& f, std::vector<uint8_t>& out_bytes, ArtImageInfo& out_info) {
    uint64_t fsize = f.Size();
    if (fsize < 32) return false;

    uint64_t footer_pos = fsize - 32;
    uint8_t footer[32] = {};
    if (!f.Seek(footer_pos) || !f.ReadExact(footer, 32)) return false;
    if (std::memcmp(footer, "APETAGEX", 8) != 0) {
        if (fsize < 160) return false;
        uint8_t id3v1[3] = {};
        if (!f.Seek(fsize - 128) || !f.ReadExact(id3v1, 3) || std::memcmp(id3v1, "TAG", 3) != 0) {
            return false;
        }
        footer_pos = fsize - 160;
        if (!f.Seek(footer_pos) || !f.ReadExact(footer, 32) || std::memcmp(footer, "APETAGEX", 8) != 0) {
            return false;
        }
    }

    uint32_t version = ReadLE32(footer + 8);
    uint32_t tag_size = ReadLE32(footer + 12);
    uint32_t item_count = ReadLE32(footer + 16);
    if (version < 2000 || tag_size < 32 || tag_size > kMaxArtworkBytes + 1024u * 1024u ||
        item_count == 0 || item_count > 4096 || footer_pos + 32 < tag_size) {
        return false;
    }

    uint64_t items_pos = footer_pos + 32 - tag_size;
    size_t items_len = tag_size - 32;
    std::vector<uint8_t> buf(items_len);
    if (!f.Seek(items_pos) || !f.ReadExact(buf.data(), items_len)) return false;

    int best_rank = -1;
    std::vector<uint8_t> best_img;
    ArtImageInfo best_info;

    size_t pos = 0;
    for (uint32_t i = 0; i < item_count && pos + 8 < buf.size(); ++i) {
        uint32_t val_size = ReadLE32(buf.data() + pos);
        uint32_t flags = ReadLE32(buf.data() + pos + 4);
        pos += 8;

        size_t key_start = pos;
        while (pos < buf.size() && buf[pos] != 0) ++pos;
        if (pos >= buf.size()) break;
        std::string key(reinterpret_cast<const char*>(buf.data() + key_start), pos - key_start);
        ++pos; // NUL
        if (val_size > buf.size() - pos) break;

        bool is_binary = ((flags >> 1) & 3u) == 1u;
        if (is_binary && val_size > 16) {
            std::string kl = key;
            for (char& ch : kl) {
                if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
            }
            int rank = -1;
            if (kl == "cover art (front)") rank = 100;
            else if (kl == "cover art (other)" || kl == "cover art") rank = 80;
            else if (kl.rfind("cover art", 0) == 0 && kl.find("back") == std::string::npos) rank = 50;
            else if (kl.rfind("cover art", 0) == 0) rank = 20;

            if (rank > best_rank) {
                const uint8_t* val = buf.data() + pos;
                const uint8_t* img_ptr = nullptr;
                size_t img_len = 0;
                ArtImageInfo info;
                // Standard APEv2 binary cover art format: "<filename>\0<raw image bytes>"
                size_t nul_limit = std::min<size_t>(val_size, 512);
                const void* nul = std::memchr(val, 0, nul_limit);
                if (nul) {
                    size_t off = static_cast<size_t>(static_cast<const uint8_t*>(nul) - val) + 1;
                    if (off < val_size && DetectImageFormatAndSize(val + off, val_size - off, info)) {
                        img_ptr = val + off;
                        img_len = val_size - off;
                    }
                }
                if (!img_ptr && DetectImageFormatAndSize(val, val_size, info)) {
                    img_ptr = val;
                    img_len = val_size;
                }
                if (img_ptr) {
                    best_rank = rank;
                    best_img.assign(img_ptr, img_ptr + img_len);
                    best_info = std::move(info);
                    if (best_rank >= 100) break;
                }
            }
        }
        pos += val_size;
    }

    if (best_img.empty()) return false;
    out_bytes = std::move(best_img);
    out_info = std::move(best_info);
    return true;
}

bool ExtractOggArtwork(const ScopedFile& f, std::vector<uint8_t>& out_bytes, ArtImageInfo& out_info) {
    uint64_t fsize = f.Size();
    if (fsize < 32) return false;
    f.Seek(0);

    // Reassemble packet #2 (Vorbis comment header or OpusTags) across up to 512 Ogg pages
    std::vector<uint8_t> packet;
    int packet_index = 0;
    bool got_comment_packet = false;

    for (int page = 0; page < 512 && !got_comment_packet; ++page) {
        uint8_t ph[27] = {};
        if (!f.ReadExact(ph, 27) || std::memcmp(ph, "OggS", 4) != 0) break;
        uint8_t nseg = ph[26];
        uint8_t segs[255] = {};
        if (nseg > 0 && !f.ReadExact(segs, nseg)) break;

        for (uint8_t s = 0; s < nseg; ++s) {
            uint8_t slen = segs[s];
            if (packet_index == 1) {
                if (packet.size() + slen > kMaxArtworkBytes * 2) return false;
                size_t old = packet.size();
                packet.resize(old + slen);
                if (slen > 0 && !f.ReadExact(packet.data() + old, slen)) return false;
            } else if (slen > 0) {
                uint64_t next = f.Tell() + slen;
                if (next > fsize || !f.Seek(next)) return false;
            }
            if (slen < 255) {
                ++packet_index;
                if (packet_index == 2) {
                    got_comment_packet = true;
                    break;
                }
            }
        }
    }

    if (!got_comment_packet || packet.size() < 16) return false;
    size_t pos = 0;
    if (packet.size() >= 7 && std::memcmp(packet.data(), "\x03vorbis", 7) == 0) {
        pos = 7;
    } else if (packet.size() >= 8 && std::memcmp(packet.data(), "OpusTags", 8) == 0) {
        pos = 8;
    } else {
        return false;
    }

    if (pos + 4 > packet.size()) return false;
    uint32_t vendor_len = ReadLE32(packet.data() + pos);
    pos += 4;
    if (vendor_len > packet.size() - pos) return false;
    pos += vendor_len;
    if (pos + 4 > packet.size()) return false;
    uint32_t count = ReadLE32(packet.data() + pos);
    pos += 4;

    int best_rank = -1;
    std::vector<uint8_t> best_img;
    ArtImageInfo best_info;

    constexpr char kKey[] = "METADATA_BLOCK_PICTURE=";
    constexpr size_t kKeyLen = sizeof(kKey) - 1;

    for (uint32_t i = 0; i < count && pos + 4 <= packet.size(); ++i) {
        uint32_t clen = ReadLE32(packet.data() + pos);
        pos += 4;
        if (clen > packet.size() - pos) break;
        if (clen > kKeyLen && _strnicmp(reinterpret_cast<const char*>(packet.data() + pos), kKey, kKeyLen) == 0) {
            std::vector<uint8_t> raw;
            if (Base64Decode(reinterpret_cast<const char*>(packet.data() + pos + kKeyLen),
                             clen - kKeyLen, raw)) {
                uint32_t pic_type = 0;
                std::vector<uint8_t> img;
                ArtImageInfo info;
                if (ParseFlacPictureBlock(raw.data(), raw.size(), pic_type, img, info)) {
                    int rank = PictureTypeRank(pic_type);
                    if (rank > best_rank) {
                        best_rank = rank;
                        best_img = std::move(img);
                        best_info = std::move(info);
                        if (best_rank >= 100) break;
                    }
                }
            }
        }
        pos += clen;
    }

    if (best_img.empty()) return false;
    out_bytes = std::move(best_img);
    out_info = std::move(best_info);
    return true;
}

bool FindMp4Atom(const ScopedFile& f,
                 uint64_t start,
                 uint64_t end,
                 const char target[4],
                 uint64_t& out_payload_start,
                 uint64_t& out_payload_end) {
    uint64_t pos = start;
    while (pos <= end && end - pos >= 8) {
        uint8_t hdr[8] = {};
        if (!f.Seek(pos) || !f.ReadExact(hdr, 8)) return false;
        uint64_t sz = ReadBE32(hdr);
        uint64_t hdr_len = 8;
        if (sz == 1) {
            uint8_t ext[8] = {};
            if (end - pos < 16 || !f.ReadExact(ext, 8)) return false;
            sz = ReadBE64(ext);
            hdr_len = 16;
        } else if (sz == 0) {
            sz = end - pos;
        }
        if (sz < hdr_len || sz > end - pos) return false;
        if (std::memcmp(hdr + 4, target, 4) == 0) {
            out_payload_start = pos + hdr_len;
            out_payload_end = pos + sz;
            return true;
        }
        pos += sz;
    }
    return false;
}

bool ExtractMp4Artwork(const ScopedFile& f, std::vector<uint8_t>& out_bytes, ArtImageInfo& out_info) {
    uint64_t fsize = f.Size();
    if (fsize < 32) return false;

    uint64_t s = 0, e = fsize;
    if (!FindMp4Atom(f, s, e, "moov", s, e)) return false;
    if (!FindMp4Atom(f, s, e, "udta", s, e)) return false;
    if (!FindMp4Atom(f, s, e, "meta", s, e)) return false;
    if (e - s < 4) return false;
    s += 4; // FullBox version + flags
    if (!FindMp4Atom(f, s, e, "ilst", s, e)) return false;
    if (!FindMp4Atom(f, s, e, "covr", s, e)) return false;

    uint64_t ds = 0, de = 0;
    if (!FindMp4Atom(f, s, e, "data", ds, de)) return false;
    if (de - ds <= 8) return false;
    uint64_t img_len = (de - ds) - 8;
    if (img_len > kMaxArtworkBytes) return false;

    std::vector<uint8_t> img(static_cast<size_t>(img_len));
    if (!f.Seek(ds + 8) || !f.ReadExact(img.data(), img.size())) return false;

    ArtImageInfo info;
    if (!DetectImageFormatAndSize(img.data(), img.size(), info)) return false;
    out_bytes = std::move(img);
    out_info = std::move(info);
    return true;
}

bool ParseAsfPicturePayload(const uint8_t* data,
                            size_t len,
                            uint32_t& out_pic_type,
                            std::vector<uint8_t>& out_img,
                            ArtImageInfo& out_info) {
    if (len < 12) return false;
    out_pic_type = data[0];
    uint32_t data_len = ReadLE32(data + 1);
    if (data_len == 0 || data_len > kMaxArtworkBytes) return false;
    size_t pos = 5;
    // Skip UTF-16LE NUL-terminated MIME string
    while (pos + 1 < len && !(data[pos] == 0 && data[pos + 1] == 0)) pos += 2;
    if (pos + 1 >= len) return false;
    pos += 2;
    // Skip UTF-16LE NUL-terminated description string
    while (pos + 1 < len && !(data[pos] == 0 && data[pos + 1] == 0)) pos += 2;
    if (pos + 1 >= len) return false;
    pos += 2;
    if (data_len > len - pos) return false;

    ArtImageInfo info;
    if (!DetectImageFormatAndSize(data + pos, data_len, info)) return false;
    out_img.assign(data + pos, data + pos + data_len);
    out_info = std::move(info);
    return true;
}

bool IsUtf16EqAscii(const uint8_t* utf16_bytes, size_t byte_len, const wchar_t* target) {
    size_t wlen = byte_len / 2;
    while (wlen > 0 && ReadLE16(utf16_bytes + (wlen - 1) * 2) == 0) --wlen;
    size_t tlen = wcslen(target);
    if (wlen != tlen) return false;
    for (size_t i = 0; i < wlen; ++i) {
        wchar_t a = static_cast<wchar_t>(ReadLE16(utf16_bytes + i * 2));
        if (towlower(a) != towlower(target[i])) return false;
    }
    return true;
}

bool ExtractAsfArtwork(const ScopedFile& f, std::vector<uint8_t>& out_bytes, ArtImageInfo& out_info) {
    static const uint8_t kGuidHeader[16] = {
        0x30,0x26,0xB2,0x75,0x8E,0x66,0xCF,0x11,0xA6,0xD9,0x00,0xAA,0x00,0x62,0xCE,0x6C};
    static const uint8_t kGuidExtContent[16] = {
        0x40,0xA4,0xD0,0xD2,0x07,0xE3,0xD2,0x11,0x97,0xF0,0x00,0xA0,0xC9,0x5E,0xA8,0x50};
    static const uint8_t kGuidHeaderExt[16] = {
        0xB5,0x03,0xBF,0x5F,0x2E,0xA9,0xCF,0x11,0x8E,0xE3,0x00,0xC0,0x0C,0x20,0x53,0x65};
    static const uint8_t kGuidMetadata[16] = {
        0xEA,0xCB,0xF8,0xC5,0xAF,0x5B,0x77,0x48,0x84,0x67,0xAA,0x8C,0x44,0xFA,0x4C,0xCA};
    static const uint8_t kGuidMetadataLib[16] = {
        0x94,0x1C,0x23,0x44,0x98,0x94,0xD1,0x49,0xA1,0x41,0x1D,0x13,0x4E,0x45,0x70,0x54};

    uint64_t fsize = f.Size();
    if (fsize < 30) return false;
    f.Seek(0);

    uint8_t top[30] = {};
    if (!f.ReadExact(top, 30) || std::memcmp(top, kGuidHeader, 16) != 0) return false;
    uint64_t hdr_size = ReadLE64(top + 16);
    if (hdr_size < 30 || hdr_size > fsize || hdr_size > kMaxArtworkBytes + 2u * 1024u * 1024u) {
        return false;
    }

    int best_rank = -1;
    std::vector<uint8_t> best_img;
    ArtImageInfo best_info;

    auto consider_pic = [&](const uint8_t* payload, size_t plen) {
        uint32_t pic_type = 0;
        std::vector<uint8_t> img;
        ArtImageInfo info;
        if (ParseAsfPicturePayload(payload, plen, pic_type, img, info)) {
            int rank = PictureTypeRank(pic_type);
            if (rank > best_rank) {
                best_rank = rank;
                best_img = std::move(img);
                best_info = std::move(info);
            }
        }
    };

    auto parse_metadata_records = [&](const uint8_t* data, size_t len) {
        if (len < 2) return;
        uint16_t cnt = ReadLE16(data);
        size_t p = 2;
        for (uint16_t i = 0; i < cnt && p + 12 <= len; ++i) {
            uint16_t name_len = ReadLE16(data + p + 4);
            uint16_t dtype = ReadLE16(data + p + 6);
            uint32_t dlen = ReadLE32(data + p + 8);
            p += 12;
            if (name_len > len - p) break;
            const uint8_t* name_ptr = data + p;
            p += name_len;
            if (dlen > len - p) break;
            if (dtype == 1 && IsUtf16EqAscii(name_ptr, name_len, L"WM/Picture")) {
                consider_pic(data + p, dlen);
                if (best_rank >= 100) return;
            }
            p += dlen;
        }
    };

    uint64_t pos = 30;
    while (pos <= hdr_size && hdr_size - pos >= 24 && best_rank < 100) {
        uint8_t oh[24] = {};
        if (!f.Seek(pos) || !f.ReadExact(oh, 24)) break;
        uint64_t osize = ReadLE64(oh + 16);
        if (osize < 24 || osize > hdr_size - pos) break;

        if (std::memcmp(oh, kGuidExtContent, 16) == 0 && osize <= kMaxArtworkBytes + 1024u * 1024u) {
            std::vector<uint8_t> buf(static_cast<size_t>(osize - 24));
            if (f.ReadExact(buf.data(), buf.size()) && buf.size() >= 2) {
                uint16_t cnt = ReadLE16(buf.data());
                size_t p = 2;
                for (uint16_t i = 0; i < cnt && p + 2 <= buf.size(); ++i) {
                    uint16_t name_len = ReadLE16(buf.data() + p);
                    p += 2;
                    if (name_len > buf.size() - p) break;
                    const uint8_t* name_ptr = buf.data() + p;
                    p += name_len;
                    if (p + 4 > buf.size()) break;
                    uint16_t vtype = ReadLE16(buf.data() + p);
                    uint16_t vlen = ReadLE16(buf.data() + p + 2);
                    p += 4;
                    if (vlen > buf.size() - p) break;
                    if (vtype == 1 && IsUtf16EqAscii(name_ptr, name_len, L"WM/Picture")) {
                        consider_pic(buf.data() + p, vlen);
                        if (best_rank >= 100) break;
                    }
                    p += vlen;
                }
            }
        } else if (std::memcmp(oh, kGuidHeaderExt, 16) == 0 && osize > 46) {
            uint8_t eh[22] = {};
            if (f.ReadExact(eh, 22)) {
                uint32_t ext_len = ReadLE32(eh + 18);
                uint64_t sub_start = pos + 46;
                uint64_t sub_end = sub_start + std::min<uint64_t>(osize - 46, static_cast<uint64_t>(ext_len));
                uint64_t sp = sub_start;
                while (sp <= sub_end && sub_end - sp >= 24 && best_rank < 100) {
                    uint8_t sh[24] = {};
                    if (!f.Seek(sp) || !f.ReadExact(sh, 24)) break;
                    uint64_t ssize = ReadLE64(sh + 16);
                    if (ssize < 24 || ssize > sub_end - sp) break;
                    if ((std::memcmp(sh, kGuidMetadata, 16) == 0 ||
                         std::memcmp(sh, kGuidMetadataLib, 16) == 0) &&
                        ssize <= kMaxArtworkBytes + 1024u * 1024u) {
                        std::vector<uint8_t> sbuf(static_cast<size_t>(ssize - 24));
                        if (f.ReadExact(sbuf.data(), sbuf.size())) {
                            parse_metadata_records(sbuf.data(), sbuf.size());
                        }
                    }
                    sp += ssize;
                }
            }
        }

        pos += osize;
    }

    if (best_img.empty()) return false;
    out_bytes = std::move(best_img);
    out_info = std::move(best_info);
    return true;
}

// ---- Folder / subfolder candidate ranking helpers ----

std::vector<std::wstring> TokenizeLowerW(const std::wstring& s) {
    std::wstring low = ToLowerW(s);
    std::vector<std::wstring> toks;
    std::wstring cur;
    for (wchar_t ch : low) {
        if (std::iswalnum(ch)) {
            cur.push_back(ch);
        } else if (!cur.empty()) {
            toks.push_back(std::move(cur));
            cur.clear();
        }
    }
    if (!cur.empty()) toks.push_back(std::move(cur));
    return toks;
}

bool HasAnyToken(const std::vector<std::wstring>& toks, const std::initializer_list<const wchar_t*>& words) {
    for (const auto& t : toks) {
        for (const wchar_t* w : words) {
            if (t == w) return true;
        }
    }
    return false;
}

bool IsRejectFrontScan(const std::vector<std::wstring>& toks) {
    return HasAnyToken(toks, {
        L"back", L"rear", L"tray", L"inlay", L"inside", L"inner", L"spine",
        L"matrix", L"cd", L"cd1", L"cd2", L"disc", L"disc1", L"disc2", L"disk",
        L"label", L"obi", L"insert", L"booklet", L"media", L"side",
        L"зад", L"задняя", L"диск", L"буклет", L"вкладыш", L"разворот"
    });
}

bool IsNumberOneScanStem(const std::wstring& stem_lower) {
    if (stem_lower == L"1" || stem_lower == L"01" || stem_lower == L"001" ||
        stem_lower == L"image1" || stem_lower == L"image01" || stem_lower == L"image001" ||
        stem_lower == L"img1" || stem_lower == L"img01" || stem_lower == L"img001" ||
        stem_lower == L"scan1" || stem_lower == L"scan01" || stem_lower == L"scan001" ||
        stem_lower == L"pic1" || stem_lower == L"pic01" || stem_lower == L"page1" ||
        stem_lower == L"page01" || stem_lower == L"cover1" || stem_lower == L"cover01" ||
        stem_lower == L"front1" || stem_lower == L"front01") {
        return true;
    }
    return false;
}

bool IsArtworkSubdirName(const std::wstring& name_lower) {
    return name_lower == L"cover" || name_lower == L"covers" ||
           name_lower == L"artwork" || name_lower == L"art" ||
           name_lower == L"scans" || name_lower == L"scan" ||
           name_lower == L"images" || name_lower == L"booklet" ||
           name_lower == L"booklets" || name_lower == L"front" ||
           name_lower == L"обложка" || name_lower == L"обложки" ||
           name_lower == L"сканы";
}

struct DirImageEntry {
    std::wstring path;
    std::wstring stem_lower;
    std::wstring ext_lower;
    uint64_t size = 0;
};

std::vector<DirImageEntry> EnumImagesInDir(const std::wstring& dir) {
    std::vector<DirImageEntry> out;
    if (dir.empty()) return out;
    std::wstring pattern = dir;
    if (pattern.back() != L'\\' && pattern.back() != L'/') pattern += L'\\';
    pattern += L"*";

    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        std::wstring name(fd.cFileName);
        std::wstring ext = GetLowerExtNoDot(name);
        if (!IsSupportedImageExt(ext)) continue;
        uint64_t sz = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
        if (sz == 0 || sz > kMaxArtworkBytes) continue;

        DirImageEntry e;
        e.path = dir;
        if (e.path.back() != L'\\' && e.path.back() != L'/') e.path += L'\\';
        e.path += name;
        e.stem_lower = ToLowerW(GetFileStemW(name));
        e.ext_lower = std::move(ext);
        e.size = sz;
        out.push_back(std::move(e));
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    // Deterministic alphabetical order for tie-breaking
    std::sort(out.begin(), out.end(), [](const DirImageEntry& a, const DirImageEntry& b) {
        return a.stem_lower < b.stem_lower;
    });
    return out;
}

} // namespace

bool DetectImageFormatAndSize(const uint8_t* data, size_t len, ArtImageInfo& out) {
    out = ArtImageInfo{};
    if (!data || len < 12) return false;

    // PNG: 89 50 4E 47 0D 0A 1A 0A
    if (len >= 24 &&
        data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G' &&
        data[4] == 0x0D && data[5] == 0x0A && data[6] == 0x1A && data[7] == 0x0A) {
        out.ext = L"png";
        if (std::memcmp(data + 12, "IHDR", 4) == 0) {
            out.width = ReadBE32(data + 16);
            out.height = ReadBE32(data + 20);
        }
        return true;
    }

    // JPEG: FF D8 FF
    if (data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) {
        out.ext = L"jpg";
        size_t pos = 2;
        while (pos + 4 <= len) {
            if (data[pos] != 0xFF) break;
            while (pos < len && data[pos] == 0xFF) ++pos;
            if (pos >= len) break;
            uint8_t marker = data[pos++];
            if (marker == 0xD9 || marker == 0xDA) break; // EOI / SOS
            if (marker == 0x01 || (marker >= 0xD0 && marker <= 0xD8)) continue;
            if (pos + 2 > len) break;
            uint16_t seg_len = ReadBE16(data + pos);
            if (seg_len < 2 || pos + seg_len > len) break;
            if ((marker >= 0xC0 && marker <= 0xC3) ||
                (marker >= 0xC5 && marker <= 0xC7) ||
                (marker >= 0xC9 && marker <= 0xCB) ||
                (marker >= 0xCD && marker <= 0xCF)) {
                if (seg_len >= 7) {
                    out.height = ReadBE16(data + pos + 3);
                    out.width = ReadBE16(data + pos + 5);
                }
                break;
            }
            pos += seg_len;
        }
        return true;
    }

    // GIF: GIF87a / GIF89a
    if (len >= 10 &&
        (std::memcmp(data, "GIF87a", 6) == 0 || std::memcmp(data, "GIF89a", 6) == 0)) {
        out.ext = L"gif";
        out.width = ReadLE16(data + 6);
        out.height = ReadLE16(data + 8);
        return true;
    }

    // BMP: 'B' 'M'
    if (len >= 26 && data[0] == 'B' && data[1] == 'M') {
        uint32_t dib_size = ReadLE32(data + 14);
        if (dib_size >= 40) {
            out.ext = L"bmp";
            int32_t w = static_cast<int32_t>(ReadLE32(data + 18));
            int32_t h = static_cast<int32_t>(ReadLE32(data + 22));
            out.width = (w < 0) ? (0u - static_cast<uint32_t>(w)) : static_cast<uint32_t>(w);
            out.height = (h < 0) ? (0u - static_cast<uint32_t>(h)) : static_cast<uint32_t>(h);
            return true;
        } else if (dib_size == 12 && len >= 22) {
            out.ext = L"bmp";
            out.width = ReadLE16(data + 18);
            out.height = ReadLE16(data + 20);
            return true;
        }
    }

    // WebP: RIFF....WEBP
    if (len >= 30 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "WEBP", 4) == 0) {
        out.ext = L"webp";
        if (std::memcmp(data + 12, "VP8X", 4) == 0 && len >= 30) {
            out.width = (static_cast<uint32_t>(data[24]) |
                         (static_cast<uint32_t>(data[25]) << 8) |
                         (static_cast<uint32_t>(data[26]) << 16)) + 1;
            out.height = (static_cast<uint32_t>(data[27]) |
                          (static_cast<uint32_t>(data[28]) << 8) |
                          (static_cast<uint32_t>(data[29]) << 16)) + 1;
        } else if (std::memcmp(data + 12, "VP8 ", 4) == 0 && len >= 30) {
            out.width = ReadLE16(data + 26) & 0x3FFFu;
            out.height = ReadLE16(data + 28) & 0x3FFFu;
        } else if (std::memcmp(data + 12, "VP8L", 4) == 0 && len >= 25) {
            uint32_t bits = ReadLE32(data + 21);
            out.width = (bits & 0x3FFFu) + 1;
            out.height = ((bits >> 14) & 0x3FFFu) + 1;
        }
        return true;
    }

    return false;
}

bool ProbeImageFileHeader(const std::wstring& path, ArtImageInfo& out) {
    out = ArtImageInfo{};
    ScopedFile f(path);
    if (!f.Valid()) return false;
    uint64_t fsize = f.Size();
    if (fsize < 12 || fsize > kMaxArtworkBytes) return false;

    size_t to_read = static_cast<size_t>(std::min<uint64_t>(fsize, 65536));
    std::vector<uint8_t> buf(to_read);
    size_t got = f.ReadUpTo(buf.data(), to_read);
    if (got < 12) return false;
    return DetectImageFormatAndSize(buf.data(), got, out);
}

bool LoadImageFile(const std::wstring& path, std::vector<uint8_t>& out_bytes, ArtImageInfo& out_info) {
    out_bytes.clear();
    out_info = ArtImageInfo{};
    ScopedFile f(path);
    if (!f.Valid()) return false;
    uint64_t fsize = f.Size();
    if (fsize < 12 || fsize > kMaxArtworkBytes) return false;

    std::vector<uint8_t> buf(static_cast<size_t>(fsize));
    if (!f.ReadExact(buf.data(), buf.size())) return false;
    ArtImageInfo info;
    if (!DetectImageFormatAndSize(buf.data(), buf.size(), info)) return false;

    out_bytes = std::move(buf);
    out_info = std::move(info);
    return true;
}

bool ExtractEmbeddedArtwork(const std::wstring& audio_path,
                            std::vector<uint8_t>& out_bytes,
                            ArtImageInfo& out_info) {
    out_bytes.clear();
    out_info = ArtImageInfo{};
    if (audio_path.empty()) return false;

    ScopedFile f(audio_path);
    if (!f.Valid() || f.Size() < 16) return false;

    std::wstring ext = GetLowerExtNoDot(audio_path);
    if (ext == L"flac" || ext == L"fla") {
        if (ExtractFlacArtwork(f, out_bytes, out_info)) return true;
        return ExtractId3v2Artwork(f, out_bytes, out_info);
    }
    if (ext == L"tak" || ext == L"wv" || ext == L"ape" || ext == L"mpc" || ext == L"mp+") {
        if (ExtractApev2Artwork(f, out_bytes, out_info)) return true;
        return ExtractId3v2Artwork(f, out_bytes, out_info);
    }
    if (ext == L"wma" || ext == L"asf") {
        return ExtractAsfArtwork(f, out_bytes, out_info);
    }
    if (ext == L"ogg" || ext == L"oga" || ext == L"opus") {
        return ExtractOggArtwork(f, out_bytes, out_info);
    }
    if (ext == L"m4a" || ext == L"mp4" || ext == L"m4b" || ext == L"aac") {
        if (ExtractMp4Artwork(f, out_bytes, out_info)) return true;
        return ExtractId3v2Artwork(f, out_bytes, out_info);
    }
    if (ext == L"wav") {
        if (ExtractWavId3Artwork(f, out_bytes, out_info)) return true;
        return ExtractApev2Artwork(f, out_bytes, out_info);
    }
    if (ext == L"mp3" || ext == L"mp2" || ext == L"tta") {
        if (ExtractId3v2Artwork(f, out_bytes, out_info)) return true;
        return ExtractApev2Artwork(f, out_bytes, out_info);
    }

    // Unknown extension: sniff leading magic bytes and trailing APEv2
    uint8_t sig[12] = {};
    if (f.ReadExact(sig, 12)) {
        if (std::memcmp(sig, "fLaC", 4) == 0 && ExtractFlacArtwork(f, out_bytes, out_info)) return true;
        if (std::memcmp(sig, "ID3", 3) == 0 && ExtractId3v2Artwork(f, out_bytes, out_info)) return true;
        if (std::memcmp(sig, "RIFF", 4) == 0 && std::memcmp(sig + 8, "WAVE", 4) == 0 &&
            ExtractWavId3Artwork(f, out_bytes, out_info)) return true;
        if (std::memcmp(sig, "OggS", 4) == 0 && ExtractOggArtwork(f, out_bytes, out_info)) return true;
        if (std::memcmp(sig + 4, "ftyp", 4) == 0 && ExtractMp4Artwork(f, out_bytes, out_info)) return true;
        if (sig[0] == 0x30 && sig[1] == 0x26 && sig[2] == 0xB2 && sig[3] == 0x75 &&
            ExtractAsfArtwork(f, out_bytes, out_info)) return true;
    }
    return ExtractApev2Artwork(f, out_bytes, out_info);
}

std::wstring ComputeWacupArtCacheHash(const std::wstring& artist, const std::wstring& album) {
    std::wstring combined = artist + album;
    Sha1State sha;
    // Hash UTF-16LE bytes of (artist + album) with no BOM and no NUL terminator (matches WACUP metadata.w5s)
    static_assert(sizeof(wchar_t) == 2, "Windows UTF-16LE wchar_t expected");
    if (!combined.empty()) {
        sha.Update(combined.data(), combined.size() * sizeof(wchar_t));
    }
    auto digest = sha.Final();
    static constexpr wchar_t kHex[] = L"0123456789abcdef";
    std::wstring out;
    out.reserve(40);
    for (uint8_t b : digest) {
        out.push_back(kHex[b >> 4]);
        out.push_back(kHex[b & 0x0F]);
    }
    return out;
}

bool FindInWacupArtCache(const std::wstring& ini_dir,
                         const std::wstring& artist,
                         const std::wstring& album_artist,
                         const std::wstring& album,
                         std::wstring& out_path,
                         ArtImageInfo* out_info) {
    out_path.clear();
    if (ini_dir.empty() || album.empty()) return false;

    std::wstring cache_dir = ini_dir;
    while (!cache_dir.empty() && (cache_dir.back() == L'\\' || cache_dir.back() == L'/')) {
        cache_dir.pop_back();
    }
    cache_dir += L"\\Plugins\\artcache\\";

    std::vector<std::pair<std::wstring, std::wstring>> pairs;
    auto push_pair = [&](const std::wstring& a, const std::wstring& alb) {
        if (alb.empty()) return;
        for (const auto& p : pairs) {
            if (p.first == a && p.second == alb) return;
        }
        pairs.emplace_back(a, alb);
    };

    push_pair(album_artist, album);
    push_pair(artist, album);
    push_pair(TrimW(album_artist), TrimW(album));
    push_pair(TrimW(artist), TrimW(album));
    push_pair(L"", album);

    static constexpr const wchar_t* kExts[] = {L".jpg", L".jpeg", L".png", L".webp", L".bmp"};
    for (const auto& p : pairs) {
        std::wstring hash = ComputeWacupArtCacheHash(p.first, p.second);
        for (const wchar_t* ext : kExts) {
            std::wstring cand = cache_dir + hash + ext;
            ArtImageInfo info;
            if (ProbeImageFileHeader(cand, info)) {
                out_path = std::move(cand);
                if (out_info) *out_info = std::move(info);
                return true;
            }
        }
    }
    return false;
}

bool FindFolderCoverImage(const std::wstring& dir,
                          const std::wstring& file_stem,
                          const std::wstring& album_title,
                          std::wstring& out_path,
                          ArtImageInfo* out_info) {
    out_path.clear();
    auto imgs = EnumImagesInDir(dir);
    if (imgs.empty()) return false;

    const std::wstring stem_low = ToLowerW(TrimW(file_stem));
    const std::wstring alb_low = ToLowerW(TrimW(album_title));
    const std::wstring dir_low = ToLowerW(TrimW(GetLastPathSegmentW(dir)));

    struct ScoredCandidate {
        int score = 0;
        const DirImageEntry* entry = nullptr;
    };
    std::vector<ScoredCandidate> candidates;
    candidates.reserve(imgs.size());

    for (const auto& img : imgs) {
        int score = 0;
        const std::wstring& s = img.stem_lower;
        if (s == L"folder" || s == L"cover" || s == L"front") {
            score = 100;
        } else if (s == L"front cover" || s == L"cover front" || s == L"albumart" ||
                   s == L"albumartlarge" || s == L"album") {
            score = 95;
        } else if (!stem_low.empty() && s == stem_low) {
            score = 90;
        } else if (!alb_low.empty() && s == alb_low) {
            score = 88;
        } else if (!dir_low.empty() && s == dir_low) {
            score = 85;
        } else if (s == L"albumartsmall" || s == L"thumb" || s == L"artwork") {
            score = 75;
        } else if (imgs.size() == 1) {
            score = 70;
        } else {
            auto toks = TokenizeLowerW(s);
            if (!IsRejectFrontScan(toks)) {
                if (HasAnyToken(toks, {L"front", L"cover", L"folder"})) score = 82;
                else if (IsNumberOneScanStem(s)) score = 60;
                else score = 30;
            } else {
                score = 5;
            }
        }

        if (score >= 20) {
            candidates.push_back({score, &img});
        }
    }

    std::stable_sort(candidates.begin(), candidates.end(),
                     [](const ScoredCandidate& a, const ScoredCandidate& b) {
                         return a.score > b.score;
                     });

    for (const auto& cand : candidates) {
        ArtImageInfo info;
        if (ProbeImageFileHeader(cand.entry->path, info)) {
            out_path = cand.entry->path;
            if (out_info) *out_info = std::move(info);
            return true;
        }
    }
    return false;
}

void FindSubfolderCoverImages(const std::wstring& dir,
                              const std::wstring& album_title,
                              std::wstring& out_front_path,
                              ArtImageInfo* out_front_info,
                              std::wstring& out_fallback_path,
                              ArtImageInfo* out_fallback_info) {
    out_front_path.clear();
    out_fallback_path.clear();
    if (dir.empty()) return;

    std::wstring base = dir;
    if (base.back() != L'\\' && base.back() != L'/') base += L'\\';

    std::vector<std::wstring> subdirs;
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW((base + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0) continue;
        if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
        std::wstring sub_low = ToLowerW(fd.cFileName);
        if (IsArtworkSubdirName(sub_low)) {
            subdirs.push_back(base + fd.cFileName);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);

    if (subdirs.empty()) return;
    std::sort(subdirs.begin(), subdirs.end());

    const std::wstring alb_low = ToLowerW(TrimW(album_title));

    int best_tier_a_score = -1;
    std::wstring best_tier_a_path;
    ArtImageInfo best_tier_a_info;

    int best_tier_c_score = -1;
    std::wstring best_tier_c_path;
    ArtImageInfo best_tier_c_info;

    for (const auto& sub : subdirs) {
        auto imgs = EnumImagesInDir(sub);
        for (const auto& img : imgs) {
            const std::wstring& s = img.stem_lower;
            auto toks = TokenizeLowerW(s);
            const bool rejected = IsRejectFrontScan(toks);

            int tier_a_score = -1;
            if (!rejected) {
                if (s == L"front" || s == L"cover" || s == L"folder" ||
                    s == L"front cover" || s == L"cover front") {
                    tier_a_score = 100;
                } else if (!alb_low.empty() && s == alb_low) {
                    tier_a_score = 95;
                } else if (HasAnyToken(toks, {L"front", L"cover", L"folder", L"обложка"})) {
                    tier_a_score = 90;
                } else if (IsNumberOneScanStem(s)) {
                    tier_a_score = 80;
                } else if (imgs.size() == 1) {
                    tier_a_score = 75;
                }
            }

            if (tier_a_score > best_tier_a_score) {
                ArtImageInfo info;
                if (ProbeImageFileHeader(img.path, info)) {
                    if (info.IsNearSquare()) {
                        best_tier_a_score = tier_a_score;
                        best_tier_a_path = img.path;
                        best_tier_a_info = info;
                    } else if (tier_a_score > best_tier_c_score) {
                        // Wide/tall spread (e.g. front+back double scan): keep as strong Tier C
                        best_tier_c_score = tier_a_score;
                        best_tier_c_path = img.path;
                        best_tier_c_info = info;
                    }
                }
            }

            // Tier C fallback scoring (covers booklets, CD labels, back covers when no front cover exists)
            int tier_c_score = 20;
            if (HasAnyToken(toks, {L"front", L"cover", L"folder"})) {
                tier_c_score = 70;
            } else if (HasAnyToken(toks, {L"booklet", L"буклет"})) {
                // Prefer page 1 ("booklet 1-40", "booklet 01", "booklet1") over interior pages
                bool is_first_page = HasAnyToken(toks, {L"1", L"01", L"001"}) ||
                                     s.find(L"booklet1") != std::wstring::npos ||
                                     s.find(L"booklet01") != std::wstring::npos;
                tier_c_score = is_first_page ? 65 : 25;
            } else if (!rejected) {
                tier_c_score = 50;
            } else if (HasAnyToken(toks, {L"cd", L"cd1", L"disc", L"disc1", L"disk", L"диск"})) {
                tier_c_score = 35;
            } else if (HasAnyToken(toks, {L"back", L"rear", L"inlay", L"tray"})) {
                tier_c_score = 15;
            }

            if (tier_c_score > best_tier_c_score) {
                ArtImageInfo info;
                if (ProbeImageFileHeader(img.path, info)) {
                    best_tier_c_score = tier_c_score;
                    best_tier_c_path = img.path;
                    best_tier_c_info = info;
                }
            }
        }
    }

    if (!best_tier_a_path.empty()) {
        out_front_path = std::move(best_tier_a_path);
        if (out_front_info) *out_front_info = std::move(best_tier_a_info);
    }
    if (!best_tier_c_path.empty()) {
        out_fallback_path = std::move(best_tier_c_path);
        if (out_fallback_info) *out_fallback_info = std::move(best_tier_c_info);
    }
}

bool ResolveStandaloneAudioAlbumArt(const std::wstring& audio_path,
                                    const std::wstring& ini_dir,
                                    const std::wstring& artist,
                                    const std::wstring& album_artist,
                                    const std::wstring& album,
                                    std::vector<uint8_t>& out_bytes,
                                    ArtImageInfo& out_info) {
    out_bytes.clear();
    out_info = ArtImageInfo{};
    if (audio_path.empty()) return false;

    // 1. Embedded artwork inside the audio file itself
    if (ExtractEmbeddedArtwork(audio_path, out_bytes, out_info)) {
        return true;
    }

    // 2. Same-folder cover art
    std::wstring dir = GetDirPathW(audio_path);
    std::wstring stem = GetFileStemW(audio_path);
    std::wstring path;
    if (FindFolderCoverImage(dir, stem, album, path)) {
        if (LoadImageFile(path, out_bytes, out_info)) return true;
    }

    // 3. Dedicated artwork subfolder (Tier A strong front cover)
    std::wstring sub_front, sub_fallback;
    FindSubfolderCoverImages(dir, album, sub_front, nullptr, sub_fallback, nullptr);
    if (!sub_front.empty() && LoadImageFile(sub_front, out_bytes, out_info)) {
        return true;
    }

    // 4. Existing WACUP artcache entry (Tier B, read-only)
    std::wstring cache_path;
    if (FindInWacupArtCache(ini_dir, artist, album_artist, album, cache_path)) {
        if (LoadImageFile(cache_path, out_bytes, out_info)) return true;
    }

    // 5. Dedicated artwork subfolder fallback scan (Tier C)
    if (!sub_fallback.empty() && LoadImageFile(sub_fallback, out_bytes, out_info)) {
        return true;
    }

    return false;
}

} // namespace albumart
