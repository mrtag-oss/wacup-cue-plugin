#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace midisynth {

enum class SoundBankKind : uint8_t {
    Unknown = 0,
    Sf2 = 1,
    Dls = 2,
};

struct LoadedSoundBank {
    SoundBankKind kind = SoundBankKind::Unknown;
    std::string bank_name;
    std::vector<uint8_t> sf2_bytes;  // Valid SoundFont2 image ready for tsf_load_memory()
    uint32_t instrument_count = 0;
    uint32_t sample_count = 0;
};

// Detects SF2 vs DLS magic header.
SoundBankKind DetectSoundBankKind(const uint8_t* data, size_t size);

// Converts an in-memory RIFF DLS Level 1/2 bank (such as Windows gm.dls) into a
// spec-compliant SoundFont2 (RIFF sfbk) image usable directly by TinySoundFont.
bool ConvertDlsToSf2(const uint8_t* data, size_t size, LoadedSoundBank& out_bank, std::string* err = nullptr);

// Loads either a .sf2 or .dls file from disk (Unicode path) into LoadedSoundBank.
bool LoadSoundBankFile(const std::wstring& path, LoadedSoundBank& out_bank, std::string* err = nullptr);

// Returns the default Windows General MIDI DLS path (e.g., C:\Windows\System32\drivers\gm.dls).
std::wstring GetWindowsDefaultDlsPath();

}  // namespace midisynth
