#include "midi_parser.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace midisynth {

namespace {

inline uint16_t ReadBE16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

inline uint32_t ReadBE32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

inline uint32_t ReadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

bool ReadVlq(const uint8_t* data, size_t end, size_t& pos, uint32_t& out_val) {
    uint32_t val = 0;
    for (int i = 0; i < 4; ++i) {
        if (pos >= end) return false;
        uint8_t b = data[pos++];
        val = (val << 7) | (b & 0x7Fu);
        if ((b & 0x80u) == 0) {
            out_val = val;
            return true;
        }
    }
    // Malformed >4-byte VLQ: consume remaining continuation bytes up to 8 to avoid desync
    for (int i = 0; i < 4 && pos < end; ++i) {
        uint8_t b = data[pos++];
        if ((b & 0x80u) == 0) break;
    }
    out_val = val;
    return true;
}

std::wstring DecodeTextBytes(const uint8_t* data, size_t len) {
    while (len > 0 && (data[len - 1] == 0 || data[len - 1] == '\r' || data[len - 1] == '\n' || data[len - 1] == ' ')) {
        --len;
    }
    while (len > 0 && (*data == ' ' || *data == '\t')) {
        ++data;
        --len;
    }
    if (len == 0) return {};

    // Check UTF-8 validity first
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                   reinterpret_cast<const char*>(data), static_cast<int>(len),
                                   nullptr, 0);
    UINT cp = CP_UTF8;
    if (wlen <= 0) {
        cp = CP_ACP;
        wlen = MultiByteToWideChar(CP_ACP, 0,
                                   reinterpret_cast<const char*>(data), static_cast<int>(len),
                                   nullptr, 0);
    }
    if (wlen <= 0) return {};
    std::wstring out(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(cp, (cp == CP_UTF8) ? MB_ERR_INVALID_CHARS : 0,
                        reinterpret_cast<const char*>(data), static_cast<int>(len),
                        &out[0], wlen);
    // Clean embedded control chars except newline/tab
    for (wchar_t& ch : out) {
        if (ch < 0x20 && ch != L'\n' && ch != L'\t') ch = L' ';
    }
    return out;
}

bool ReadFileToMemory(const std::wstring& path, std::vector<uint8_t>& out, std::string* err) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (err) *err = "Failed to open MIDI file";
        return false;
    }
    LARGE_INTEGER sz = {};
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > (64LL * 1024 * 1024)) {
        CloseHandle(h);
        if (err) *err = "Invalid or oversized MIDI file";
        return false;
    }
    out.resize(static_cast<size_t>(sz.QuadPart));
    size_t total = 0;
    while (total < out.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - total, 16u * 1024u * 1024u));
        DWORD got = 0;
        if (!ReadFile(h, out.data() + total, chunk, &got, nullptr) || got == 0) {
            CloseHandle(h);
            if (err) *err = "Failed to read MIDI file";
            return false;
        }
        total += got;
    }
    CloseHandle(h);
    return true;
}

struct TempoPoint {
    uint32_t tick = 0;
    uint32_t order = 0;
    uint32_t us_per_quarter = 500000;  // Default 120 BPM
};

void ParseRiffInfoList(const uint8_t* data, size_t start, size_t end, MidiSongInfo& info) {
    size_t pos = start;
    while (pos + 8 <= end) {
        const char* id = reinterpret_cast<const char*>(data + pos);
        uint32_t sz = ReadLE32(data + pos + 4);
        size_t ds = pos + 8;
        size_t de = (sz <= end - ds) ? (ds + sz) : end;
        std::wstring val = DecodeTextBytes(data + ds, de - ds);
        if (!val.empty()) {
            if (std::memcmp(id, "INAM", 4) == 0 && info.title.empty()) info.title = val;
            else if (std::memcmp(id, "IART", 4) == 0 && info.artist.empty()) info.artist = val;
            else if (std::memcmp(id, "IPRD", 4) == 0 && info.album.empty()) info.album = val;
            else if (std::memcmp(id, "ICOP", 4) == 0 && info.copyright.empty()) info.copyright = val;
            else if (std::memcmp(id, "ICMT", 4) == 0 && info.comment.empty()) info.comment = val;
            else if (std::memcmp(id, "IGNR", 4) == 0 && info.genre.empty()) info.genre = val;
            else if (std::memcmp(id, "ICRD", 4) == 0 && info.year.empty()) info.year = val;
        }
        pos = ds + sz + (sz & 1u);
    }
}

void DetectResetStandard(const std::vector<uint8_t>& sysex, std::string& std_out) {
    // GM1 Reset: F0 7E 7F 09 01 F7  |  GM2 Reset: F0 7E 7F 09 03 F7
    if (sysex.size() >= 6 && sysex[0] == 0xF0 && sysex[1] == 0x7E &&
        sysex[2] == 0x7F && sysex[3] == 0x09 && (sysex[4] == 0x01 || sysex[4] == 0x03)) {
        if (std_out.empty()) std_out = (sysex[4] == 0x03) ? "GM2" : "GM";
        return;
    }
    // Roland GS Reset: F0 41 10 42 12 40 00 7F 00 41 F7
    if (sysex.size() >= 11 && sysex[0] == 0xF0 && sysex[1] == 0x41 &&
        sysex[3] == 0x42 && sysex[4] == 0x12 && sysex[5] == 0x40 &&
        sysex[6] == 0x00 && sysex[7] == 0x7F && sysex[8] == 0x00) {
        std_out = "GS";
        return;
    }
    // Yamaha XG System On: F0 43 10 4C 00 00 7E 00 F7
    if (sysex.size() >= 9 && sysex[0] == 0xF0 && sysex[1] == 0x43 &&
        sysex[3] == 0x4C && sysex[4] == 0x00 && sysex[5] == 0x00 && sysex[6] == 0x7E) {
        std_out = "XG";
        return;
    }
}

bool ParseSmfCore(const uint8_t* data, size_t size, MidiFileContainer container,
                  MidiSong& out_song, bool keep_events, std::string* err) {
    if (size < 14 || std::memcmp(data, "MThd", 4) != 0) {
        if (err) *err = "Missing MThd header";
        return false;
    }
    uint32_t hdr_len = ReadBE32(data + 4);
    if (hdr_len < 6 || 8 + hdr_len > size) {
        if (err) *err = "Truncated MThd header";
        return false;
    }

    uint16_t format = ReadBE16(data + 8);
    uint16_t num_tracks = ReadBE16(data + 10);
    uint16_t division = ReadBE16(data + 12);

    if (format > 2) {
        if (err) *err = "Unsupported SMF format";
        return false;
    }

    out_song.info.container = container;
    out_song.info.format = format;
    out_song.info.num_tracks = num_tracks;
    out_song.info.division = division;
    out_song.info.is_smpte = (division & 0x8000u) != 0;

    if (!out_song.info.is_smpte && division == 0) {
        if (err) *err = "Invalid PPQN division (0)";
        return false;
    }

    std::vector<MidiEvent> events;
    if (keep_events) events.reserve(4096);
    std::vector<TempoPoint> tempos;
    tempos.push_back({0, 0, 500000});

    size_t pos = 8 + hdr_len;
    uint32_t global_order = 1;
    uint32_t max_tick = 0;
    uint32_t max_musical_tick = 0;
    uint32_t seq_offset_tick = 0;
    uint16_t tracks_parsed = 0;
    std::wstring first_track_name;
    std::wstring karaoke_title;
    std::wstring lyrics_acc;

    while (pos + 8 <= size) {
        if (std::memcmp(data + pos, "MTrk", 4) != 0) {
            // Skip unknown chunk safely
            uint32_t skip_len = ReadBE32(data + pos + 4);
            if (skip_len > size - (pos + 8)) break;
            pos += 8 + skip_len;
            continue;
        }
        uint32_t trk_len = ReadBE32(data + pos + 4);
        size_t trk_start = pos + 8;
        size_t trk_end = (trk_len <= size - trk_start) ? (trk_start + trk_len) : size;
        pos = trk_end;

        uint16_t trk_idx = tracks_parsed++;
        uint32_t abs_tick = (format == 2) ? seq_offset_tick : 0;
        uint8_t running_status = 0;
        size_t p = trk_start;

        while (p < trk_end) {
            uint32_t delta = 0;
            if (!ReadVlq(data, trk_end, p, delta)) break;
            // Guard against corrupt huge delta overflow
            if (delta > 0x1FFFFFFFu) delta = 0;
            if (abs_tick <= std::numeric_limits<uint32_t>::max() - delta) {
                abs_tick += delta;
            }
            if (p >= trk_end) break;

            uint8_t byte = data[p];
            uint8_t status = 0;
            if (byte & 0x80u) {
                status = byte;
                ++p;
                if (status < 0xF0u) running_status = status;
                else if (status < 0xF8u) running_status = 0;
            } else {
                if (running_status == 0) break;
                status = running_status;
            }

            if (status == 0xFFu) {
                // Meta event
                if (p >= trk_end) break;
                uint8_t meta_type = data[p++];
                uint32_t meta_len = 0;
                if (!ReadVlq(data, trk_end, p, meta_len)) break;
                if (meta_len > trk_end - p) meta_len = static_cast<uint32_t>(trk_end - p);
                const uint8_t* mdata = data + p;
                p += meta_len;

                if (meta_type == 0x2Fu) {
                    // End of Track
                    if (abs_tick > max_tick) max_tick = abs_tick;
                    break;
                } else if (meta_type == 0x51u && meta_len == 3) {
                    uint32_t us = (static_cast<uint32_t>(mdata[0]) << 16) |
                                  (static_cast<uint32_t>(mdata[1]) << 8) |
                                  static_cast<uint32_t>(mdata[2]);
                    if (us > 0) {
                        tempos.push_back({abs_tick, global_order++, us});
                        ++out_song.info.tempo_changes;
                    }
                } else if (meta_type == 0x03u && meta_len > 0) {
                    // Sequence / Track Name
                    std::wstring s = DecodeTextBytes(mdata, meta_len);
                    if (!s.empty()) {
                        if (trk_idx == 0 && out_song.info.title.empty()) {
                            out_song.info.title = s;
                        } else if (first_track_name.empty()) {
                            first_track_name = s;
                        }
                    }
                } else if (meta_type == 0x02u && meta_len > 0) {
                    std::wstring s = DecodeTextBytes(mdata, meta_len);
                    if (!s.empty() && out_song.info.copyright.empty()) {
                        out_song.info.copyright = s;
                    }
                } else if (meta_type == 0x01u && meta_len > 0) {
                    // Text event (also used by .kar karaoke files with @T, @I, etc.)
                    std::wstring s = DecodeTextBytes(mdata, meta_len);
                    if (!s.empty()) {
                        if (s.size() > 2 && s[0] == L'@' && (s[1] == L'T' || s[1] == L't')) {
                            std::wstring kt = s.substr(2);
                            if (karaoke_title.empty()) karaoke_title = kt;
                            else if (out_song.info.artist.empty()) out_song.info.artist = kt;
                        } else if (out_song.info.comment.size() < 512 && s[0] != L'@' && s[0] != L'/' && s[0] != L'\\') {
                            if (!out_song.info.comment.empty()) out_song.info.comment += L" | ";
                            out_song.info.comment += s;
                        }
                    }
                } else if (meta_type == 0x05u && meta_len > 0) {
                    // Lyrics
                    if (lyrics_acc.size() < 512) {
                        std::wstring s = DecodeTextBytes(mdata, meta_len);
                        if (!s.empty()) {
                            if (!lyrics_acc.empty() && lyrics_acc.back() != L' ' && lyrics_acc.back() != L'\n') {
                                lyrics_acc += L' ';
                            }
                            lyrics_acc += s;
                        }
                    }
                }
            } else if (status == 0xF0u || status == 0xF7u) {
                // SysEx event
                uint32_t sx_len = 0;
                if (!ReadVlq(data, trk_end, p, sx_len)) break;
                if (sx_len > trk_end - p) sx_len = static_cast<uint32_t>(trk_end - p);
                if (sx_len > 0 && sx_len <= 65536) {
                    std::vector<uint8_t> sx;
                    sx.reserve(sx_len + 2);
                    if (status == 0xF0u) sx.push_back(0xF0u);
                    sx.insert(sx.end(), data + p, data + p + sx_len);
                    if (status == 0xF0u && sx.back() != 0xF7u) sx.push_back(0xF7u);
                    DetectResetStandard(sx, out_song.info.reset_standard);
                    if (keep_events) {
                        MidiEvent ev;
                        ev.tick = abs_tick;
                        ev.order = global_order++;
                        ev.status = 0xF0u;
                        ev.track = trk_idx;
                        ev.sysex = std::move(sx);
                        events.push_back(std::move(ev));
                    }
                }
                p += sx_len;
                ++out_song.info.event_count;
            } else if (status >= 0x80u && status <= 0xEFu) {
                uint8_t hi = status & 0xF0u;
                uint8_t ch = status & 0x0Fu;
                uint8_t d1 = 0, d2 = 0;
                if (hi == 0xC0u || hi == 0xD0u) {
                    if (p >= trk_end) break;
                    d1 = data[p++] & 0x7Fu;
                } else {
                    if (p + 1 >= trk_end) break;
                    d1 = data[p++] & 0x7Fu;
                    d2 = data[p++] & 0x7Fu;
                }
                if (hi == 0x90u && d2 > 0) {
                    ++out_song.info.note_count;
                    out_song.info.used_channels_mask |= static_cast<uint16_t>(1u << ch);
                }
                if (abs_tick > max_musical_tick) max_musical_tick = abs_tick;
                if (abs_tick > max_tick) max_tick = abs_tick;
                ++out_song.info.event_count;
                if (keep_events) {
                    MidiEvent ev;
                    ev.tick = abs_tick;
                    ev.order = global_order++;
                    ev.status = status;
                    ev.data1 = d1;
                    ev.data2 = d2;
                    ev.track = trk_idx;
                    events.push_back(std::move(ev));
                }
            } else {
                // Unknown system common/realtime byte in SMF: stop track safely
                break;
            }
        }

        if (abs_tick > max_tick) max_tick = abs_tick;
        if (format == 2) seq_offset_tick = abs_tick;
    }

    if (tracks_parsed == 0) {
        if (err) *err = "No MTrk chunks found in MIDI file";
        return false;
    }
    out_song.info.num_tracks = tracks_parsed;

    if (out_song.info.title.empty()) {
        if (!karaoke_title.empty()) out_song.info.title = karaoke_title;
        else if (!first_track_name.empty()) out_song.info.title = first_track_name;
    }
    out_song.info.lyrics_preview = lyrics_acc;

    // Sort tempo points by (tick, order) and deduplicate same-tick tempos (keep last)
    std::sort(tempos.begin(), tempos.end(), [](const TempoPoint& a, const TempoPoint& b) {
        if (a.tick != b.tick) return a.tick < b.tick;
        return a.order < b.order;
    });

    std::vector<TempoPoint> clean_tempos;
    clean_tempos.reserve(tempos.size());
    for (const auto& tp : tempos) {
        if (!clean_tempos.empty() && clean_tempos.back().tick == tp.tick) {
            clean_tempos.back().us_per_quarter = tp.us_per_quarter;
        } else {
            clean_tempos.push_back(tp);
        }
    }

    // Build precomputed tick -> seconds tempo map
    struct TempoSegment {
        uint32_t tick;
        double start_sec;
        double sec_per_tick;
    };
    std::vector<TempoSegment> segs;
    if (out_song.info.is_smpte) {
        int8_t neg_fps = static_cast<int8_t>((division >> 8) & 0xFFu);
        double fps = static_cast<double>(-neg_fps);
        if (fps == 29.0) fps = 29.97;
        double tpf = static_cast<double>(division & 0xFFu);
        double spt = (fps > 0.0 && tpf > 0.0) ? (1.0 / (fps * tpf)) : (1.0 / 480.0);
        segs.push_back({0, 0.0, spt});
        out_song.info.initial_bpm = 120.0;
    } else {
        double ppqn = static_cast<double>(division);
        segs.reserve(clean_tempos.size());
        double cur_sec = 0.0;
        for (size_t i = 0; i < clean_tempos.size(); ++i) {
            if (i > 0) {
                uint32_t dt = clean_tempos[i].tick - clean_tempos[i - 1].tick;
                cur_sec += static_cast<double>(dt) * segs.back().sec_per_tick;
            }
            double spt = (static_cast<double>(clean_tempos[i].us_per_quarter) * 1e-6) / ppqn;
            segs.push_back({clean_tempos[i].tick, cur_sec, spt});
        }
        if (!clean_tempos.empty() && clean_tempos[0].us_per_quarter > 0) {
            out_song.info.initial_bpm = 60000000.0 / static_cast<double>(clean_tempos[0].us_per_quarter);
        }
    }

    auto TickToSec = [&segs](uint32_t tick) -> double {
        // Binary search last segment with seg.tick <= tick
        size_t lo = 0, hi = segs.size();
        while (lo + 1 < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (segs[mid].tick <= tick) lo = mid;
            else hi = mid;
        }
        return segs[lo].start_sec + static_cast<double>(tick - segs[lo].tick) * segs[lo].sec_per_tick;
    };

    uint32_t end_tick = (max_musical_tick > 0) ? std::max(max_musical_tick, max_tick) : max_tick;
    // Cap absurdly long empty trailing silence after last musical event to max +5s
    double musical_sec = TickToSec(max_musical_tick);
    double total_sec = TickToSec(end_tick);
    if (max_musical_tick > 0 && total_sec > musical_sec + 5.0) {
        total_sec = musical_sec + 1.0;
    }
    if (total_sec < 0.0) total_sec = 0.0;
    if (total_sec > 86400.0) total_sec = 86400.0;
    out_song.info.duration_ms = static_cast<uint32_t>(std::llround(total_sec * 1000.0));

    if (keep_events) {
        std::sort(events.begin(), events.end(), [](const MidiEvent& a, const MidiEvent& b) {
            if (a.tick != b.tick) return a.tick < b.tick;
            return a.order < b.order;
        });
        for (auto& ev : events) {
            ev.time_sec = TickToSec(ev.tick);
        }
        out_song.events = std::move(events);
    }

    return true;
}

bool ParseAnyMemory(const uint8_t* data, size_t size, MidiSong& out_song, bool keep_events, std::string* err) {
    out_song = MidiSong{};
    if (!data || size < 14) {
        if (err) *err = "Buffer too small for MIDI file";
        return false;
    }

    // Direct SMF ("MThd")
    if (std::memcmp(data, "MThd", 4) == 0) {
        return ParseSmfCore(data, size, MidiFileContainer::Smf, out_song, keep_events, err);
    }

    // RIFF MIDI ("RIFF" .... "RMID")
    if (size >= 20 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "RMID", 4) == 0) {
        size_t pos = 12;
        const uint8_t* smf_ptr = nullptr;
        size_t smf_len = 0;

        while (pos + 8 <= size) {
            const char* id = reinterpret_cast<const char*>(data + pos);
            uint32_t sz = ReadLE32(data + pos + 4);
            size_t ds = pos + 8;
            size_t de = (sz <= size - ds) ? (ds + sz) : size;
            if (std::memcmp(id, "data", 4) == 0 && de > ds) {
                smf_ptr = data + ds;
                smf_len = de - ds;
            } else if (std::memcmp(id, "LIST", 4) == 0 && ds + 4 <= de &&
                       std::memcmp(data + ds, "INFO", 4) == 0) {
                ParseRiffInfoList(data, ds + 4, de, out_song.info);
            }
            pos = ds + sz + (sz & 1u);
        }
        if (!smf_ptr || smf_len < 14) {
            if (err) *err = "RIFF RMID missing embedded SMF data chunk";
            return false;
        }
        return ParseSmfCore(smf_ptr, smf_len, MidiFileContainer::Riff, out_song, keep_events, err);
    }

    if (err) *err = "Unrecognized MIDI file header";
    return false;
}

}  // namespace

bool IsMidiExtension(const std::wstring& path) {
    auto dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = path.substr(dot + 1);
    for (auto& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return ext == L"mid" || ext == L"midi" || ext == L"rmi" ||
           ext == L"rmid" || ext == L"kar" || ext == L"smf";
}

int InferTrackNumberFromFilename(const std::wstring& path) {
    if (path.empty()) return 0;

    auto sl = path.find_last_of(L"\\/");
    std::wstring stem = (sl == std::wstring::npos) ? path : path.substr(sl + 1);
    auto dot = stem.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
        stem.resize(dot);
    }

    // Trim leading/trailing whitespace
    size_t start = 0;
    while (start < stem.size() && (stem[start] == L' ' || stem[start] == L'\t')) ++start;
    size_t end = stem.size();
    while (end > start && (stem[end - 1] == L' ' || stem[end - 1] == L'\t')) --end;
    if (start >= end) return 0;
    stem = stem.substr(start, end - start);

    auto is_digit = [](wchar_t c) { return c >= L'0' && c <= L'9'; };
    auto is_sep = [](wchar_t c) {
        return c == L' ' || c == L'-' || c == L'_' || c == L'.' || c == L')' || c == L']';
    };
    auto parse_1_to_999 = [&](size_t pos, size_t len) -> int {
        if (len == 0 || len > 3) return 0;  // Rejects 4-digit years (1993, 2026, etc.)
        int val = 0;
        for (size_t i = 0; i < len; ++i) {
            val = val * 10 + static_cast<int>(stem[pos + i] - L'0');
        }
        return (val >= 1 && val <= 999) ? val : 0;
    };

    // 1. Leading digits: whole stem ("01", "2") or followed by a separator ("01 - Intro", "02.Boss")
    if (is_digit(stem[0])) {
        size_t d = 0;
        while (d < stem.size() && is_digit(stem[d])) ++d;
        if (d == stem.size() || is_sep(stem[d])) {
            int v = parse_1_to_999(0, d);
            if (v > 0) return v;
        }
    }

    // 2. Classic game episode+map token: e<1-9>m<1-9> (e.g. "e1m1", "d_e1m2", "E2M9 - Fortress")
    for (size_t i = 0; i + 3 < stem.size(); ++i) {
        wchar_t c0 = stem[i];
        wchar_t c2 = stem[i + 2];
        bool ok_before = (i == 0 || is_sep(stem[i - 1]));
        bool ok_after = (i + 4 == stem.size() || is_sep(stem[i + 4]));
        if (ok_before && ok_after &&
            (c0 == L'e' || c0 == L'E') && (c2 == L'm' || c2 == L'M') &&
            stem[i + 1] >= L'1' && stem[i + 1] <= L'9' &&
            stem[i + 3] >= L'1' && stem[i + 3] <= L'9') {
            int ep = static_cast<int>(stem[i + 1] - L'0');
            int mp = static_cast<int>(stem[i + 3] - L'0');
            return ep * 10 + mp;
        }
    }

    // 3. Trailing 1..3 digits at end of stem ("level1", "level02", "Track 03", "Stage_12", "map05")
    if (is_digit(stem.back())) {
        size_t pos = stem.size();
        while (pos > 0 && is_digit(stem[pos - 1])) --pos;
        size_t dlen = stem.size() - pos;
        if (pos > 0 && dlen >= 1 && dlen <= 3) {
            int v = parse_1_to_999(pos, dlen);
            if (v > 0) return v;
        }
    }

    return 0;
}

int NaturalCompareNoCaseW(const std::wstring& a, const std::wstring& b) {
    auto lower = [](wchar_t c) -> wchar_t {
        if (c >= L'A' && c <= L'Z') return static_cast<wchar_t>(c - L'A' + L'a');
        return c;
    };
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        bool da = (a[i] >= L'0' && a[i] <= L'9');
        bool db = (b[j] >= L'0' && b[j] <= L'9');
        if (da && db) {
            size_t i0 = i, j0 = j;
            while (i < a.size() && a[i] == L'0') ++i;
            while (j < b.size() && b[j] == L'0') ++j;
            size_t i1 = i, j1 = j;
            while (i < a.size() && a[i] >= L'0' && a[i] <= L'9') ++i;
            while (j < b.size() && b[j] >= L'0' && b[j] <= L'9') ++j;
            size_t len_a = i - i1;
            size_t len_b = j - j1;
            if (len_a != len_b) return (len_a < len_b) ? -1 : 1;
            for (size_t k = 0; k < len_a; ++k) {
                if (a[i1 + k] != b[j1 + k]) return (a[i1 + k] < b[j1 + k]) ? -1 : 1;
            }
            size_t full_a = i - i0;
            size_t full_b = j - j0;
            if (full_a != full_b) return (full_a < full_b) ? -1 : 1;
        } else {
            wchar_t ca = lower(a[i]);
            wchar_t cb = lower(b[j]);
            if (ca != cb) return (ca < cb) ? -1 : 1;
            ++i;
            ++j;
        }
    }
    if (i < a.size()) return 1;
    if (j < b.size()) return -1;
    return 0;
}

bool IsMidiBuffer(const uint8_t* data, size_t size) {
    if (!data || size < 14) return false;
    if (std::memcmp(data, "MThd", 4) == 0) return true;
    if (size >= 20 && std::memcmp(data, "RIFF", 4) == 0 && std::memcmp(data + 8, "RMID", 4) == 0) return true;
    return false;
}

bool ParseMidiMemory(const uint8_t* data, size_t size, MidiSong& out_song, std::string* err) {
    return ParseAnyMemory(data, size, out_song, true, err);
}

bool ParseMidiFile(const std::wstring& path, MidiSong& out_song, std::string* err) {
    std::vector<uint8_t> buf;
    if (!ReadFileToMemory(path, buf, err)) return false;
    return ParseAnyMemory(buf.data(), buf.size(), out_song, true, err);
}

bool ParseMidiFileInfo(const std::wstring& path, MidiSongInfo& out_info, std::string* err) {
    std::vector<uint8_t> buf;
    if (!ReadFileToMemory(path, buf, err)) return false;
    MidiSong song;
    if (!ParseAnyMemory(buf.data(), buf.size(), song, false, err)) return false;
    out_info = std::move(song.info);
    return true;
}

}  // namespace midisynth
