#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace midisynth {

enum class MidiFileContainer : uint8_t {
    Unknown = 0,
    Smf = 1,   // Standard MIDI File (.mid, .midi, .kar, .smf)
    Riff = 2,  // RIFF MIDI (.rmi, .rmid)
};

struct MidiEvent {
    double time_sec = 0.0;       // Absolute timestamp in seconds
    uint32_t tick = 0;           // Original MIDI tick
    uint32_t order = 0;          // Stable tie-breaker preserving track/file order
    uint8_t status = 0;          // Status byte (0x80..0xEF, 0xF0/0xF7 SysEx)
    uint8_t data1 = 0;           // First data byte
    uint8_t data2 = 0;           // Second data byte
    uint16_t track = 0;          // Track index
    std::vector<uint8_t> sysex;  // Full SysEx payload (including 0xF0 .. 0xF7) when status == 0xF0
};

struct MidiSongInfo {
    MidiFileContainer container = MidiFileContainer::Unknown;
    uint16_t format = 0;         // SMF 0, 1, or 2
    uint16_t num_tracks = 0;
    uint16_t division = 480;     // Raw division header
    bool is_smpte = false;
    uint32_t duration_ms = 0;
    double initial_bpm = 120.0;
    uint32_t tempo_changes = 0;
    uint32_t note_count = 0;
    uint32_t event_count = 0;
    uint16_t used_channels_mask = 0;

    std::wstring title;
    std::wstring artist;
    std::wstring album;
    std::wstring copyright;
    std::wstring comment;
    std::wstring genre;
    std::wstring year;
    std::wstring lyrics_preview;
    std::string reset_standard;  // "GM", "GS", "XG", or ""
};

struct MidiSong {
    MidiSongInfo info;
    std::vector<MidiEvent> events;
};

// Returns true if extension is a supported MIDI extension (.mid, .midi, .rmi, .rmid, .kar, .smf).
bool IsMidiExtension(const std::wstring& path);

// Best-effort positive track number (1..999) inferred from a MIDI filename
// (e.g. "level1.mid" -> 1, "02 - Battle.mid" -> 2, "d_e1m2.mid" -> 12; rejects 4-digit years).
// Returns 0 if no track number can be inferred.
int InferTrackNumberFromFilename(const std::wstring& path);

// Case-insensitive natural numeric string comparison ("level2" < "level10").
int NaturalCompareNoCaseW(const std::wstring& a, const std::wstring& b);

// Quick magic header check (MThd or RIFF....RMID).
bool IsMidiBuffer(const uint8_t* data, size_t size);

// Parse full MIDI file from memory.
bool ParseMidiMemory(const uint8_t* data, size_t size, MidiSong& out_song, std::string* err = nullptr);

// Parse full MIDI file from disk (Unicode path).
bool ParseMidiFile(const std::wstring& path, MidiSong& out_song, std::string* err = nullptr);

// Parse only metadata and duration (skips storing event array after computing duration).
bool ParseMidiFileInfo(const std::wstring& path, MidiSongInfo& out_info, std::string* err = nullptr);

}  // namespace midisynth
