#include "dls_loader.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace midisynth {

namespace {

inline uint16_t ReadLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

inline int16_t ReadLE16S(const uint8_t* p) {
    return static_cast<int16_t>(ReadLE16(p));
}

inline uint32_t ReadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

inline int32_t ReadLE32S(const uint8_t* p) {
    return static_cast<int32_t>(ReadLE32(p));
}

inline void AppendU8(std::vector<uint8_t>& v, uint8_t x) {
    v.push_back(x);
}

inline void AppendU16(std::vector<uint8_t>& v, uint16_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
}

inline void AppendS16(std::vector<uint8_t>& v, int16_t x) {
    AppendU16(v, static_cast<uint16_t>(x));
}

inline void AppendU32(std::vector<uint8_t>& v, uint32_t x) {
    v.push_back(static_cast<uint8_t>(x & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 8) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 16) & 0xFFu));
    v.push_back(static_cast<uint8_t>((x >> 24) & 0xFFu));
}

inline void AppendFourCC(std::vector<uint8_t>& v, const char id[4]) {
    v.insert(v.end(), id, id + 4);
}

inline void AppendFixedStr20(std::vector<uint8_t>& v, const std::string& s) {
    char buf[20] = {};
    size_t n = std::min<size_t>(s.size(), 19);
    if (n > 0) std::memcpy(buf, s.data(), n);
    v.insert(v.end(), buf, buf + 20);
}

inline void AppendChunk(std::vector<uint8_t>& dst, const char id[4], const std::vector<uint8_t>& payload) {
    AppendFourCC(dst, id);
    AppendU32(dst, static_cast<uint32_t>(payload.size()));
    dst.insert(dst.end(), payload.begin(), payload.end());
    if (payload.size() & 1u) dst.push_back(0);
}

inline void AppendList(std::vector<uint8_t>& dst, const char list_type[4], const std::vector<uint8_t>& payload) {
    AppendFourCC(dst, "LIST");
    AppendU32(dst, static_cast<uint32_t>(4 + payload.size()));
    AppendFourCC(dst, list_type);
    dst.insert(dst.end(), payload.begin(), payload.end());
    if (payload.size() & 1u) dst.push_back(0);
}

std::string ReadZStr(const uint8_t* data, size_t len) {
    size_t n = 0;
    while (n < len && data[n] != 0) ++n;
    while (n > 0 && (data[n - 1] == ' ' || data[n - 1] == '\r' || data[n - 1] == '\n')) --n;
    return std::string(reinterpret_cast<const char*>(data), n);
}

// DLS articulation parameters (SF2-mapped units)
struct DlsArticulation {
    bool has_pan = false;
    int16_t pan = 0;  // -500..+500

    bool has_attenuation = false;
    int32_t attenuation_cb = 0;  // Positive centibels (0..1440)

    bool has_eg1_delay = false;
    int16_t eg1_delay = -12000;
    bool has_eg1_attack = false;
    int16_t eg1_attack = -12000;
    bool has_eg1_hold = false;
    int16_t eg1_hold = -12000;
    bool has_eg1_decay = false;
    int16_t eg1_decay = -12000;
    bool has_eg1_sustain = false;
    int16_t eg1_sustain_cb = 0;  // 0 = full sustain, 1000 = silent
    bool has_eg1_release = false;
    int16_t eg1_release = -12000;
    bool has_eg1_key_to_decay = false;
    int16_t eg1_key_to_decay = 0;
    bool has_eg1_key_to_hold = false;
    int16_t eg1_key_to_hold = 0;

    bool has_lfo_freq = false;
    int16_t lfo_freq = 0;
    bool has_lfo_delay = false;
    int16_t lfo_delay = -12000;
    bool has_lfo_to_pitch = false;
    int16_t lfo_to_pitch = 0;

    bool has_filter_fc = false;
    int16_t filter_fc = 13500;
    bool has_filter_q = false;
    int16_t filter_q = 0;
};

struct DlsWsmp {
    bool present = false;
    uint16_t unity_note = 60;
    int16_t fine_tune = 0;
    int32_t attenuation = 0;  // 1/65536 centibel (negative = quieter in DLS)
    bool has_loop = false;
    uint32_t loop_type = 0;   // 0 = forward, 1 = forward+release
    uint32_t loop_start = 0;
    uint32_t loop_length = 0;
};

struct DlsWave {
    std::string name;
    uint32_t sample_rate = 22050;
    std::vector<int16_t> samples;
    DlsWsmp wsmp;
    // Computed SF2 offsets
    uint32_t sf2_start = 0;
    uint32_t sf2_end = 0;
};

struct DlsRegion {
    uint8_t key_lo = 0;
    uint8_t key_hi = 127;
    uint8_t vel_lo = 0;
    uint8_t vel_hi = 127;
    uint16_t key_group = 0;  // Exclusive class (used by drum hi-hats etc.)
    uint32_t table_index = 0;
    DlsWsmp wsmp;
    DlsArticulation art;
};

struct DlsInstrument {
    std::string name;
    uint32_t bank_raw = 0;
    uint32_t program = 0;
    DlsArticulation art;
    std::vector<DlsRegion> regions;
};

int16_t ClampS16(int32_t v, int32_t lo, int32_t hi) {
    if (v < lo) return static_cast<int16_t>(lo);
    if (v > hi) return static_cast<int16_t>(hi);
    return static_cast<int16_t>(v);
}

void ParseWsmp(const uint8_t* data, size_t size, DlsWsmp& out) {
    if (size < 20) return;
    uint32_t cb = ReadLE32(data);
    if (cb < 20 || cb > size) return;
    out.present = true;
    out.unity_note = ReadLE16(data + 4);
    out.fine_tune = ReadLE16S(data + 6);
    out.attenuation = ReadLE32S(data + 8);
    uint32_t c_loops = ReadLE32(data + 16);
    if (c_loops > 0 && cb <= size && size - cb >= 16) {
        uint32_t lcb = ReadLE32(data + cb);
        if (lcb >= 16 && lcb <= size - cb) {
            out.has_loop = true;
            out.loop_type = ReadLE32(data + cb + 4);
            out.loop_start = ReadLE32(data + cb + 8);
            out.loop_length = ReadLE32(data + cb + 12);
        }
    }
}

void ParseArtChunk(const uint8_t* data, size_t size, DlsArticulation& art) {
    if (size < 8) return;
    uint32_t cb = ReadLE32(data);
    uint32_t count = ReadLE32(data + 4);
    if (cb < 8 || cb > size) return;

    size_t max_conns = (size - cb) / 12;
    size_t n = std::min<size_t>(count, max_conns);
    for (size_t i = 0; i < n; ++i) {
        size_t o = static_cast<size_t>(cb) + i * 12;
        uint16_t src = ReadLE16(data + o);
        uint16_t ctl = ReadLE16(data + o + 2);
        uint16_t dst = ReadLE16(data + o + 4);
        int32_t scale = ReadLE32S(data + o + 8);

        // Unmodulated direct parameters (src == CONN_SRC_NONE && ctl == CONN_SRC_NONE)
        if (src == 0x0000 && ctl == 0x0000) {
            int32_t s16 = scale >> 16;
            switch (dst) {
                case 0x0001:  // CONN_DST_ATTENUATION (1/65536 cB, negative = attenuation)
                    art.has_attenuation = true;
                    art.attenuation_cb = std::max<int32_t>(0, std::min<int32_t>(1440, -s16));
                    break;
                case 0x0004:  // CONN_DST_PAN (-500..+500 in 0.1% units)
                    art.has_pan = true;
                    art.pan = ClampS16(s16, -500, 500);
                    break;
                case 0x0104:  // CONN_DST_LFO_FREQUENCY (pitch cents -> SF2 freqModLFO)
                    art.has_lfo_freq = true;
                    art.lfo_freq = ClampS16(s16, -16000, 4500);
                    break;
                case 0x0105:  // CONN_DST_LFO_STARTDELAY (timecents)
                    art.has_lfo_delay = true;
                    art.lfo_delay = ClampS16(s16, -12000, 5000);
                    break;
                case 0x0206:  // CONN_DST_EG1_ATTACKTIME
                    art.has_eg1_attack = true;
                    art.eg1_attack = (scale == static_cast<int32_t>(0x80000000u)) ? -12000 : ClampS16(s16, -12000, 8000);
                    break;
                case 0x0207:  // CONN_DST_EG1_DECAYTIME
                    art.has_eg1_decay = true;
                    art.eg1_decay = (scale == static_cast<int32_t>(0x80000000u)) ? -12000 : ClampS16(s16, -12000, 8000);
                    break;
                case 0x0209:  // CONN_DST_EG1_RELEASETIME
                    art.has_eg1_release = true;
                    art.eg1_release = (scale == static_cast<int32_t>(0x80000000u)) ? -12000 : ClampS16(s16, -12000, 8000);
                    break;
                case 0x020A: {  // CONN_DST_EG1_SUSTAINLEVEL (0..1000 in 0.1% linear amplitude)
                    art.has_eg1_sustain = true;
                    double pct = static_cast<double>(scale) / (1000.0 * 65536.0);
                    if (pct <= 0.0001) {
                        art.eg1_sustain_cb = 1000;
                    } else if (pct >= 1.0) {
                        art.eg1_sustain_cb = 0;
                    } else {
                        int32_t cb_val = static_cast<int32_t>(std::llround(-200.0 * std::log10(pct)));
                        art.eg1_sustain_cb = ClampS16(cb_val, 0, 1000);
                    }
                    break;
                }
                case 0x020B:  // CONN_DST_EG1_DELAYTIME (DLS2)
                    art.has_eg1_delay = true;
                    art.eg1_delay = (scale == static_cast<int32_t>(0x80000000u)) ? -12000 : ClampS16(s16, -12000, 5000);
                    break;
                case 0x020C:  // CONN_DST_EG1_HOLDTIME (DLS2)
                    art.has_eg1_hold = true;
                    art.eg1_hold = (scale == static_cast<int32_t>(0x80000000u)) ? -12000 : ClampS16(s16, -12000, 5000);
                    break;
                case 0x0500:  // CONN_DST_FILTER_CUTOFF (DLS2)
                    art.has_filter_fc = true;
                    art.filter_fc = ClampS16(s16, 1500, 13500);
                    break;
                case 0x0501:  // CONN_DST_FILTER_Q (DLS2)
                    art.has_filter_q = true;
                    art.filter_q = ClampS16(s16, 0, 960);
                    break;
                default:
                    break;
            }
        } else if (src == 0x0001 && ctl == 0x0000 && dst == 0x0003) {
            // CONN_SRC_LFO -> CONN_DST_PITCH (vibrato depth in cents)
            art.has_lfo_to_pitch = true;
            art.lfo_to_pitch = ClampS16(scale >> 16, -12000, 12000);
        } else if (src == 0x0003 && ctl == 0x0000 && dst == 0x0207) {
            // CONN_SRC_KEYNUMBER -> EG1 Decay Time (DLS scale is over 128 keys; SF2 is per-key)
            art.has_eg1_key_to_decay = true;
            int32_t per_key = (scale >> 16) / 128;
            art.eg1_key_to_decay = ClampS16(per_key, -1200, 1200);
        } else if (src == 0x0003 && ctl == 0x0000 && dst == 0x020C) {
            // CONN_SRC_KEYNUMBER -> EG1 Hold Time
            art.has_eg1_key_to_hold = true;
            int32_t per_key = (scale >> 16) / 128;
            art.eg1_key_to_hold = ClampS16(per_key, -1200, 1200);
        }
    }
}

void ParseLartList(const uint8_t* data, size_t start, size_t end, DlsArticulation& art) {
    size_t pos = start;
    while (pos <= end && end - pos >= 8) {
        const char* id = reinterpret_cast<const char*>(data + pos);
        uint32_t sz = ReadLE32(data + pos + 4);
        size_t ds = pos + 8;
        size_t de = (sz <= end - ds) ? (ds + sz) : end;
        if (std::memcmp(id, "art1", 4) == 0 || std::memcmp(id, "art2", 4) == 0) {
            ParseArtChunk(data + ds, de - ds, art);
        }
        if (sz >= end - ds) break;
        size_t pad = sz & 1u;
        if (pad > end - de) break;
        pos = de + pad;
    }
}

std::string ParseInfoName(const uint8_t* data, size_t start, size_t end) {
    size_t pos = start;
    while (pos <= end && end - pos >= 8) {
        const char* id = reinterpret_cast<const char*>(data + pos);
        uint32_t sz = ReadLE32(data + pos + 4);
        size_t ds = pos + 8;
        size_t de = (sz <= end - ds) ? (ds + sz) : end;
        if (std::memcmp(id, "INAM", 4) == 0) {
            return ReadZStr(data + ds, de - ds);
        }
        if (sz >= end - ds) break;
        size_t pad = sz & 1u;
        if (pad > end - de) break;
        pos = de + pad;
    }
    return {};
}

bool ParseWaveList(const uint8_t* data, size_t start, size_t end, DlsWave& wave) {
    uint16_t fmt_tag = 0;
    uint16_t channels = 0;
    uint16_t bits = 0;
    const uint8_t* pcm_ptr = nullptr;
    size_t pcm_bytes = 0;

    size_t pos = start;
    while (pos <= end && end - pos >= 8) {
        const char* id = reinterpret_cast<const char*>(data + pos);
        uint32_t sz = ReadLE32(data + pos + 4);
        size_t ds = pos + 8;
        size_t de = (sz <= end - ds) ? (ds + sz) : end;
        if (std::memcmp(id, "fmt ", 4) == 0 && de - ds >= 16) {
            fmt_tag = ReadLE16(data + ds);
            channels = ReadLE16(data + ds + 2);
            wave.sample_rate = ReadLE32(data + ds + 4);
            bits = ReadLE16(data + ds + 14);
        } else if (std::memcmp(id, "wsmp", 4) == 0) {
            ParseWsmp(data + ds, de - ds, wave.wsmp);
        } else if (std::memcmp(id, "data", 4) == 0) {
            pcm_ptr = data + ds;
            pcm_bytes = de - ds;
        } else if (std::memcmp(id, "LIST", 4) == 0 && ds + 4 <= de &&
                   std::memcmp(data + ds, "INFO", 4) == 0) {
            wave.name = ParseInfoName(data, ds + 4, de);
        }
        if (sz >= end - ds) break;
        size_t pad = sz & 1u;
        if (pad > end - de) break;
        pos = de + pad;
    }

    if (!pcm_ptr || pcm_bytes == 0 || fmt_tag != 1 || channels == 0 || wave.sample_rate == 0) {
        return false;
    }

    if (bits == 16 && channels == 1) {
        size_t n = pcm_bytes / 2;
        wave.samples.resize(n);
        std::memcpy(wave.samples.data(), pcm_ptr, n * 2);
    } else if (bits == 16 && channels >= 2) {
        size_t frames = pcm_bytes / (2u * channels);
        wave.samples.resize(frames);
        for (size_t i = 0; i < frames; ++i) {
            int32_t sum = 0;
            for (uint16_t c = 0; c < channels; ++c) {
                sum += ReadLE16S(pcm_ptr + (i * channels + c) * 2);
            }
            wave.samples[i] = static_cast<int16_t>(sum / channels);
        }
    } else if (bits == 8) {
        size_t frames = pcm_bytes / channels;
        wave.samples.resize(frames);
        for (size_t i = 0; i < frames; ++i) {
            int32_t sum = 0;
            for (uint16_t c = 0; c < channels; ++c) {
                int32_t s = static_cast<int32_t>(pcm_ptr[i * channels + c]) - 128;
                sum += (s << 8);
            }
            wave.samples[i] = static_cast<int16_t>(sum / channels);
        }
    } else if (bits == 24) {
        size_t frames = pcm_bytes / (3u * channels);
        wave.samples.resize(frames);
        for (size_t i = 0; i < frames; ++i) {
            int32_t sum = 0;
            for (uint16_t c = 0; c < channels; ++c) {
                const uint8_t* p = pcm_ptr + (i * channels + c) * 3;
                int16_t s = static_cast<int16_t>(p[1] | (static_cast<uint16_t>(p[2]) << 8));
                sum += s;
            }
            wave.samples[i] = static_cast<int16_t>(sum / channels);
        }
    } else {
        return false;
    }
    return !wave.samples.empty();
}

void ParseRegionList(const uint8_t* data, size_t start, size_t end, DlsRegion& rgn) {
    size_t pos = start;
    while (pos <= end && end - pos >= 8) {
        const char* id = reinterpret_cast<const char*>(data + pos);
        uint32_t sz = ReadLE32(data + pos + 4);
        size_t ds = pos + 8;
        size_t de = (sz <= end - ds) ? (ds + sz) : end;
        if (std::memcmp(id, "rgnh", 4) == 0 && de - ds >= 12) {
            uint16_t klo = ReadLE16(data + ds);
            uint16_t khi = ReadLE16(data + ds + 2);
            uint16_t vlo = ReadLE16(data + ds + 4);
            uint16_t vhi = ReadLE16(data + ds + 6);
            rgn.key_lo = static_cast<uint8_t>(std::min<uint16_t>(klo, 127));
            rgn.key_hi = static_cast<uint8_t>(std::min<uint16_t>(khi, 127));
            rgn.vel_lo = static_cast<uint8_t>(std::min<uint16_t>(vlo, 127));
            rgn.vel_hi = static_cast<uint8_t>(std::min<uint16_t>(vhi, 127));
            if (rgn.vel_lo == 0 && rgn.vel_hi == 0) rgn.vel_hi = 127;
            rgn.key_group = ReadLE16(data + ds + 10);
        } else if (std::memcmp(id, "wsmp", 4) == 0) {
            ParseWsmp(data + ds, de - ds, rgn.wsmp);
        } else if (std::memcmp(id, "wlnk", 4) == 0 && de - ds >= 12) {
            rgn.table_index = ReadLE32(data + ds + 8);
        } else if (std::memcmp(id, "LIST", 4) == 0 && ds + 4 <= de &&
                   (std::memcmp(data + ds, "lart", 4) == 0 || std::memcmp(data + ds, "lar2", 4) == 0)) {
            ParseLartList(data, ds + 4, de, rgn.art);
        }
        if (sz >= end - ds) break;
        size_t pad = sz & 1u;
        if (pad > end - de) break;
        pos = de + pad;
    }
}

void ParseInstrumentList(const uint8_t* data, size_t start, size_t end, DlsInstrument& inst) {
    size_t pos = start;
    while (pos <= end && end - pos >= 8) {
        const char* id = reinterpret_cast<const char*>(data + pos);
        uint32_t sz = ReadLE32(data + pos + 4);
        size_t ds = pos + 8;
        size_t de = (sz <= end - ds) ? (ds + sz) : end;
        if (std::memcmp(id, "insh", 4) == 0 && de - ds >= 12) {
            inst.bank_raw = ReadLE32(data + ds + 4);
            inst.program = ReadLE32(data + ds + 8) & 0x7Fu;
        } else if (std::memcmp(id, "LIST", 4) == 0 && ds + 4 <= de) {
            const char* ft = reinterpret_cast<const char*>(data + ds);
            if (std::memcmp(ft, "lrgn", 4) == 0) {
                size_t rp = ds + 4;
                while (rp <= de && de - rp >= 8) {
                    const char* rid = reinterpret_cast<const char*>(data + rp);
                    uint32_t rsz = ReadLE32(data + rp + 4);
                    size_t rds = rp + 8;
                    size_t rde = (rsz <= de - rds) ? (rds + rsz) : de;
                    if (std::memcmp(rid, "LIST", 4) == 0 && rds + 4 <= rde &&
                        (std::memcmp(data + rds, "rgn ", 4) == 0 || std::memcmp(data + rds, "rgn2", 4) == 0)) {
                        DlsRegion rgn;
                        ParseRegionList(data, rds + 4, rde, rgn);
                        inst.regions.push_back(std::move(rgn));
                    }
                    if (rsz >= de - rds) break;
                    size_t rpad = rsz & 1u;
                    if (rpad > de - rde) break;
                    rp = rde + rpad;
                }
            } else if (std::memcmp(ft, "lart", 4) == 0 || std::memcmp(ft, "lar2", 4) == 0) {
                ParseLartList(data, ds + 4, de, inst.art);
            } else if (std::memcmp(ft, "INFO", 4) == 0) {
                inst.name = ParseInfoName(data, ds + 4, de);
            }
        }
        if (sz >= end - ds) break;
        size_t pad = sz & 1u;
        if (pad > end - de) break;
        pos = de + pad;
    }
}

void MergeArt(const DlsArticulation& parent, const DlsArticulation& child, DlsArticulation& out) {
    out = parent;
    if (child.has_pan) { out.has_pan = true; out.pan = child.pan; }
    if (child.has_attenuation) { out.has_attenuation = true; out.attenuation_cb = child.attenuation_cb; }
    if (child.has_eg1_delay) { out.has_eg1_delay = true; out.eg1_delay = child.eg1_delay; }
    if (child.has_eg1_attack) { out.has_eg1_attack = true; out.eg1_attack = child.eg1_attack; }
    if (child.has_eg1_hold) { out.has_eg1_hold = true; out.eg1_hold = child.eg1_hold; }
    if (child.has_eg1_decay) { out.has_eg1_decay = true; out.eg1_decay = child.eg1_decay; }
    if (child.has_eg1_sustain) { out.has_eg1_sustain = true; out.eg1_sustain_cb = child.eg1_sustain_cb; }
    if (child.has_eg1_release) { out.has_eg1_release = true; out.eg1_release = child.eg1_release; }
    if (child.has_eg1_key_to_decay) { out.has_eg1_key_to_decay = true; out.eg1_key_to_decay = child.eg1_key_to_decay; }
    if (child.has_eg1_key_to_hold) { out.has_eg1_key_to_hold = true; out.eg1_key_to_hold = child.eg1_key_to_hold; }
    if (child.has_lfo_freq) { out.has_lfo_freq = true; out.lfo_freq = child.lfo_freq; }
    if (child.has_lfo_delay) { out.has_lfo_delay = true; out.lfo_delay = child.lfo_delay; }
    if (child.has_lfo_to_pitch) { out.has_lfo_to_pitch = true; out.lfo_to_pitch = child.lfo_to_pitch; }
    if (child.has_filter_fc) { out.has_filter_fc = true; out.filter_fc = child.filter_fc; }
    if (child.has_filter_q) { out.has_filter_q = true; out.filter_q = child.filter_q; }
}

std::string ExtractSf2InfoName(const uint8_t* data, size_t size) {
    if (size < 12 || std::memcmp(data, "RIFF", 4) != 0 || std::memcmp(data + 8, "sfbk", 4) != 0) return {};
    size_t pos = 12;
    while (pos <= size && size - pos >= 8) {
        const char* id = reinterpret_cast<const char*>(data + pos);
        uint32_t sz = ReadLE32(data + pos + 4);
        size_t ds = pos + 8;
        size_t de = (sz <= size - ds) ? (ds + sz) : size;
        if (std::memcmp(id, "LIST", 4) == 0 && ds + 4 <= de &&
            std::memcmp(data + ds, "INFO", 4) == 0) {
            return ParseInfoName(data, ds + 4, de);
        }
        if (sz >= size - ds) break;
        size_t pad = sz & 1u;
        if (pad > size - de) break;
        pos = de + pad;
    }
    return {};
}

bool ReadFileToVector(const std::wstring& path, std::vector<uint8_t>& out, std::string* err) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = "Failed to open sound bank file";
        return false;
    }
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart < 12 || sz.QuadPart > (1024LL * 1024 * 1024)) {
        CloseHandle(h);
        if (err) *err = "Invalid sound bank file size";
        return false;
    }
    out.resize(static_cast<size_t>(sz.QuadPart));
    size_t total = 0;
    while (total < out.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - total, 32u * 1024u * 1024u));
        DWORD got = 0;
        if (!ReadFile(h, out.data() + total, chunk, &got, nullptr) || got == 0) {
            CloseHandle(h);
            if (err) *err = "Failed to read sound bank file";
            return false;
        }
        total += got;
    }
    CloseHandle(h);
    return true;
}

}  // namespace

SoundBankKind DetectSoundBankKind(const uint8_t* data, size_t size) {
    if (!data || size < 12 || std::memcmp(data, "RIFF", 4) != 0) return SoundBankKind::Unknown;
    if (std::memcmp(data + 8, "sfbk", 4) == 0) return SoundBankKind::Sf2;
    if (std::memcmp(data + 8, "DLS ", 4) == 0) return SoundBankKind::Dls;
    return SoundBankKind::Unknown;
}

bool ConvertDlsToSf2(const uint8_t* data, size_t size, LoadedSoundBank& out_bank, std::string* err) {
    out_bank = LoadedSoundBank{};
    if (DetectSoundBankKind(data, size) != SoundBankKind::Dls) {
        if (err) *err = "Not a valid RIFF DLS bank";
        return false;
    }

    std::vector<DlsInstrument> instruments;
    std::vector<uint32_t> pool_offsets;
    size_t wvpl_content_start = 0;
    size_t wvpl_content_end = 0;
    std::string bank_name = "DLS Sound Bank";

    size_t pos = 12;
    while (pos <= size && size - pos >= 8) {
        const char* id = reinterpret_cast<const char*>(data + pos);
        uint32_t sz = ReadLE32(data + pos + 4);
        size_t ds = pos + 8;
        size_t de = (sz <= size - ds) ? (ds + sz) : size;
        if (std::memcmp(id, "ptbl", 4) == 0 && de - ds >= 8) {
            uint32_t cb = ReadLE32(data + ds);
            uint32_t c_cues = ReadLE32(data + ds + 4);
            if (cb >= 8 && cb <= de - ds) {
                size_t max_cues = (de - ds - cb) / 4;
                size_t count = std::min<size_t>(c_cues, max_cues);
                pool_offsets.clear();
                pool_offsets.reserve(count);
                for (size_t i = 0; i < count; ++i) {
                    size_t co = ds + cb + i * 4;
                    pool_offsets.push_back(ReadLE32(data + co));
                }
            }
        } else if (std::memcmp(id, "LIST", 4) == 0 && ds + 4 <= de) {
            const char* ft = reinterpret_cast<const char*>(data + ds);
            if (std::memcmp(ft, "lins", 4) == 0) {
                size_t ip = ds + 4;
                while (ip <= de && de - ip >= 8) {
                    const char* iid = reinterpret_cast<const char*>(data + ip);
                    uint32_t isz = ReadLE32(data + ip + 4);
                    size_t ids = ip + 8;
                    size_t ide = (isz <= de - ids) ? (ids + isz) : de;
                    if (std::memcmp(iid, "LIST", 4) == 0 && ids + 4 <= ide &&
                        std::memcmp(data + ids, "ins ", 4) == 0) {
                        DlsInstrument inst;
                        ParseInstrumentList(data, ids + 4, ide, inst);
                        if (!inst.regions.empty()) {
                            instruments.push_back(std::move(inst));
                        }
                    }
                    if (isz >= de - ids) break;
                    size_t ipad = isz & 1u;
                    if (ipad > de - ide) break;
                    ip = ide + ipad;
                }
            } else if (std::memcmp(ft, "wvpl", 4) == 0) {
                wvpl_content_start = ds + 4;
                wvpl_content_end = de;
            } else if (std::memcmp(ft, "INFO", 4) == 0) {
                std::string nm = ParseInfoName(data, ds + 4, de);
                if (!nm.empty()) bank_name = nm;
            }
        }
        if (sz >= size - ds) break;
        size_t pad = sz & 1u;
        if (pad > size - de) break;
        pos = de + pad;
    }

    if (instruments.empty() || wvpl_content_start == 0 || wvpl_content_end <= wvpl_content_start) {
        if (err) *err = "DLS missing instruments or wave pool";
        return false;
    }

    // Parse all waves referenced by pool_offsets (or sequentially if ptbl omitted)
    std::vector<DlsWave> waves;
    if (!pool_offsets.empty()) {
        waves.resize(pool_offsets.size());
        for (size_t i = 0; i < pool_offsets.size(); ++i) {
            if (pool_offsets[i] > wvpl_content_end - wvpl_content_start) continue;
            size_t wp = wvpl_content_start + pool_offsets[i];
            if (wvpl_content_end - wp < 12) continue;
            if (std::memcmp(data + wp, "LIST", 4) != 0) continue;
            uint32_t wsz = ReadLE32(data + wp + 4);
            size_t wds = wp + 8;
            size_t wde = (wsz <= wvpl_content_end - wds) ? (wds + wsz) : wvpl_content_end;
            if (wds + 4 <= wde && std::memcmp(data + wds, "wave", 4) == 0) {
                ParseWaveList(data, wds + 4, wde, waves[i]);
            }
        }
    } else {
        size_t wp = wvpl_content_start;
        while (wp <= wvpl_content_end && wvpl_content_end - wp >= 8) {
            const char* wid = reinterpret_cast<const char*>(data + wp);
            uint32_t wsz = ReadLE32(data + wp + 4);
            size_t wds = wp + 8;
            size_t wde = (wsz <= wvpl_content_end - wds) ? (wds + wsz) : wvpl_content_end;
            if (std::memcmp(wid, "LIST", 4) == 0 && wds + 4 <= wde &&
                std::memcmp(data + wds, "wave", 4) == 0) {
                DlsWave w;
                ParseWaveList(data, wds + 4, wde, w);
                waves.push_back(std::move(w));
            }
            if (wsz >= wvpl_content_end - wds) break;
            size_t wpad = wsz & 1u;
            if (wpad > wvpl_content_end - wde) break;
            wp = wde + wpad;
        }
    }

    if (waves.size() > 65534u) {
        if (err) *err = "DLS wave count exceeds SF2 16-bit limit";
        return false;
    }

    // Build sdta/smpl buffer (with 46 zero guard samples after every sample per SF2 spec)
    std::vector<uint8_t> smpl_chunk;
    size_t total_samples = 0;
    for (const auto& w : waves) {
        total_samples += w.samples.size() + 46;
    }
    if (total_samples == 0) {
        if (err) *err = "No decodable PCM samples in DLS";
        return false;
    }
    smpl_chunk.reserve(total_samples * 2);

    uint32_t sample_cursor = 0;
    uint32_t valid_samples = 0;
    for (auto& w : waves) {
        if (w.samples.empty()) {
            w.sf2_start = 0;
            w.sf2_end = 0;
            continue;
        }
        w.sf2_start = sample_cursor;
        const uint8_t* raw = reinterpret_cast<const uint8_t*>(w.samples.data());
        smpl_chunk.insert(smpl_chunk.end(), raw, raw + w.samples.size() * 2);
        sample_cursor += static_cast<uint32_t>(w.samples.size());
        w.sf2_end = sample_cursor;
        smpl_chunk.resize(smpl_chunk.size() + 46 * 2, 0);
        sample_cursor += 46;
        ++valid_samples;
    }

    // Build SF2 pdta tables
    std::vector<uint8_t> phdr, pbag, pmod, pgen, inst_tbl, ibag, imod, igen, shdr;

    // 1. Sample headers (shdr) - 46 bytes each + terminal EOS
    for (size_t i = 0; i < waves.size(); ++i) {
        const auto& w = waves[i];
        std::string nm = w.name.empty() ? ("Wave_" + std::to_string(i)) : w.name;
        uint32_t lp_start = w.sf2_start;
        uint32_t lp_end = w.sf2_end;
        if (w.wsmp.present && w.wsmp.has_loop && w.wsmp.loop_length > 0 &&
            w.wsmp.loop_start <= w.samples.size() &&
            w.wsmp.loop_length <= w.samples.size() - w.wsmp.loop_start) {
            lp_start = w.sf2_start + w.wsmp.loop_start;
            lp_end = lp_start + w.wsmp.loop_length;
        }
        uint8_t orig_pitch = (w.wsmp.present && w.wsmp.unity_note <= 127) ? static_cast<uint8_t>(w.wsmp.unity_note) : 60;
        int8_t pitch_corr = 0;
        if (w.wsmp.present) {
            int32_t ft = w.wsmp.fine_tune;
            if (ft < -99) ft = -99;
            if (ft > 99) ft = 99;
            pitch_corr = static_cast<int8_t>(ft);
        }

        AppendFixedStr20(shdr, nm);
        AppendU32(shdr, w.sf2_start);
        AppendU32(shdr, w.sf2_end);
        AppendU32(shdr, lp_start);
        AppendU32(shdr, lp_end);
        AppendU32(shdr, w.sample_rate ? w.sample_rate : 22050);
        AppendU8(shdr, orig_pitch);
        AppendU8(shdr, static_cast<uint8_t>(pitch_corr));
        AppendU16(shdr, 0);  // wSampleLink
        AppendU16(shdr, 1);  // monoSample
    }
    // Terminal EOS shdr
    AppendFixedStr20(shdr, "EOS");
    for (int i = 0; i < 26; ++i) AppendU8(shdr, 0);

    // Helper to append a 4-byte SF2 generator (sfGenList)
    auto EmitGen = [](std::vector<uint8_t>& tbl, uint16_t oper, uint16_t amount) {
        AppendU16(tbl, oper);
        AppendU16(tbl, amount);
    };

    // 2. Presets (phdr/pbag/pgen) & Instruments (inst/ibag/igen) - 1:1 mapping per DLS instrument
    uint32_t cur_pbag = 0;
    uint32_t cur_pgen = 0;
    uint32_t cur_ibag = 0;
    uint32_t cur_igen = 0;
    uint32_t inst_idx = 0;

    for (const auto& di : instruments) {
        // Compute SF2 bank number: drums -> 128, else MSB ((ulBank >> 8) & 0x7F)
        uint16_t sf2_bank = (di.bank_raw & 0x80000000u)
                                ? 128u
                                : static_cast<uint16_t>((di.bank_raw >> 8) & 0x7Fu);
        uint16_t sf2_preset = static_cast<uint16_t>(di.program & 0x7Fu);
        std::string nm = di.name.empty() ? ("Inst_" + std::to_string(inst_idx)) : di.name;

        // Collect valid regions
        std::vector<const DlsRegion*> valid_rgns;
        for (const auto& r : di.regions) {
            if (r.table_index < waves.size() && !waves[r.table_index].samples.empty()) {
                valid_rgns.push_back(&r);
            }
        }
        if (valid_rgns.empty()) continue;

        if (inst_idx >= 65534u || cur_pbag >= 65534u || cur_pgen >= 65534u || cur_ibag > 65534u) {
            if (err) *err = "DLS preset/instrument table exceeds SF2 16-bit index limit";
            return false;
        }

        // Emit phdr (38 bytes)
        AppendFixedStr20(phdr, nm);
        AppendU16(phdr, sf2_preset);
        AppendU16(phdr, sf2_bank);
        AppendU16(phdr, static_cast<uint16_t>(cur_pbag));
        AppendU32(phdr, 0);  // dwLibrary
        AppendU32(phdr, 0);  // dwGenre
        AppendU32(phdr, 0);  // dwMorphology

        // Emit 1 pbag -> 1 pgen (GenInstrument = 41)
        AppendU16(pbag, static_cast<uint16_t>(cur_pgen));
        AppendU16(pbag, 0);  // wModNdx
        ++cur_pbag;
        EmitGen(pgen, 41, static_cast<uint16_t>(inst_idx));
        ++cur_pgen;

        // Emit inst (22 bytes)
        AppendFixedStr20(inst_tbl, nm);
        AppendU16(inst_tbl, static_cast<uint16_t>(cur_ibag));

        // Emit one ibag per region
        for (const DlsRegion* pr : valid_rgns) {
            const DlsRegion& r = *pr;
            const DlsWave& w = waves[r.table_index];
            const DlsWsmp& wsmp = r.wsmp.present ? r.wsmp : w.wsmp;

            DlsArticulation art;
            MergeArt(di.art, r.art, art);

            if (cur_ibag >= 65534u || cur_igen >= 65534u) {
                if (err) *err = "DLS instrument bag/generator table exceeds SF2 16-bit index limit";
                return false;
            }

            AppendU16(ibag, static_cast<uint16_t>(cur_igen));
            AppendU16(ibag, 0);  // wInstModNdx
            ++cur_ibag;

            bool igen_overflow = false;
            auto AddIgen = [&](uint16_t oper, uint16_t val) {
                if (cur_igen >= 65534u) {
                    igen_overflow = true;
                    return;
                }
                EmitGen(igen, oper, val);
                ++cur_igen;
            };
            auto AddIgenS = [&](uint16_t oper, int16_t val) {
                AddIgen(oper, static_cast<uint16_t>(val));
            };

            // KeyRange (43) & VelRange (44) must come first per SF2 spec
            AddIgen(43, static_cast<uint16_t>(r.key_lo | (static_cast<uint16_t>(r.key_hi) << 8)));
            if (r.vel_lo > 0 || r.vel_hi < 127) {
                AddIgen(44, static_cast<uint16_t>(r.vel_lo | (static_cast<uint16_t>(r.vel_hi) << 8)));
            }

            // Sample loop overrides if region wsmp specifies different loop than wave wsmp
            if (wsmp.present && wsmp.has_loop && wsmp.loop_length > 0 &&
                wsmp.loop_start <= w.samples.size() &&
                wsmp.loop_length <= w.samples.size() - wsmp.loop_start) {
                uint16_t sf2_loop_mode = (wsmp.loop_type == 1) ? 3u : 1u;
                AddIgen(54, sf2_loop_mode);  // SampleModes

                // Compute delta relative to shdr's default loop points
                uint32_t shdr_lp_start = 0;
                uint32_t shdr_lp_end = static_cast<uint32_t>(w.samples.size());
                if (w.wsmp.present && w.wsmp.has_loop && w.wsmp.loop_length > 0 &&
                    w.wsmp.loop_start <= w.samples.size() &&
                    w.wsmp.loop_length <= w.samples.size() - w.wsmp.loop_start) {
                    shdr_lp_start = w.wsmp.loop_start;
                    shdr_lp_end = w.wsmp.loop_start + w.wsmp.loop_length;
                }
                int32_t d_start = static_cast<int32_t>(wsmp.loop_start) - static_cast<int32_t>(shdr_lp_start);
                int32_t d_end = static_cast<int32_t>(wsmp.loop_start + wsmp.loop_length) - static_cast<int32_t>(shdr_lp_end);
                if (d_start != 0) {
                    int32_t coarse = d_start / 32768;
                    int32_t fine = d_start - coarse * 32768;
                    if (fine != 0) AddIgenS(2, static_cast<int16_t>(fine));
                    if (coarse != 0) AddIgenS(45, static_cast<int16_t>(coarse));
                }
                if (d_end != 0) {
                    int32_t coarse = d_end / 32768;
                    int32_t fine = d_end - coarse * 32768;
                    if (fine != 0) AddIgenS(3, static_cast<int16_t>(fine));
                    if (coarse != 0) AddIgenS(50, static_cast<int16_t>(coarse));
                }
            }

            // Root key & fine tune from effective wsmp
            if (wsmp.present && wsmp.unity_note <= 127) {
                AddIgenS(58, static_cast<int16_t>(wsmp.unity_note));  // OverridingRootKey
            }
            if (wsmp.present && wsmp.fine_tune != 0) {
                // Note: shdr already carries wave wsmp pitch_corr; compute delta so we don't double-apply
                int32_t shdr_corr = (w.wsmp.present) ? std::max<int32_t>(-99, std::min<int32_t>(99, w.wsmp.fine_tune)) : 0;
                int32_t delta_cents = static_cast<int32_t>(wsmp.fine_tune) - shdr_corr;
                int32_t semitones = delta_cents / 100;
                int32_t cents = delta_cents - semitones * 100;
                if (semitones != 0) AddIgenS(51, ClampS16(semitones, -120, 120));  // CoarseTune
                if (cents != 0) AddIgenS(52, ClampS16(cents, -99, 99));           // FineTune
            }

            // InitialAttenuation (gen 48): DLS lAttenuation is negative 1/65536 centibels
            int32_t total_atten_cb = 0;
            if (wsmp.present && wsmp.attenuation < 0) {
                total_atten_cb += static_cast<int32_t>(std::llround(-static_cast<double>(wsmp.attenuation) / 65536.0));
            }
            if (art.has_attenuation) {
                total_atten_cb += art.attenuation_cb;
            }
            if (total_atten_cb > 0) {
                // TinySoundFont scales gen 48 by 0.01 (10x gentler than SF2 0.1 dB);
                // keeping standard SF2 centibels (0..1440) matches real .sf2 files in TSF!
                AddIgenS(48, ClampS16(total_atten_cb, 0, 1440));
            }

            // Pan (gen 17)
            if (art.has_pan && art.pan != 0) {
                AddIgenS(17, art.pan);
            }

            // Volume Envelope (EG1 -> SF2 VolEnv)
            if (art.has_eg1_delay) AddIgenS(33, art.eg1_delay);
            if (art.has_eg1_attack) AddIgenS(34, art.eg1_attack);
            if (art.has_eg1_hold) AddIgenS(35, art.eg1_hold);
            if (art.has_eg1_decay) AddIgenS(36, art.eg1_decay);
            if (art.has_eg1_sustain) AddIgenS(37, art.eg1_sustain_cb);
            if (art.has_eg1_release) {
                AddIgenS(38, art.eg1_release);
            } else {
                // Sensible short default release (-4800 tc ~ 62 ms) if omitted
                AddIgenS(38, -4800);
            }
            if (art.has_eg1_key_to_hold) AddIgenS(39, art.eg1_key_to_hold);
            if (art.has_eg1_key_to_decay) AddIgenS(40, art.eg1_key_to_decay);

            // LFO (vibrato)
            if (art.has_lfo_delay) AddIgenS(21, art.lfo_delay);
            if (art.has_lfo_freq) AddIgenS(22, art.lfo_freq);
            if (art.has_lfo_to_pitch) AddIgenS(5, art.lfo_to_pitch);

            // Low-pass filter (DLS2)
            if (art.has_filter_fc) AddIgenS(8, art.filter_fc);
            if (art.has_filter_q) AddIgenS(9, art.filter_q);

            // ExclusiveClass (gen 57) for drum hi-hats / choked percussion
            if (r.key_group != 0) {
                AddIgen(57, r.key_group);
            }

            // SampleID (gen 53) MUST be the last generator in an instrument bag
            AddIgen(53, static_cast<uint16_t>(r.table_index));
            if (igen_overflow || cur_igen > 65534u) {
                if (err) *err = "DLS instrument generator table exceeds SF2 16-bit index limit";
                return false;
            }
        }

        ++inst_idx;
    }

    if (inst_idx == 0) {
        if (err) *err = "No playable instruments found in DLS";
        return false;
    }
    if (cur_pbag > 65534u || cur_pgen > 65534u || cur_ibag > 65534u || cur_igen > 65534u || inst_idx > 65534u) {
        if (err) *err = "DLS exceeds SF2 16-bit table index limit";
        return false;
    }

    // Terminal records required by SF2 spec
    // EOP phdr
    AppendFixedStr20(phdr, "EOP");
    AppendU16(phdr, 0);
    AppendU16(phdr, 0);
    AppendU16(phdr, static_cast<uint16_t>(cur_pbag));
    AppendU32(phdr, 0);
    AppendU32(phdr, 0);
    AppendU32(phdr, 0);
    // Terminal pbag
    AppendU16(pbag, static_cast<uint16_t>(cur_pgen));
    AppendU16(pbag, 0);
    // Terminal pmod (10 zero bytes)
    pmod.resize(10, 0);
    // Terminal pgen (4 zero bytes)
    AppendU32(pgen, 0);
    // EOI inst
    AppendFixedStr20(inst_tbl, "EOI");
    AppendU16(inst_tbl, static_cast<uint16_t>(cur_ibag));
    // Terminal ibag
    AppendU16(ibag, static_cast<uint16_t>(cur_igen));
    AppendU16(ibag, 0);
    // Terminal imod (10 zero bytes)
    imod.resize(10, 0);
    // Terminal igen (4 zero bytes)
    AppendU32(igen, 0);

    // Assemble INFO LIST
    std::vector<uint8_t> info_list;
    {
        std::vector<uint8_t> ifil = {2, 0, 1, 0};  // SF2 version 2.01
        AppendChunk(info_list, "ifil", ifil);
        std::string isng = "EMU8000";
        isng.push_back('\0');
        AppendChunk(info_list, "isng", std::vector<uint8_t>(isng.begin(), isng.end()));
        std::string inam = bank_name;
        inam.push_back('\0');
        AppendChunk(info_list, "INAM", std::vector<uint8_t>(inam.begin(), inam.end()));
    }

    // Assemble sdta LIST
    std::vector<uint8_t> sdta_list;
    AppendChunk(sdta_list, "smpl", smpl_chunk);

    // Assemble pdta LIST
    std::vector<uint8_t> pdta_list;
    AppendChunk(pdta_list, "phdr", phdr);
    AppendChunk(pdta_list, "pbag", pbag);
    AppendChunk(pdta_list, "pmod", pmod);
    AppendChunk(pdta_list, "pgen", pgen);
    AppendChunk(pdta_list, "inst", inst_tbl);
    AppendChunk(pdta_list, "ibag", ibag);
    AppendChunk(pdta_list, "imod", imod);
    AppendChunk(pdta_list, "igen", igen);
    AppendChunk(pdta_list, "shdr", shdr);

    // Assemble final RIFF sfbk
    std::vector<uint8_t> body;
    body.reserve(info_list.size() + sdta_list.size() + pdta_list.size() + 64);
    AppendList(body, "INFO", info_list);
    AppendList(body, "sdta", sdta_list);
    AppendList(body, "pdta", pdta_list);

    out_bank.kind = SoundBankKind::Dls;
    out_bank.bank_name = bank_name;
    out_bank.instrument_count = inst_idx;
    out_bank.sample_count = valid_samples;
    out_bank.sf2_bytes.clear();
    out_bank.sf2_bytes.reserve(12 + body.size());
    AppendFourCC(out_bank.sf2_bytes, "RIFF");
    AppendU32(out_bank.sf2_bytes, static_cast<uint32_t>(4 + body.size()));
    AppendFourCC(out_bank.sf2_bytes, "sfbk");
    out_bank.sf2_bytes.insert(out_bank.sf2_bytes.end(), body.begin(), body.end());
    return true;
}

bool LoadSoundBankFile(const std::wstring& path, LoadedSoundBank& out_bank, std::string* err) {
    out_bank = LoadedSoundBank{};
    std::vector<uint8_t> raw;
    if (!ReadFileToVector(path, raw, err)) return false;

    SoundBankKind kind = DetectSoundBankKind(raw.data(), raw.size());
    if (kind == SoundBankKind::Sf2) {
        out_bank.kind = SoundBankKind::Sf2;
        out_bank.bank_name = ExtractSf2InfoName(raw.data(), raw.size());
        if (out_bank.bank_name.empty()) {
            // Fallback to filename stem
            auto slash = path.find_last_of(L"\\/");
            std::wstring fn = (slash == std::wstring::npos) ? path : path.substr(slash + 1);
            int n = WideCharToMultiByte(CP_UTF8, 0, fn.c_str(), -1, nullptr, 0, nullptr, nullptr);
            if (n > 1) {
                out_bank.bank_name.resize(static_cast<size_t>(n - 1));
                WideCharToMultiByte(CP_UTF8, 0, fn.c_str(), -1, &out_bank.bank_name[0], n, nullptr, nullptr);
            }
        }
        out_bank.sf2_bytes = std::move(raw);
        return true;
    }
    if (kind == SoundBankKind::Dls) {
        return ConvertDlsToSf2(raw.data(), raw.size(), out_bank, err);
    }

    if (err) *err = "Unsupported sound bank format (expected .sf2 or .dls)";
    return false;
}

std::wstring GetWindowsDefaultDlsPath() {
    wchar_t sysdir[MAX_PATH] = {};
    UINT n = GetSystemDirectoryW(sysdir, MAX_PATH);
    if (n > 0 && n < MAX_PATH) {
        std::wstring p = std::wstring(sysdir) + L"\\drivers\\gm.dls";
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return p;
        }
    }
    // Fallback for WOW64 redirection edge cases
    wchar_t windir[MAX_PATH] = {};
    UINT wn = GetWindowsDirectoryW(windir, MAX_PATH);
    if (wn > 0 && wn < MAX_PATH) {
        std::wstring p = std::wstring(windir) + L"\\System32\\drivers\\gm.dls";
        if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return p;
        }
    }
    return L"C:\\Windows\\System32\\drivers\\gm.dls";
}

}  // namespace midisynth
