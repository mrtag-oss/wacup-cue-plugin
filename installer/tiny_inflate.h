#pragma once

#include <cstdint>
#include <cstring>
#include <vector>

namespace wacup_setup {

// Compact, zero-dependency RFC 1951 raw DEFLATE decompressor.
// Matches .NET System.IO.Compression.DeflateStream output directly.
namespace tiny_inflate {

struct BitReader {
    const uint8_t* data = nullptr;
    size_t size = 0;
    size_t pos = 0;
    uint32_t buf = 0;
    int cnt = 0;

    bool Ensure(int n) {
        while (cnt < n) {
            if (pos >= size) return false;
            buf |= static_cast<uint32_t>(data[pos++]) << cnt;
            cnt += 8;
        }
        return true;
    }

    bool ReadBits(int n, uint32_t& out) {
        if (n == 0) {
            out = 0;
            return true;
        }
        if (!Ensure(n)) return false;
        out = buf & ((1u << n) - 1u);
        buf >>= n;
        cnt -= n;
        return true;
    }

    void AlignByte() {
        int drop = cnt & 7;
        buf >>= drop;
        cnt -= drop;
    }

    bool ReadAlignedBytes(uint8_t* dst, size_t n) {
        AlignByte();
        while (n > 0 && cnt >= 8) {
            *dst++ = static_cast<uint8_t>(buf & 0xFFu);
            buf >>= 8;
            cnt -= 8;
            --n;
        }
        if (n > size - pos) return false;
        if (n > 0) {
            std::memcpy(dst, data + pos, n);
            pos += n;
        }
        return true;
    }
};

struct HuffTree {
    static constexpr int kMaxBits = 15;
    static constexpr int kMaxSyms = 320;
    int count[kMaxBits + 1] = {};
    uint16_t sym[kMaxSyms] = {};

    bool Build(const uint8_t* lengths, int num_syms) {
        if (num_syms <= 0 || num_syms > kMaxSyms) return false;
        std::memset(count, 0, sizeof(count));
        for (int i = 0; i < num_syms; ++i) {
            if (lengths[i] > kMaxBits) return false;
            ++count[lengths[i]];
        }
        if (count[0] == num_syms) return true;  // Empty tree (allowed for unused dist tree)

        int left = 1;
        for (int len = 1; len <= kMaxBits; ++len) {
            left <<= 1;
            left -= count[len];
            if (left < 0) return false;  // Over-subscribed
        }

        int offs[kMaxBits + 1] = {};
        for (int len = 1; len < kMaxBits; ++len) {
            offs[len + 1] = offs[len] + count[len];
        }
        for (int i = 0; i < num_syms; ++i) {
            if (lengths[i] != 0) {
                sym[offs[lengths[i]]++] = static_cast<uint16_t>(i);
            }
        }
        return true;
    }

    bool Decode(BitReader& br, int& out_sym) const {
        int code = 0;
        int first = 0;
        int index = 0;
        for (int len = 1; len <= kMaxBits; ++len) {
            uint32_t bit = 0;
            if (!br.ReadBits(1, bit)) return false;
            code |= static_cast<int>(bit);
            int c = count[len];
            if (code - c < first) {
                out_sym = sym[index + (code - first)];
                return true;
            }
            index += c;
            first = (first + c) << 1;
            code <<= 1;
        }
        return false;
    }
};

inline bool InflateRaw(const uint8_t* src, size_t src_len, std::vector<uint8_t>& out,
                       size_t expected_size = 0, size_t max_output_size = 0) {
    out.clear();
    if (expected_size > 0) {
        size_t reserve_sz = (max_output_size > 0 && expected_size > max_output_size)
                                ? max_output_size
                                : expected_size;
        out.reserve(reserve_sz);
    }

    static const uint16_t kLenBase[29] = {
        3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
        31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const uint8_t kLenExtra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
        2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const uint16_t kDistBase[30] = {
        1,    2,    3,    4,    5,    7,    9,    13,    17,    25,
        33,   49,   65,   97,   129,  193,  257,  385,   513,   769,
        1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const uint8_t kDistExtra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3,  3,  4,  4,  5,  5,  6,
        6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    static const uint8_t kClOrder[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};

    BitReader br;
    br.data = src;
    br.size = src_len;

    uint32_t bfinal = 0;
    do {
        uint32_t btype = 0;
        if (!br.ReadBits(1, bfinal) || !br.ReadBits(2, btype)) return false;

        if (btype == 0) {
            uint8_t hdr[4] = {};
            if (!br.ReadAlignedBytes(hdr, 4)) return false;
            uint16_t len = static_cast<uint16_t>(hdr[0] | (static_cast<uint16_t>(hdr[1]) << 8));
            uint16_t nlen = static_cast<uint16_t>(hdr[2] | (static_cast<uint16_t>(hdr[3]) << 8));
            if (static_cast<uint16_t>(~len) != nlen) return false;
            size_t old_sz = out.size();
            if (max_output_size > 0 && static_cast<size_t>(len) > max_output_size - old_sz) return false;
            out.resize(old_sz + len);
            if (len > 0 && !br.ReadAlignedBytes(out.data() + old_sz, len)) return false;
        } else if (btype == 1 || btype == 2) {
            HuffTree lit_tree, dist_tree;
            if (btype == 1) {
                uint8_t ll[288];
                for (int i = 0; i <= 143; ++i) ll[i] = 8;
                for (int i = 144; i <= 255; ++i) ll[i] = 9;
                for (int i = 256; i <= 279; ++i) ll[i] = 7;
                for (int i = 280; i <= 287; ++i) ll[i] = 8;
                uint8_t dl[32];
                for (int i = 0; i < 32; ++i) dl[i] = 5;
                if (!lit_tree.Build(ll, 288) || !dist_tree.Build(dl, 32)) return false;
            } else {
                uint32_t hlit = 0, hdist = 0, hclen = 0;
                if (!br.ReadBits(5, hlit) || !br.ReadBits(5, hdist) || !br.ReadBits(4, hclen)) {
                    return false;
                }
                hlit += 257;
                hdist += 1;
                hclen += 4;
                if (hlit > 286 || hdist > 30) return false;

                uint8_t cl_lens[19] = {};
                for (uint32_t i = 0; i < hclen; ++i) {
                    uint32_t v = 0;
                    if (!br.ReadBits(3, v)) return false;
                    cl_lens[kClOrder[i]] = static_cast<uint8_t>(v);
                }
                HuffTree cl_tree;
                if (!cl_tree.Build(cl_lens, 19)) return false;

                uint8_t all_lens[320] = {};
                uint32_t total = hlit + hdist;
                uint32_t idx = 0;
                while (idx < total) {
                    int sym = 0;
                    if (!cl_tree.Decode(br, sym)) return false;
                    if (sym < 16) {
                        all_lens[idx++] = static_cast<uint8_t>(sym);
                    } else if (sym == 16) {
                        if (idx == 0) return false;
                        uint32_t rep = 0;
                        if (!br.ReadBits(2, rep)) return false;
                        rep += 3;
                        if (idx + rep > total) return false;
                        uint8_t prev = all_lens[idx - 1];
                        for (uint32_t k = 0; k < rep; ++k) all_lens[idx++] = prev;
                    } else if (sym == 17) {
                        uint32_t rep = 0;
                        if (!br.ReadBits(3, rep)) return false;
                        rep += 3;
                        if (idx + rep > total) return false;
                        for (uint32_t k = 0; k < rep; ++k) all_lens[idx++] = 0;
                    } else if (sym == 18) {
                        uint32_t rep = 0;
                        if (!br.ReadBits(7, rep)) return false;
                        rep += 11;
                        if (idx + rep > total) return false;
                        for (uint32_t k = 0; k < rep; ++k) all_lens[idx++] = 0;
                    } else {
                        return false;
                    }
                }
                if (!lit_tree.Build(all_lens, static_cast<int>(hlit)) ||
                    !dist_tree.Build(all_lens + hlit, static_cast<int>(hdist))) {
                    return false;
                }
            }

            while (true) {
                int sym = 0;
                if (!lit_tree.Decode(br, sym)) return false;
                if (sym < 256) {
                    if (max_output_size > 0 && out.size() >= max_output_size) return false;
                    out.push_back(static_cast<uint8_t>(sym));
                } else if (sym == 256) {
                    break;
                } else if (sym <= 285) {
                    int li = sym - 257;
                    uint32_t extra = 0;
                    if (!br.ReadBits(kLenExtra[li], extra)) return false;
                    uint32_t match_len = kLenBase[li] + extra;

                    int dsym = 0;
                    if (!dist_tree.Decode(br, dsym) || dsym >= 30) return false;
                    uint32_t dextra = 0;
                    if (!br.ReadBits(kDistExtra[dsym], dextra)) return false;
                    uint32_t dist = kDistBase[dsym] + dextra;
                    if (dist == 0 || dist > out.size()) return false;
                    if (max_output_size > 0 && static_cast<size_t>(match_len) > max_output_size - out.size()) {
                        return false;
                    }

                    // Byte-by-byte copy handles overlapping matches (dist < match_len) safely
                    out.reserve(out.size() + match_len);
                    for (uint32_t k = 0; k < match_len; ++k) {
                        out.push_back(out[out.size() - dist]);
                    }
                } else {
                    return false;
                }
            }
        } else {
            return false;
        }
    } while (!bfinal);

    return true;
}

}  // namespace tiny_inflate
}  // namespace wacup_setup
