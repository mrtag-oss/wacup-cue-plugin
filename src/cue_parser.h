#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace cuesheet {

constexpr int64_t kCueFramesPerSecond = 75;

struct CueTrack {
    int number = 0;               // 1..99
    std::wstring title;
    std::wstring performer;       // falls back to album performer
    std::wstring songwriter;      // falls back to album songwriter
    std::wstring isrc;
    std::wstring genre;           // falls back to album genre
    std::wstring date;            // falls back to album date
    std::wstring comment;         // falls back to album comment
    std::wstring replaygain_track_gain;
    std::wstring replaygain_track_peak;

    std::wstring raw_file;        // filename as written in CUE
    std::wstring audio_file;      // resolved full path on disk
    int file_index = -1;

    int64_t index00_frames = -1;  // pregap start in 75-fps frames (-1 if absent)
    int64_t index01_frames = 0;   // track start in 75-fps frames
    int64_t end_frames = -1;      // next track's INDEX 01 in same FILE, or -1 for EOF
    int64_t end_frames_excl_pregap = -1; // next track's INDEX 00 if present in same FILE, else end_frames
    int64_t pregap_frames = 0;
    int64_t postgap_frames = 0;
};

struct CueSheet {
    std::wstring cue_path;
    uint64_t file_mtime = 0;
    uint64_t file_size = 0;

    std::wstring title;           // Album title
    std::wstring performer;       // Album performer
    std::wstring album_artist;    // REM ALBUMARTIST or performer
    std::wstring songwriter;
    std::wstring genre;
    std::wstring date;
    std::wstring discid;
    std::wstring catalog;
    std::wstring comment;
    std::wstring discnumber;
    std::wstring totaldiscs;
    std::wstring replaygain_album_gain;
    std::wstring replaygain_album_peak;

    std::vector<std::wstring> files;
    std::vector<CueTrack> tracks;

    const CueTrack* FindTrack(int track_number) const;
};

// Parse a CUE file directly from disk.
bool ParseCueFile(const std::wstring& cue_path, CueSheet& out_sheet);

// Parse CUE content from a wide string (useful for unit tests).
bool ParseCueText(const std::wstring& text, const std::wstring& cue_path, CueSheet& out_sheet);

// Cached, thread-safe CUE sheet lookup (automatically reloads if file mtime/size changes).
std::shared_ptr<const CueSheet> GetCachedCueSheet(const std::wstring& cue_path);
void ClearCueCache();

// Optional explicit Windows codepage override for legacy non-UTF-8 .cue sheets.
// 0 = Auto-detect (BOM -> strict UTF-8 -> FILE filesystem match -> statistical CP1251/CP866/KOI8-R/CP1252/CJK).
void SetPreferredCueCodepage(uint32_t cp);
uint32_t GetPreferredCueCodepage();

// Virtual URI helpers.
// Primary format: "C:\path\to\album.cue#01.cue"
//   - Absolute local path (no "://") so WACUP Local Library (ml_ll) accepts it as local audio
//   - Ends with ".cue" so Winamp/WACUP extension dispatch routes it to in_cuesheet.dll
std::wstring MakeCueTrackUri(const std::wstring& cue_path, int track_number);

// Parses any of:
//   - "C:\path\to\album.cue#01.cue"    -> is_virtual=true, track_number=1  (primary)
//   - "cue://01|C:\path\to\album.cue"  -> is_virtual=true, track_number=1  (legacy)
//   - "cue://C:\path\to\album.cue|01"  -> is_virtual=true, track_number=1  (legacy)
//   - "C:\path\to\album.cue"           -> is_virtual=false, track_number=0
bool ParseCueUri(const wchar_t* input, std::wstring& out_cue_path, int& out_track_number, bool& out_is_virtual);

bool IsVirtualCueUri(const wchar_t* fn);
bool IsBareCueFile(const wchar_t* fn);
bool IsAnyCueInput(const wchar_t* fn);

// Time conversion helpers (75 CD frames per second).
int64_t CueFramesToMs(int64_t frames);
int64_t CueFramesToSamples(int64_t frames, uint32_t sample_rate);
int64_t SamplesToMs(int64_t samples, uint32_t sample_rate);
int64_t MsToSamples(int64_t ms, uint32_t sample_rate);

// Path helpers.
bool FileExistsW(const std::wstring& path);
std::wstring GetDirectoryOfPath(const std::wstring& path);
std::wstring GetFileNameOfPath(const std::wstring& path);
std::wstring GetFileExtensionLower(const std::wstring& path);
std::wstring NormalizePathForCompare(const std::wstring& path);
std::wstring CanonicalizePathIfShortW(const std::wstring& path);
bool PathsEqualInsensitive(const std::wstring& a, const std::wstring& b);

// Format display title for a CUE track (e.g. "Artist - Title").
std::wstring FormatTrackDisplayTitle(const CueSheet& sheet, const CueTrack& track);

// Case-folding and album-slot comparison helpers shared by Playlist Editor and Media Library.
std::wstring ToLowerUnicodeW(const std::wstring& s);
std::wstring StripFormatDisambiguationSuffix(const std::wstring& label);
bool AreCueSheetsSameAlbumSlot(const CueSheet& a, const CueSheet& b);

// Scans the same directory as `audio_path` for a .cue sheet whose FILE list references `audio_path`.
// Returns nullptr if none exists or if `audio_path` is not a local file path.
std::shared_ptr<const CueSheet> FindCompanionCueForAudioFile(const std::wstring& audio_path);

} // namespace cuesheet
