#pragma once

#include "synth_engine.h"

#include <windows.h>
#include <mmsystem.h>

#include <cstdint>
#include <string>

namespace midisynth {

enum class OutputBackend : int {
    SoftwarePcm = 0,  // Built-in TinySoundFont (.sf2 / Windows gm.dls) -> WACUP outMod
    SystemWinMm = 1,  // Windows winmm.dll MIDI Out (GS Wavetable / VirtualMIDISynth / hardware)
};

struct PluginSettings {
    OutputBackend backend = OutputBackend::SoftwarePcm;
    std::wstring soundbank_path;  // Empty = auto-use Windows default gm.dls
    int sample_rate = 44100;      // 44100, 48000, 96000
    int max_polyphony = 256;      // 64..512
    int gain_tenths_db = 0;       // -120..+120 (0 = 0.0 dB)
    bool reverb_enabled = true;
    int reverb_wet_pct = 22;      // 0..60 (%)
    bool loop_playback = false;
    bool auto_add_playlist_to_ml = true;  // Auto-add queued MIDI files in Playlist Editor to Local Library
    UINT winmm_device_id = MIDI_MAPPER;
    std::wstring winmm_device_name;  // Saved for stable matching if port order changes

    SynthConfig ToSynthConfig() const {
        SynthConfig c;
        c.soundbank_path = soundbank_path;
        c.sample_rate = sample_rate;
        c.max_polyphony = max_polyphony;
        c.gain_db = static_cast<float>(gain_tenths_db) * 0.1f;
        c.reverb_enabled = reverb_enabled;
        c.reverb_wet = static_cast<float>(reverb_wet_pct) * 0.01f;
        c.loop_playback = loop_playback;
        return c;
    }
};

// Settings persistence helpers implemented in in_midisynth.cpp
PluginSettings GetPluginSettings();
void SetPluginSettings(const PluginSettings& s);
std::wstring GetSettingsIniPath();

}  // namespace midisynth
