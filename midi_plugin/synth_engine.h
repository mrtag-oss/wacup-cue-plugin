#pragma once

#include "dls_loader.h"
#include "midi_parser.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

struct tsf;

namespace midisynth {

struct SynthConfig {
    std::wstring soundbank_path;  // Empty = auto-use Windows default gm.dls
    int sample_rate = 44100;      // 44100, 48000, or 96000
    int max_polyphony = 256;      // 64..512
    float gain_db = 0.0f;         // -12.0 .. +12.0 dB
    bool reverb_enabled = true;
    float reverb_wet = 0.22f;     // 0.0 .. 0.6
    bool loop_playback = false;
};

struct BankStatus {
    bool loaded = false;
    SoundBankKind kind = SoundBankKind::Unknown;
    std::wstring resolved_path;
    std::string bank_name;
    int preset_count = 0;
    std::string error;
};

// Thread-safe shared cache of the master TinySoundFont bank (uses tsf_copy under mutex).
class SoundBankCache {
public:
    static SoundBankCache& Instance();

    // Acquires a lightweight tsf_copy() instance for rendering (must be released via ReleaseInstance).
    tsf* AcquireInstance(const std::wstring& requested_path, BankStatus* out_status = nullptr);
    void ReleaseInstance(tsf* instance);

    // Preloads / validates a bank and returns its status without leaking an instance.
    BankStatus ProbeBank(const std::wstring& requested_path);

    // Clears cached master bank (call at DLL shutdown).
    void Clear();

private:
    SoundBankCache() = default;
    ~SoundBankCache();
};

// Lightweight stereo Schroeder reverb with denormal protection.
class StereoReverb {
public:
    void Configure(int sample_rate);
    void Reset();
    void Process(float* interleaved_stereo, int frames, float wet_mix);

private:
    struct Comb {
        std::vector<float> buf;
        size_t idx = 0;
        float filter_store = 0.0f;
        float feedback = 0.80f;
        float damp1 = 0.25f;
        float damp2 = 0.75f;
        void Init(size_t len, float fb, float damp);
        void Clear();
        float Tick(float in);
    };
    struct Allpass {
        std::vector<float> buf;
        size_t idx = 0;
        float feedback = 0.5f;
        void Init(size_t len);
        void Clear();
        float Tick(float in);
    };

    int sample_rate_ = 0;
    Comb comb_l_[4];
    Comb comb_r_[4];
    Allpass ap_l_[2];
    Allpass ap_r_[2];
};

// Complete software MIDI PCM synthesizer bound to one MidiSong.
class MidiSoftwareSynth {
public:
    MidiSoftwareSynth();
    ~MidiSoftwareSynth();

    MidiSoftwareSynth(const MidiSoftwareSynth&) = delete;
    MidiSoftwareSynth& operator=(const MidiSoftwareSynth&) = delete;

    bool Open(const MidiSong& song, const SynthConfig& cfg, BankStatus* out_status = nullptr);
    void Close();

    bool IsOpen() const { return tsf_ != nullptr; }
    int SampleRate() const { return cfg_.sample_rate; }
    uint32_t DurationMs() const { return song_.info.duration_ms; }
    double PositionSec() const { return current_sec_; }
    uint32_t PositionMs() const;
    bool IsFinished() const { return finished_; }
    const BankStatus& Status() const { return status_; }

    // State-accurate seek (replays non-note state events from t=0 up to target_ms).
    void SeekMs(uint32_t target_ms);

    // Live parameter updates (call only from the owning render thread).
    void SetLiveParams(int max_polyphony, float gain_db, bool reverb_enabled, float reverb_wet,
                       bool loop_playback);

    // Renders interleaved stereo float samples [-1.0, +1.0]. Returns frames rendered (0 at EOF).
    int RenderFloat(float* out_stereo, int max_frames);

    // Renders interleaved stereo 16-bit signed PCM samples. Returns frames rendered (0 at EOF).
    int RenderInt16(int16_t* out_stereo, int max_frames);

private:
    void ResetChannels();
    void ApplyEvent(const MidiEvent& ev, bool state_only);
    void SelectChannelPreset(int ch, int program);
    void HandleSysEx(const std::vector<uint8_t>& sx);
    void RecomputeEffectiveGain();

    MidiSong song_;
    SynthConfig cfg_;
    BankStatus status_;
    tsf* tsf_ = nullptr;
    StereoReverb reverb_;

    size_t event_cursor_ = 0;
    double current_sec_ = 0.0;
    double song_end_sec_ = 0.0;
    double tail_elapsed_sec_ = 0.0;
    bool finished_ = false;

    uint8_t bank_msb_[16] = {};
    uint8_t bank_lsb_[16] = {};
    uint8_t program_[16] = {};
    bool is_drum_[16] = {};
    float ch_reverb_[16] = {};
    float master_sysex_vol_ = 1.0f;
    std::vector<float> scratch_float_;
};

}  // namespace midisynth
