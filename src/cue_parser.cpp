#include "cue_parser.h"
#include "text_encoding.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <climits>
#include <cwctype>
#include <mutex>
#include <unordered_map>

namespace cuesheet {

namespace {

std::wstring TrimWhitespace(const std::wstring& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == L' ' || s[start] == L'\t' || s[start] == L'\r' || s[start] == L'\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == L' ' || s[end - 1] == L'\t' || s[end - 1] == L'\r' || s[end - 1] == L'\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

std::wstring ToUpperAscii(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& ch : out) {
        if (ch >= L'a' && ch <= L'z') {
            ch = static_cast<wchar_t>(ch - L'a' + L'A');
        }
    }
    return out;
}

std::wstring ToLowerAscii(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& ch : out) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return out;
}

// Reads the next token from line starting at pos.
// If quoted ("..."), returns exact content inside quotes (preserving spaces).
// Otherwise reads up to next whitespace.
bool ReadCueToken(const std::wstring& line, size_t& pos, std::wstring& out) {
    out.clear();
    const size_t n = line.size();
    while (pos < n && (line[pos] == L' ' || line[pos] == L'\t')) {
        ++pos;
    }
    if (pos >= n) {
        return false;
    }
    if (line[pos] == L'"') {
        ++pos;
        size_t start = pos;
        while (pos < n && line[pos] != L'"') {
            ++pos;
        }
        out = line.substr(start, pos - start);
        if (pos < n && line[pos] == L'"') {
            ++pos;
        }
        return true;
    } else {
        size_t start = pos;
        while (pos < n && line[pos] != L' ' && line[pos] != L'\t') {
            ++pos;
        }
        out = line.substr(start, pos - start);
        return true;
    }
}

// Reads the remainder of the line as a value (unquoting if wrapped in quotes).
std::wstring ReadCueRest(const std::wstring& line, size_t pos) {
    std::wstring rest = TrimWhitespace(line.substr(pos));
    if (rest.size() >= 2 && rest.front() == L'"' && rest.back() == L'"') {
        return rest.substr(1, rest.size() - 2);
    }
    return rest;
}

// Parses MM:SS:FF (75 frames/sec). Minutes may exceed 99 for long recordings.
bool ParseCueTimestamp(const std::wstring& s, int64_t& out_frames) {
    size_t c1 = s.find(L':');
    if (c1 == std::wstring::npos) return false;
    size_t c2 = s.find(L':', c1 + 1);
    if (c2 == std::wstring::npos) return false;

    auto parse_nonneg = [](const std::wstring& part, int64_t& val) -> bool {
        if (part.empty()) return false;
        int64_t acc = 0;
        for (wchar_t ch : part) {
            if (ch < L'0' || ch > L'9') return false;
            acc = acc * 10 + (ch - L'0');
            if (acc > 100000000LL) return false;
        }
        val = acc;
        return true;
    };

    int64_t mm = 0, ss = 0, ff = 0;
    if (!parse_nonneg(s.substr(0, c1), mm)) return false;
    if (!parse_nonneg(s.substr(c1 + 1, c2 - c1 - 1), ss)) return false;
    if (!parse_nonneg(s.substr(c2 + 1), ff)) return false;
    if (ss >= 60 || ff >= kCueFramesPerSecond) return false;

    out_frames = (mm * 60 + ss) * kCueFramesPerSecond + ff;
    return true;
}

bool ParseSmallInt(const std::wstring& s, int& out_val) {
    if (s.empty()) return false;
    int acc = 0;
    for (wchar_t ch : s) {
        if (ch < L'0' || ch > L'9') return false;
        acc = acc * 10 + (ch - L'0');
        if (acc > 9999) return false;
    }
    out_val = acc;
    return true;
}

bool IsAbsolutePath(const std::wstring& p) {
    if (p.size() >= 2 && p[1] == L':') return true;
    if (p.size() >= 2 && ((p[0] == L'\\' && p[1] == L'\\') || (p[0] == L'/' && p[1] == L'/'))) return true;
    return false;
}

std::wstring JoinPath(const std::wstring& dir, const std::wstring& rel) {
    if (dir.empty()) return rel;
    if (rel.empty()) return dir;
    wchar_t last = dir.back();
    if (last == L'\\' || last == L'/') {
        return dir + rel;
    }
    return dir + L'\\' + rel;
}

std::wstring StripExtension(const std::wstring& path) {
    size_t slash = path.find_last_of(L"\\/");
    size_t dot = path.find_last_of(L'.');
    if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) {
        return path.substr(0, dot);
    }
    return path;
}

std::wstring ResolveAudioFilePath(const std::wstring& cue_path, const std::wstring& raw_file) {
    std::wstring cue_dir = GetDirectoryOfPath(cue_path);
    std::wstring candidate = IsAbsolutePath(raw_file) ? raw_file : JoinPath(cue_dir, raw_file);

    // Replace forward slashes with backslashes for Win32 consistency
    std::replace(candidate.begin(), candidate.end(), L'/', L'\\');
    if (FileExistsW(candidate)) {
        return candidate;
    }

    // If raw_file was an absolute path from another machine, try just its filename in cue_dir
    std::wstring base_name = GetFileNameOfPath(raw_file);
    std::wstring local_candidate = JoinPath(cue_dir, base_name);
    if (FileExistsW(local_candidate)) {
        return local_candidate;
    }

    // Common real-world case: CUE references "Album.wav" after compression to .flac/.ape/.wv/.mp3/etc.
    static const wchar_t* kAudioExts[] = {
        L".flac", L".wv", L".ape", L".wav", L".mp3", L".tta",
        L".m4a",  L".ogg", L".opus", L".mpc", L".aiff", L".aif",
        L".shn",  L".dsf", L".dff", L".wma", L".tak"
    };

    std::wstring stem = StripExtension(local_candidate);
    for (const wchar_t* ext : kAudioExts) {
        std::wstring alt = stem + ext;
        if (FileExistsW(alt)) {
            return alt;
        }
    }

    // Fallback: try <cue_filename_stem>.<ext> in cue_dir
    std::wstring cue_stem = StripExtension(cue_path);
    for (const wchar_t* ext : kAudioExts) {
        std::wstring alt = cue_stem + ext;
        if (FileExistsW(alt)) {
            return alt;
        }
    }

    // Return primary candidate even if missing so callers can report the expected path
    return candidate;
}

std::atomic<uint32_t> g_preferred_cue_cp{0};

// Extracts raw (un-decoded) FILE "..." arguments that contain non-ASCII bytes (>= 0x80).
std::vector<std::string> ExtractNonAsciiRawFileTokens(const char* data, size_t len) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos < len) {
        size_t nl = pos;
        while (nl < len && data[nl] != '\n') ++nl;
        size_t ls = pos;
        while (ls < nl && (data[ls] == ' ' || data[ls] == '\t' || data[ls] == '\r')) ++ls;
        if (nl - ls >= 5 &&
            (data[ls] == 'F' || data[ls] == 'f') &&
            (data[ls + 1] == 'I' || data[ls + 1] == 'i') &&
            (data[ls + 2] == 'L' || data[ls + 2] == 'l') &&
            (data[ls + 3] == 'E' || data[ls + 3] == 'e') &&
            (data[ls + 4] == ' ' || data[ls + 4] == '\t')) {
            size_t p = ls + 5;
            while (p < nl && (data[p] == ' ' || data[p] == '\t')) ++p;
            std::string tok;
            if (p < nl && data[p] == '"') {
                ++p;
                size_t ts = p;
                while (p < nl && data[p] != '"') ++p;
                tok.assign(data + ts, p - ts);
            } else {
                size_t ts = p;
                while (p < nl && data[p] != ' ' && data[p] != '\t' && data[p] != '\r') ++p;
                tok.assign(data + ts, p - ts);
            }
            bool has_high = false;
            for (unsigned char ch : tok) {
                if (ch >= 0x80u) { has_high = true; break; }
            }
            if (has_high) {
                out.push_back(std::move(tok));
                if (out.size() >= 4) break;
            }
        }
        pos = nl + 1;
    }
    return out;
}

bool DoesDecodedFileTokenExistOnDisk(const std::wstring& cue_path, const std::wstring& decoded_raw) {
    if (decoded_raw.empty()) return false;
    std::wstring cue_dir = GetDirectoryOfPath(cue_path);
    std::wstring candidate = IsAbsolutePath(decoded_raw) ? decoded_raw : JoinPath(cue_dir, decoded_raw);
    std::replace(candidate.begin(), candidate.end(), L'/', L'\\');
    if (FileExistsW(candidate)) return true;

    std::wstring base_name = GetFileNameOfPath(decoded_raw);
    std::wstring local_cand = JoinPath(cue_dir, base_name);
    if (FileExistsW(local_cand)) return true;

    static const wchar_t* kAudioExts[] = {
        L".flac", L".wv", L".ape", L".wav", L".mp3", L".tta",
        L".m4a",  L".ogg", L".opus", L".mpc", L".aiff", L".aif",
        L".shn",  L".dsf", L".dff", L".wma", L".tak"
    };
    std::wstring stem = StripExtension(local_cand);
    for (const wchar_t* ext : kAudioExts) {
        if (FileExistsW(stem + ext)) return true;
    }

    // Also check exact match against the .cue file's own Unicode stem
    if (!cue_path.empty()) {
        std::wstring cue_stem = StripExtension(GetFileNameOfPath(cue_path));
        std::wstring dec_stem = StripExtension(base_name);
        if (!cue_stem.empty() && ToLowerUnicodeW(cue_stem) == ToLowerUnicodeW(dec_stem)) {
            return true;
        }
    }
    return false;
}

// Ground-truth oracle: if FILE "..." contains non-ASCII bytes, test which candidate codepage
// resolves directly to an existing audio file in cue_path's folder (or matches the .cue stem).
UINT DetectCueCodePageByFilesystem(const char* data, size_t len, const std::wstring& cue_path) {
    if (cue_path.empty()) return 0;
    auto tokens = ExtractNonAsciiRawFileTokens(data, len);
    if (tokens.empty()) return 0;

    const UINT acp = GetACP();
    const UINT candidates[] = {
        1251u, 1252u, 866u, 20866u, 932u, 936u, 949u, 950u,
        1250u, 1253u, 1254u, 1257u, 1258u, acp
    };
    for (UINT cp : candidates) {
        if (cp == 0 || cp == CP_UTF8 || !IsValidCodePage(cp)) continue;
        bool matched = false;
        for (const auto& tok : tokens) {
            if (tok.size() > static_cast<size_t>(INT_MAX)) continue;
            std::wstring dec;
            if (wacup_text::detail::DecodeWithCodePage(cp, 0, tok.data(), static_cast<int>(tok.size()), dec)) {
                if (DoesDecodedFileTokenExistOnDisk(cue_path, dec)) {
                    matched = true;
                    break;
                }
            }
        }
        if (matched) return cp;
    }
    return 0;
}

bool DecodeBytesToWide(const std::vector<uint8_t>& bytes, const std::wstring& cue_path, std::wstring& out) {
    out.clear();
    if (bytes.empty()) {
        return true;
    }

    // UTF-16 LE BOM
    if (bytes.size() >= 2 && bytes[0] == 0xFF && bytes[1] == 0xFE) {
        size_t count = (bytes.size() - 2) / 2;
        out.resize(count);
        for (size_t i = 0; i < count; ++i) {
            out[i] = static_cast<wchar_t>(bytes[2 + i * 2] | (bytes[2 + i * 2 + 1] << 8));
        }
        return true;
    }

    // UTF-16 BE BOM
    if (bytes.size() >= 2 && bytes[0] == 0xFE && bytes[1] == 0xFF) {
        size_t count = (bytes.size() - 2) / 2;
        out.resize(count);
        for (size_t i = 0; i < count; ++i) {
            out[i] = static_cast<wchar_t>((bytes[2 + i * 2] << 8) | bytes[2 + i * 2 + 1]);
        }
        return true;
    }

    size_t offset = 0;
    bool has_utf8_bom = (bytes.size() >= 3 && bytes[0] == 0xEF && bytes[1] == 0xBB && bytes[2] == 0xBF);
    if (has_utf8_bom) {
        offset = 3;
    }

    const char* data = reinterpret_cast<const char*>(bytes.data() + offset);
    const size_t raw_len = bytes.size() - offset;
    if (raw_len == 0) {
        return true;
    }
    if (raw_len > static_cast<size_t>(INT_MAX)) {
        return false;
    }
    int len = static_cast<int>(raw_len);

    // Try strict UTF-8 first
    if (wacup_text::detail::DecodeWithCodePage(CP_UTF8, MB_ERR_INVALID_CHARS, data, len, out)) {
        return true;
    }

    // Optional explicit legacy codepage override from plugin settings
    uint32_t forced_cp = g_preferred_cue_cp.load(std::memory_order_acquire);
    if (forced_cp != 0) {
        UINT cp = (forced_cp == 1u) ? CP_ACP : static_cast<UINT>(forced_cp);
        if (wacup_text::detail::DecodeWithCodePage(cp, 0, data, len, out)) {
            return true;
        }
    }

    // Signal A: Exact filesystem match on FILE "..." directive (handles CP1251/etc. on English Windows 100% accurately)
    UINT fs_cp = DetectCueCodePageByFilesystem(data, static_cast<size_t>(len), cue_path);
    if (fs_cp != 0 && wacup_text::detail::DecodeWithCodePage(fs_cp, 0, data, len, out)) {
        return true;
    }

    // Signal B: Smart statistical & Unicode path-script codepage detection (CP1251 / KOI8-R / CP866 / CP1252 / CJK)
    UINT det_cp = wacup_text::DetectLegacyCodePage(data, len, cue_path);
    if (wacup_text::detail::DecodeWithCodePage(det_cp, 0, data, len, out)) {
        return true;
    }

    // Ultimate fallback to system ANSI code page
    return wacup_text::detail::DecodeWithCodePage(CP_ACP, 0, data, len, out);
}

bool GetFileStatW(const std::wstring& path, uint64_t& out_mtime, uint64_t& out_size) {
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        return false;
    }
    out_mtime = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
                static_cast<uint64_t>(fad.ftLastWriteTime.dwLowDateTime);
    out_size = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
               static_cast<uint64_t>(fad.nFileSizeLow);
    return true;
}

std::mutex g_cache_mutex;
std::unordered_map<std::wstring, std::shared_ptr<const CueSheet>> g_cue_cache;

} // namespace

const CueTrack* CueSheet::FindTrack(int track_number) const {
    for (const auto& t : tracks) {
        if (t.number == track_number) {
            return &t;
        }
    }
    return nullptr;
}

bool FileExistsW(const std::wstring& path) {
    if (path.empty()) return false;
    DWORD attr = GetFileAttributesW(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

std::wstring GetDirectoryOfPath(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return L"";
    }
    return path.substr(0, pos);
}

std::wstring GetFileNameOfPath(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos) {
        return path;
    }
    return path.substr(pos + 1);
}

std::wstring GetFileExtensionLower(const std::wstring& path) {
    size_t slash = path.find_last_of(L"\\/");
    size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) {
        return L"";
    }
    return ToLowerAscii(path.substr(dot + 1));
}

std::wstring NormalizePathForCompare(const std::wstring& path) {
    if (path.empty()) return L"";
    wchar_t buf[4096];
    DWORD n = GetFullPathNameW(path.c_str(), 4096, buf, nullptr);
    std::wstring res = (n > 0 && n < 4096) ? std::wstring(buf, n) : path;
    if (res.find(L'~') != std::wstring::npos) {
        DWORD ln = GetLongPathNameW(res.c_str(), buf, 4096);
        if (ln > 0 && ln < 4096) {
            res.assign(buf, ln);
        }
    }
    for (wchar_t& ch : res) {
        if (ch == L'/') ch = L'\\';
    }
    CharLowerBuffW(&res[0], static_cast<DWORD>(res.size()));
    return res;
}

std::wstring CanonicalizePathIfShortW(const std::wstring& path) {
    if (path.empty()) return path;
    if (path.find(L'~') == std::wstring::npos) return path;
    if (path.find(L"://") != std::wstring::npos || IsVirtualCueUri(path.c_str())) return path;
    wchar_t buf[4096];
    DWORD ln = GetLongPathNameW(path.c_str(), buf, 4096);
    if (ln > 0 && ln < 4096) {
        return std::wstring(buf, ln);
    }
    return path;
}

bool PathsEqualInsensitive(const std::wstring& a, const std::wstring& b) {
    return NormalizePathForCompare(a) == NormalizePathForCompare(b);
}

int64_t CueFramesToMs(int64_t frames) {
    if (frames <= 0) return 0;
    return (frames * 1000LL + (kCueFramesPerSecond / 2)) / kCueFramesPerSecond;
}

int64_t CueFramesToSamples(int64_t frames, uint32_t sample_rate) {
    if (frames <= 0 || sample_rate == 0) return 0;
    // Exact for 44100 Hz: 44100 / 75 = 588 samples/frame.
    // Split into whole seconds + remainder to prevent int64_t multiply overflow,
    // while preserving rounded integer math for 48000 / 96000 Hz cleanly too.
    const int64_t sr = static_cast<int64_t>(sample_rate);
    const int64_t secs = frames / kCueFramesPerSecond;
    const int64_t rem = frames % kCueFramesPerSecond;
    return secs * sr + (rem * sr + (kCueFramesPerSecond / 2)) / kCueFramesPerSecond;
}

int64_t SamplesToMs(int64_t samples, uint32_t sample_rate) {
    if (samples <= 0 || sample_rate == 0) return 0;
    return (samples * 1000LL + static_cast<int64_t>(sample_rate) / 2) / static_cast<int64_t>(sample_rate);
}

int64_t MsToSamples(int64_t ms, uint32_t sample_rate) {
    if (ms <= 0 || sample_rate == 0) return 0;
    return (ms * static_cast<int64_t>(sample_rate)) / 1000LL;
}

bool ParseCueText(const std::wstring& text, const std::wstring& cue_path, CueSheet& out_sheet) {
    out_sheet = CueSheet{};
    out_sheet.cue_path = cue_path;

    std::wstring current_raw_file;
    std::wstring current_audio_file;
    int current_file_index = -1;

    bool in_track = false;
    bool current_track_is_audio = false;
    CueTrack current_track;
    bool current_track_has_index01 = false;

    auto flush_track = [&]() {
        if (in_track && current_track_is_audio && current_track.number > 0) {
            if (!current_track_has_index01 && current_track.index00_frames >= 0) {
                current_track.index01_frames = current_track.index00_frames;
            }
            out_sheet.tracks.push_back(current_track);
        }
        in_track = false;
        current_track_is_audio = false;
        current_track_has_index01 = false;
        current_track = CueTrack{};
    };

    size_t line_start = 0;
    const size_t total = text.size();
    while (line_start <= total) {
        size_t line_end = text.find(L'\n', line_start);
        if (line_end == std::wstring::npos) {
            line_end = total;
        }
        std::wstring line = TrimWhitespace(text.substr(line_start, line_end - line_start));
        line_start = line_end + 1;

        if (line.empty()) {
            continue;
        }

        size_t pos = 0;
        std::wstring cmd;
        if (!ReadCueToken(line, pos, cmd)) {
            continue;
        }
        cmd = ToUpperAscii(cmd);

        if (cmd == L"REM") {
            std::wstring key;
            if (!ReadCueToken(line, pos, key)) {
                continue;
            }
            key = ToUpperAscii(key);
            std::wstring val = ReadCueRest(line, pos);
            if (in_track) {
                if (key == L"GENRE") current_track.genre = val;
                else if (key == L"DATE") current_track.date = val;
                else if (key == L"COMMENT") current_track.comment = val;
                else if (key == L"COMPOSER") current_track.songwriter = val;
                else if (key == L"REPLAYGAIN_TRACK_GAIN") current_track.replaygain_track_gain = val;
                else if (key == L"REPLAYGAIN_TRACK_PEAK") current_track.replaygain_track_peak = val;
            } else {
                if (key == L"GENRE") out_sheet.genre = val;
                else if (key == L"DATE") out_sheet.date = val;
                else if (key == L"DISCID") out_sheet.discid = val;
                else if (key == L"COMMENT") out_sheet.comment = val;
                else if (key == L"DISCNUMBER") out_sheet.discnumber = val;
                else if (key == L"TOTALDISCS") out_sheet.totaldiscs = val;
                else if (key == L"ALBUMARTIST") out_sheet.album_artist = val;
                else if (key == L"REPLAYGAIN_ALBUM_GAIN") out_sheet.replaygain_album_gain = val;
                else if (key == L"REPLAYGAIN_ALBUM_PEAK") out_sheet.replaygain_album_peak = val;
            }
        } else if (cmd == L"CATALOG") {
            out_sheet.catalog = ReadCueRest(line, pos);
        } else if (cmd == L"FILE") {
            // Note: In multi-file CUE sheets, INDEX 00 of track N+1 may appear
            // at the end of track N's FILE before the next FILE directive, or FILE
            // may appear before TRACK. Flush any pending track when a new FILE starts
            // ONLY if we already saw INDEX 01 for it; wait - standard CUE allows:
            //   FILE "a.flac" WAVE
            //     TRACK 01 AUDIO
            //       INDEX 01 00:00:00
            //     TRACK 02 AUDIO
            //       INDEX 00 03:00:00
            //   FILE "b.flac" WAVE
            //       INDEX 01 00:00:00
            // Handle both cases cleanly!
            std::wstring raw_file;
            if (!ReadCueToken(line, pos, raw_file)) {
                continue;
            }
            std::wstring resolved = ResolveAudioFilePath(cue_path, raw_file);
            int fidx = -1;
            for (size_t i = 0; i < out_sheet.files.size(); ++i) {
                if (PathsEqualInsensitive(out_sheet.files[i], resolved)) {
                    fidx = static_cast<int>(i);
                    break;
                }
            }
            if (fidx < 0) {
                fidx = static_cast<int>(out_sheet.files.size());
                out_sheet.files.push_back(resolved);
            }
            current_raw_file = raw_file;
            current_audio_file = resolved;
            current_file_index = fidx;

            if (in_track && !current_track_has_index01) {
                // Track started before this FILE directive (its INDEX 01 is in this new FILE)
                current_track.raw_file = current_raw_file;
                current_track.audio_file = current_audio_file;
                current_track.file_index = current_file_index;
                current_track.index00_frames = -1; // pregap was in previous file
            } else if (in_track) {
                flush_track();
            }
        } else if (cmd == L"TRACK") {
            flush_track();
            std::wstring num_tok, type_tok;
            if (!ReadCueToken(line, pos, num_tok) || !ReadCueToken(line, pos, type_tok)) {
                continue;
            }
            int trk_num = 0;
            if (!ParseSmallInt(num_tok, trk_num) || trk_num <= 0) {
                continue;
            }
            in_track = true;
            current_track_is_audio = (ToUpperAscii(type_tok) == L"AUDIO");
            current_track = CueTrack{};
            current_track.number = trk_num;
            current_track.raw_file = current_raw_file;
            current_track.audio_file = current_audio_file;
            current_track.file_index = current_file_index;
        } else if (cmd == L"TITLE") {
            std::wstring val = ReadCueRest(line, pos);
            if (in_track) current_track.title = val;
            else out_sheet.title = val;
        } else if (cmd == L"PERFORMER") {
            std::wstring val = ReadCueRest(line, pos);
            if (in_track) current_track.performer = val;
            else out_sheet.performer = val;
        } else if (cmd == L"SONGWRITER") {
            std::wstring val = ReadCueRest(line, pos);
            if (in_track) current_track.songwriter = val;
            else out_sheet.songwriter = val;
        } else if (cmd == L"ISRC" && in_track) {
            current_track.isrc = ReadCueRest(line, pos);
        } else if (cmd == L"PREGAP" && in_track) {
            std::wstring ts;
            if (ReadCueToken(line, pos, ts)) {
                int64_t fr = 0;
                if (ParseCueTimestamp(ts, fr)) {
                    current_track.pregap_frames = fr;
                }
            }
        } else if (cmd == L"POSTGAP" && in_track) {
            std::wstring ts;
            if (ReadCueToken(line, pos, ts)) {
                int64_t fr = 0;
                if (ParseCueTimestamp(ts, fr)) {
                    current_track.postgap_frames = fr;
                }
            }
        } else if (cmd == L"INDEX" && in_track) {
            std::wstring idx_tok, ts_tok;
            if (!ReadCueToken(line, pos, idx_tok) || !ReadCueToken(line, pos, ts_tok)) {
                continue;
            }
            int idx_num = -1;
            int64_t frames = 0;
            if (!ParseSmallInt(idx_tok, idx_num) || !ParseCueTimestamp(ts_tok, frames)) {
                continue;
            }
            if (idx_num == 0) {
                current_track.index00_frames = frames;
            } else if (idx_num == 1) {
                current_track.index01_frames = frames;
                current_track_has_index01 = true;
            }
        }
    }

    flush_track();

    if (out_sheet.tracks.empty()) {
        return false;
    }

    if (out_sheet.album_artist.empty()) {
        out_sheet.album_artist = out_sheet.performer;
    }

    // Fill defaults and compute end_frames for consecutive tracks in the same FILE
    for (size_t i = 0; i < out_sheet.tracks.size(); ++i) {
        CueTrack& tr = out_sheet.tracks[i];
        if (tr.performer.empty()) tr.performer = out_sheet.performer;
        if (tr.songwriter.empty()) tr.songwriter = out_sheet.songwriter;
        if (tr.genre.empty()) tr.genre = out_sheet.genre;
        if (tr.date.empty()) tr.date = out_sheet.date;
        if (tr.comment.empty()) tr.comment = out_sheet.comment;

        if (i + 1 < out_sheet.tracks.size()) {
            const CueTrack& next = out_sheet.tracks[i + 1];
            if (next.file_index == tr.file_index && next.index01_frames >= tr.index01_frames) {
                tr.end_frames = next.index01_frames;
                if (next.index00_frames >= tr.index01_frames && next.index00_frames <= next.index01_frames) {
                    tr.end_frames_excl_pregap = next.index00_frames;
                } else {
                    tr.end_frames_excl_pregap = tr.end_frames;
                }
            } else {
                tr.end_frames = -1;
                tr.end_frames_excl_pregap = -1;
            }
        } else {
            tr.end_frames = -1;
            tr.end_frames_excl_pregap = -1;
        }
    }

    return true;
}

bool ParseCueFile(const std::wstring& cue_path, CueSheet& out_sheet) {
    HANDLE hFile = CreateFileW(cue_path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    LARGE_INTEGER li = {};
    if (!GetFileSizeEx(hFile, &li) || li.QuadPart <= 0 || li.QuadPart > 8 * 1024 * 1024) {
        CloseHandle(hFile);
        return false;
    }

    std::vector<uint8_t> bytes(static_cast<size_t>(li.QuadPart));
    DWORD read = 0;
    BOOL ok = ReadFile(hFile, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr);
    FILETIME ftWrite = {};
    GetFileTime(hFile, nullptr, nullptr, &ftWrite);
    CloseHandle(hFile);

    if (!ok || read == 0) {
        return false;
    }
    bytes.resize(read);

    std::wstring text;
    if (!DecodeBytesToWide(bytes, cue_path, text)) {
        return false;
    }

    // Normalize cue_path to full path if possible
    wchar_t full_buf[4096];
    DWORD full_len = GetFullPathNameW(cue_path.c_str(), 4096, full_buf, nullptr);
    std::wstring norm_path = (full_len > 0 && full_len < 4096) ? std::wstring(full_buf, full_len) : cue_path;

    if (!ParseCueText(text, norm_path, out_sheet)) {
        return false;
    }

    out_sheet.file_mtime = (static_cast<uint64_t>(ftWrite.dwHighDateTime) << 32) |
                           static_cast<uint64_t>(ftWrite.dwLowDateTime);
    out_sheet.file_size = static_cast<uint64_t>(li.QuadPart);
    return true;
}

std::shared_ptr<const CueSheet> GetCachedCueSheet(const std::wstring& cue_path) {
    if (cue_path.empty()) return nullptr;

    uint64_t mtime = 0, fsize = 0;
    if (!GetFileStatW(cue_path, mtime, fsize)) {
        return nullptr;
    }

    std::wstring key = NormalizePathForCompare(cue_path);
    {
        std::lock_guard<std::mutex> lock(g_cache_mutex);
        auto it = g_cue_cache.find(key);
        if (it != g_cue_cache.end() && it->second &&
            it->second->file_mtime == mtime && it->second->file_size == fsize) {
            return it->second;
        }
    }

    auto parsed = std::make_shared<CueSheet>();
    if (!ParseCueFile(cue_path, *parsed)) {
        return nullptr;
    }

    {
        std::lock_guard<std::mutex> lock(g_cache_mutex);
        if (g_cue_cache.size() > 64) {
            g_cue_cache.clear();
        }
        g_cue_cache[key] = parsed;
    }
    return parsed;
}

void ClearCueCache() {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    g_cue_cache.clear();
}

void SetPreferredCueCodepage(uint32_t cp) {
    uint32_t prev = g_preferred_cue_cp.exchange(cp, std::memory_order_acq_rel);
    if (prev != cp) {
        ClearCueCache();
    }
}

uint32_t GetPreferredCueCodepage() {
    return g_preferred_cue_cp.load(std::memory_order_acquire);
}

namespace {

bool ParseHashVirtualCueUri(const wchar_t* input, std::wstring& out_cue_path, int& out_track_number) {
    // Primary format: "<cue_path>#<NN>.cue" (where <cue_path> ends with ".cue", case-insensitive)
    if (!input || !input[0]) return false;
    if (wcsstr(input, L"://") != nullptr) return false;
    size_t len = wcslen(input);
    // Minimum: "a.cue#1.cue" (11 chars)
    if (len < 11) return false;
    if (_wcsicmp(input + len - 4, L".cue") != 0) return false;

    size_t pos = len - 4;
    size_t digits_end = pos;
    while (pos > 0 && input[pos - 1] >= L'0' && input[pos - 1] <= L'9') {
        --pos;
    }
    if (pos == digits_end || pos == 0 || input[pos - 1] != L'#') {
        return false;
    }
    size_t hash_pos = pos - 1;
    if (hash_pos < 5 || _wcsnicmp(input + hash_pos - 4, L".cue", 4) != 0) {
        return false;
    }
    int trk = 0;
    std::wstring num_str(input + pos, digits_end - pos);
    if (!ParseSmallInt(num_str, trk) || trk <= 0) {
        return false;
    }
    out_cue_path.assign(input, hash_pos);
    out_track_number = trk;
    return true;
}

} // namespace

std::wstring MakeCueTrackUri(const std::wstring& cue_path, int track_number) {
    wchar_t num_buf[16];
    wsprintfW(num_buf, L"%02d", track_number);
    return cue_path + L"#" + num_buf + L".cue";
}

bool IsVirtualCueUri(const wchar_t* fn) {
    if (!fn || !fn[0]) return false;
    if (_wcsnicmp(fn, L"cue://", 6) == 0) return true;
    std::wstring dummy_path;
    int dummy_trk = 0;
    return ParseHashVirtualCueUri(fn, dummy_path, dummy_trk);
}

bool IsBareCueFile(const wchar_t* fn) {
    if (!fn || !fn[0]) return false;
    if (IsVirtualCueUri(fn)) return false;
    // Reject other URL schemes (http://, zip://, etc.)
    if (wcsstr(fn, L"://") != nullptr) return false;
    size_t len = wcslen(fn);
    return (len >= 4 && _wcsicmp(fn + len - 4, L".cue") == 0);
}

bool IsAnyCueInput(const wchar_t* fn) {
    return IsVirtualCueUri(fn) || IsBareCueFile(fn);
}

bool ParseCueUri(const wchar_t* input, std::wstring& out_cue_path, int& out_track_number, bool& out_is_virtual) {
    out_cue_path.clear();
    out_track_number = 0;
    out_is_virtual = false;
    if (!input || !input[0]) {
        return false;
    }

    // Primary local-path format: C:\path\to\album.cue#01.cue
    if (ParseHashVirtualCueUri(input, out_cue_path, out_track_number)) {
        out_is_virtual = true;
        return true;
    }

    // Legacy URL formats: cue://01|C:\path\to\album.cue, cue://C:\path\to\album.cue|01, cue://C:\path\to\album.cue#01
    if (_wcsnicmp(input, L"cue://", 6) == 0) {
        std::wstring body(input + 6);
        size_t pipe = body.find(L'|');
        if (pipe == std::wstring::npos) {
            size_t hash = body.find_last_of(L'#');
            if (hash != std::wstring::npos) {
                int trk = 0;
                if (ParseSmallInt(body.substr(hash + 1), trk) && trk > 0) {
                    out_cue_path = body.substr(0, hash);
                    out_track_number = trk;
                    out_is_virtual = true;
                    return !out_cue_path.empty();
                }
            }
            return false;
        }

        std::wstring left = body.substr(0, pipe);
        std::wstring right = body.substr(pipe + 1);

        int trk = 0;
        if (ParseSmallInt(left, trk) && trk > 0 && !right.empty()) {
            out_cue_path = right;
            out_track_number = trk;
            out_is_virtual = true;
            return true;
        }
        if (ParseSmallInt(right, trk) && trk > 0 && !left.empty()) {
            out_cue_path = left;
            out_track_number = trk;
            out_is_virtual = true;
            return true;
        }
        return false;
    }

    if (IsBareCueFile(input)) {
        out_cue_path = input;
        out_track_number = 0;
        out_is_virtual = false;
        return true;
    }

    return false;
}

std::wstring FormatTrackDisplayTitle(const CueSheet& sheet, const CueTrack& track) {
    std::wstring artist = !track.performer.empty() ? track.performer : sheet.performer;
    std::wstring title = track.title;
    if (title.empty()) {
        wchar_t buf[32];
        wsprintfW(buf, L"Track %02d", track.number);
        title = buf;
    }
    if (!artist.empty()) {
        return artist + L" - " + title;
    }
    return title;
}

std::wstring ToLowerUnicodeW(const std::wstring& s) {
    if (s.empty()) return s;
    std::wstring out = s;
    CharLowerBuffW(&out[0], static_cast<DWORD>(out.size()));
    return out;
}

std::wstring StripFormatDisambiguationSuffix(const std::wstring& label) {
    if (label.size() < 5 || label.back() != L']') {
        return label;
    }
    size_t open = label.rfind(L" [");
    if (open == std::wstring::npos || open == 0) {
        return label;
    }
    std::wstring inner = label.substr(open + 2, label.size() - open - 3);
    if (inner.empty()) {
        return label;
    }
    // Optional " #<digits>" suffix inside brackets, e.g. "[M4A #2]"
    size_t sp = inner.find(L' ');
    std::wstring fmt = inner;
    if (sp != std::wstring::npos) {
        fmt = inner.substr(0, sp);
        std::wstring rest = inner.substr(sp + 1);
        if (rest.size() < 2 || rest[0] != L'#') {
            return label;
        }
        for (size_t i = 1; i < rest.size(); ++i) {
            if (rest[i] < L'0' || rest[i] > L'9') {
                return label;
            }
        }
    }
    std::wstring fmt_low = ToLowerUnicodeW(fmt);
    static const wchar_t* kKnownTags[] = {
        L"flac", L"mp3", L"ogg", L"opus", L"m4a", L"mp4", L"aac", L"alac",
        L"wav", L"tta", L"tak", L"wv", L"ape", L"wma", L"cue", L"aif",
        L"aiff", L"mpc", L"dsf", L"dff"
    };
    for (const wchar_t* tag : kKnownTags) {
        if (fmt_low == tag) {
            std::wstring stripped = label.substr(0, open);
            while (!stripped.empty() && stripped.back() == L' ') {
                stripped.pop_back();
            }
            return stripped;
        }
    }
    return label;
}

bool AreCueSheetsSameAlbumSlot(const CueSheet& a, const CueSheet& b) {
    if (!a.cue_path.empty() && !b.cue_path.empty() &&
        NormalizePathForCompare(a.cue_path) == NormalizePathForCompare(b.cue_path)) {
        return true;
    }
    if (a.title.empty() || b.title.empty()) {
        return false;
    }
    if (ToLowerUnicodeW(a.title) != ToLowerUnicodeW(b.title)) {
        return false;
    }

    // Preserve multi-disc editions (e.g. Disc 1 + Disc 2 of the same album).
    int disc_a = a.discnumber.empty() ? -1 : _wtoi(a.discnumber.c_str());
    int disc_b = b.discnumber.empty() ? -1 : _wtoi(b.discnumber.c_str());
    if (disc_a > 0 && disc_b > 0 && disc_a != disc_b) {
        return false;
    }

    // Require at least one overlapping track number (so split discs without DISCNUMBER stay united).
    bool track_overlap = false;
    for (const auto& ta : a.tracks) {
        for (const auto& tb : b.tracks) {
            if (ta.number > 0 && ta.number == tb.number) {
                track_overlap = true;
                break;
            }
        }
        if (track_overlap) break;
    }
    if (!track_overlap) {
        return false;
    }

    // Do not merge unrelated artists sharing a generic title like "Greatest Hits".
    std::wstring aa_a = ToLowerUnicodeW(a.album_artist.empty() ? a.performer : a.album_artist);
    std::wstring aa_b = ToLowerUnicodeW(b.album_artist.empty() ? b.performer : b.album_artist);
    if (!aa_a.empty() && !aa_b.empty() && aa_a != aa_b) {
        bool shared_artist = false;
        for (const auto& ta : a.tracks) {
            if (ta.performer.empty()) continue;
            std::wstring pa = ToLowerUnicodeW(ta.performer);
            for (const auto& tb : b.tracks) {
                if (!tb.performer.empty() && ToLowerUnicodeW(tb.performer) == pa) {
                    shared_artist = true;
                    break;
                }
            }
            if (shared_artist) break;
        }
        if (!shared_artist) {
            return false;
        }
    }

    return true;
}

std::shared_ptr<const CueSheet> FindCompanionCueForAudioFile(const std::wstring& audio_path) {
    if (audio_path.empty() || IsAnyCueInput(audio_path.c_str())) {
        return nullptr;
    }
    if (audio_path.find(L"://") != std::wstring::npos) {
        return nullptr;
    }
    std::wstring dir = GetDirectoryOfPath(audio_path);
    if (dir.empty()) {
        return nullptr;
    }

    std::wstring target_norm = NormalizePathForCompare(audio_path);
    std::wstring pattern = dir;
    if (pattern.back() != L'\\' && pattern.back() != L'/') {
        pattern += L'\\';
    }
    pattern += L"*.cue";

    WIN32_FIND_DATAW fd = {};
    HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
    if (hFind == INVALID_HANDLE_VALUE) {
        return nullptr;
    }

    std::shared_ptr<const CueSheet> matched;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            continue;
        }
        std::wstring cue_full = JoinPath(dir, fd.cFileName);
        auto sheet = GetCachedCueSheet(cue_full);
        if (!sheet || sheet->tracks.empty()) {
            continue;
        }
        for (const auto& f : sheet->files) {
            if (NormalizePathForCompare(f) == target_norm) {
                matched = sheet;
                break;
            }
        }
        if (matched) {
            break;
        }
    } while (FindNextFileW(hFind, &fd));

    FindClose(hFind);
    return matched;
}

} // namespace cuesheet
