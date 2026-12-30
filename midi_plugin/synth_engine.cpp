#include "synth_engine.h"

#include <windows.h>

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstring>
#include <mutex>

#define TSF_NO_STDIO
#define TSF_IMPLEMENTATION
#include "../third_party/tsf/tsf.h"

namespace midisynth {

namespace {

std::mutex g_cache_mutex;
tsf* g_cached_tsf = nullptr;
std::wstring g_cached_path;
uint64_t g_cached_mtime = 0;
uint64_t g_cached_size = 0;
BankStatus g_cached_status;

bool GetFileStamp(const std::wstring& path, uint64_t& mtime, uint64_t& fsize) {
    WIN32_FILE_ATTRIBUTE_DATA fad = {};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad)) {
        return false;
    }
    mtime = (static_cast<uint64_t>(fad.ftLastWriteTime.dwHighDateTime) << 32) |
            fad.ftLastWriteTime.dwLowDateTime;
    fsize = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) |
            fad.nFileSizeLow;
    return true;
}

std::wstring ResolveBankPath(const std::wstring& requested) {
    if (!requested.empty() && GetFileAttributesW(requested.c_str()) != INVALID_FILE_ATTRIBUTES) {
        return requested;
    }
    return GetWindowsDefaultDlsPath();
}

inline float SoftLimit(float x) {
    // Transparent linear region up to +/- 0.90, smooth asymptotic saturation to +/- 1.0
    const float ax = std::fabs(x);
    if (ax <= 0.90f) return x;
    const float excess = (ax - 0.90f) / 0.10f;
    const float shaped = 0.90f + 0.10f * std::tanh(excess);
    return (x < 0.0f) ? -shaped : shaped;
}

}  // namespace

// ---- SoundBankCache ----

SoundBankCache& SoundBankCache::Instance() {
    static SoundBankCache instance;
    return instance;
}

SoundBankCache::~SoundBankCache() {
    Clear();
}

void SoundBankCache::Clear() {
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    if (g_cached_tsf) {
        tsf_close(g_cached_tsf);
        g_cached_tsf = nullptr;
    }
    g_cached_path.clear();
    g_cached_mtime = 0;
    g_cached_size = 0;
    g_cached_status = BankStatus{};
}

tsf* SoundBankCache::AcquireInstance(const std::wstring& requested_path, BankStatus* out_status) {
    std::lock_guard<std::mutex> lock(g_cache_mutex);

    std::wstring resolved = ResolveBankPath(requested_path);
    uint64_t mtime = 0, fsize = 0;
    if (!GetFileStamp(resolved, mtime, fsize)) {
        // Fallback to Windows default DLS if user path vanished
        std::wstring def = GetWindowsDefaultDlsPath();
        if (def != resolved && GetFileStamp(def, mtime, fsize)) {
            resolved = def;
        } else {
            BankStatus st;
            st.loaded = false;
            st.resolved_path = resolved;
            st.error = "SoundFont / DLS file not found";
            if (out_status) *out_status = st;
            return nullptr;
        }
    }

    if (g_cached_tsf && g_cached_path == resolved &&
        g_cached_mtime == mtime && g_cached_size == fsize) {
        if (out_status) *out_status = g_cached_status;
        return tsf_copy(g_cached_tsf);
    }

    // Load fresh bank
    LoadedSoundBank bank;
    std::string err;
    if (!LoadSoundBankFile(resolved, bank, &err)) {
        // If a custom bank failed, try Windows default gm.dls as safety net
        std::wstring def = GetWindowsDefaultDlsPath();
        if (def != resolved && GetFileStamp(def, mtime, fsize) &&
            LoadSoundBankFile(def, bank, &err)) {
            resolved = def;
        } else {
            BankStatus st;
            st.loaded = false;
            st.resolved_path = resolved;
            st.error = err.empty() ? "Failed to parse SoundFont / DLS bank" : err;
            if (out_status) *out_status = st;
            return nullptr;
        }
    }

    tsf* loaded = nullptr;
    if (!bank.sf2_bytes.empty() && bank.sf2_bytes.size() <= static_cast<size_t>(INT_MAX)) {
        loaded = tsf_load_memory(bank.sf2_bytes.data(), static_cast<int>(bank.sf2_bytes.size()));
    }
    if (!loaded) {
        // If tsf_load_memory failed on a custom bank, fall back to Windows default gm.dls
        std::wstring def = GetWindowsDefaultDlsPath();
        uint64_t def_mtime = 0, def_fsize = 0;
        if (def != resolved && GetFileStamp(def, def_mtime, def_fsize)) {
            if (g_cached_tsf && g_cached_path == def &&
                g_cached_mtime == def_mtime && g_cached_size == def_fsize) {
                if (out_status) *out_status = g_cached_status;
                return tsf_copy(g_cached_tsf);
            }
            LoadedSoundBank def_bank;
            std::string def_err;
            if (LoadSoundBankFile(def, def_bank, &def_err) &&
                !def_bank.sf2_bytes.empty() &&
                def_bank.sf2_bytes.size() <= static_cast<size_t>(INT_MAX)) {
                loaded = tsf_load_memory(def_bank.sf2_bytes.data(),
                                         static_cast<int>(def_bank.sf2_bytes.size()));
                if (loaded) {
                    bank = std::move(def_bank);
                    resolved = std::move(def);
                    mtime = def_mtime;
                    fsize = def_fsize;
                }
            }
        }
    }
    if (!loaded) {
        BankStatus st;
        st.loaded = false;
        st.resolved_path = resolved;
        st.error = (bank.sf2_bytes.size() > static_cast<size_t>(INT_MAX))
                       ? "SoundFont2 image exceeds maximum supported size"
                       : "TinySoundFont failed to load SoundFont2 image";
        if (out_status) *out_status = st;
        return nullptr;
    }

    if (g_cached_tsf) {
        tsf_close(g_cached_tsf);
    }
    g_cached_tsf = loaded;
    g_cached_path = resolved;
    g_cached_mtime = mtime;
    g_cached_size = fsize;

    g_cached_status = BankStatus{};
    g_cached_status.loaded = true;
    g_cached_status.kind = bank.kind;
    g_cached_status.resolved_path = resolved;
    g_cached_status.bank_name = bank.bank_name;
    g_cached_status.preset_count = tsf_get_presetcount(loaded);

    if (out_status) *out_status = g_cached_status;
    return tsf_copy(g_cached_tsf);
}

void SoundBankCache::ReleaseInstance(tsf* instance) {
    if (!instance) return;
    std::lock_guard<std::mutex> lock(g_cache_mutex);
    tsf_close(instance);
}

BankStatus SoundBankCache::ProbeBank(const std::wstring& requested_path) {
    BankStatus st;
    const bool is_custom = !requested_path.empty();
    std::wstring target = is_custom ? requested_path : GetWindowsDefaultDlsPath();
    st.resolved_path = target;

    uint64_t mtime = 0, fsize = 0;
    if (!GetFileStamp(target, mtime, fsize)) {
        st.loaded = false;
        st.error = is_custom ? "File not found (will fall back to Windows gm.dls)"
                             : "Windows default gm.dls not found";
        return st;
    }

    // Fast path: already loaded in cache with identical path & file stamp
    {
        std::lock_guard<std::mutex> lock(g_cache_mutex);
        if (g_cached_tsf && g_cached_path == target &&
            g_cached_mtime == mtime && g_cached_size == fsize) {
            return g_cached_status;
        }
    }

    // Strict validation without fallback and without evicting the active cached bank
    LoadedSoundBank bank;
    std::string err;
    if (!LoadSoundBankFile(target, bank, &err)) {
        st.loaded = false;
        std::string base = err.empty() ? "Failed to parse SoundFont / DLS bank" : err;
        st.error = is_custom ? (base + " (will fall back to Windows gm.dls)") : base;
        return st;
    }

    tsf* tmp = (!bank.sf2_bytes.empty() && bank.sf2_bytes.size() <= static_cast<size_t>(INT_MAX))
                   ? tsf_load_memory(bank.sf2_bytes.data(), static_cast<int>(bank.sf2_bytes.size()))
                   : nullptr;
    if (!tmp) {
        st.loaded = false;
        st.error = is_custom ? "Invalid SoundFont2 data (will fall back to Windows gm.dls)"
                             : "TinySoundFont failed to load default bank";
        return st;
    }

    st.loaded = true;
    st.kind = bank.kind;
    st.resolved_path = target;
    st.bank_name = bank.bank_name;
    st.preset_count = tsf_get_presetcount(tmp);
    tsf_close(tmp);
    return st;
}

// ---- StereoReverb ----

void StereoReverb::Comb::Init(size_t len, float fb, float damp) {
    buf.assign(std::max<size_t>(len, 16), 0.0f);
    idx = 0;
    filter_store = 0.0f;
    feedback = fb;
    damp1 = damp;
    damp2 = 1.0f - damp;
}

void StereoReverb::Comb::Clear() {
    std::fill(buf.begin(), buf.end(), 0.0f);
    idx = 0;
    filter_store = 0.0f;
}

inline float StereoReverb::Comb::Tick(float in) {
    float out = buf[idx];
    filter_store = (out * damp2) + (filter_store * damp1);
    if (std::fabs(filter_store) < 1e-20f) filter_store = 0.0f;
    float next = in + (filter_store * feedback);
    if (std::fabs(next) < 1e-20f) next = 0.0f;
    buf[idx] = next;
    if (++idx >= buf.size()) idx = 0;
    return out;
}

void StereoReverb::Allpass::Init(size_t len) {
    buf.assign(std::max<size_t>(len, 16), 0.0f);
    idx = 0;
    feedback = 0.5f;
}

void StereoReverb::Allpass::Clear() {
    std::fill(buf.begin(), buf.end(), 0.0f);
    idx = 0;
}

inline float StereoReverb::Allpass::Tick(float in) {
    float bufout = buf[idx];
    float out = -in + bufout;
    float next = in + (bufout * feedback);
    if (std::fabs(next) < 1e-20f) next = 0.0f;
    buf[idx] = next;
    if (++idx >= buf.size()) idx = 0;
    return out;
}

void StereoReverb::Configure(int sample_rate) {
    if (sample_rate < 8000) sample_rate = 44100;
    if (sample_rate_ == sample_rate) return;
    sample_rate_ = sample_rate;
    const double scale = static_cast<double>(sample_rate) / 44100.0;
    // Freeverb-inspired prime delay lengths, stereo spread +23 samples on R
    static const int kCombLens[4] = {1116, 1188, 1277, 1356};
    static const int kApLens[2] = {556, 441};
    for (int i = 0; i < 4; ++i) {
        comb_l_[i].Init(static_cast<size_t>(std::llround(kCombLens[i] * scale)), 0.78f, 0.30f);
        comb_r_[i].Init(static_cast<size_t>(std::llround((kCombLens[i] + 23) * scale)), 0.78f, 0.30f);
    }
    for (int i = 0; i < 2; ++i) {
        ap_l_[i].Init(static_cast<size_t>(std::llround(kApLens[i] * scale)));
        ap_r_[i].Init(static_cast<size_t>(std::llround((kApLens[i] + 23) * scale)));
    }
}

void StereoReverb::Reset() {
    for (int i = 0; i < 4; ++i) {
        comb_l_[i].Clear();
        comb_r_[i].Clear();
    }
    for (int i = 0; i < 2; ++i) {
        ap_l_[i].Clear();
        ap_r_[i].Clear();
    }
}

void StereoReverb::Process(float* interleaved_stereo, int frames, float wet_mix) {
    if (wet_mix <= 0.001f || frames <= 0) return;
    if (wet_mix > 0.65f) wet_mix = 0.65f;
    const float wet = wet_mix * 0.45f;
    const float dry = 1.0f - wet_mix * 0.20f;

    for (int i = 0; i < frames; ++i) {
        const float in_l = interleaved_stereo[i * 2];
        const float in_r = interleaved_stereo[i * 2 + 1];
        const float mono_in = (in_l + in_r) * 0.125f;

        float acc_l = 0.0f;
        float acc_r = 0.0f;
        for (int c = 0; c < 4; ++c) {
            acc_l += comb_l_[c].Tick(mono_in);
            acc_r += comb_r_[c].Tick(mono_in);
        }
        acc_l = ap_l_[1].Tick(ap_l_[0].Tick(acc_l));
        acc_r = ap_r_[1].Tick(ap_r_[0].Tick(acc_r));

        interleaved_stereo[i * 2] = in_l * dry + acc_l * wet;
        interleaved_stereo[i * 2 + 1] = in_r * dry + acc_r * wet;
    }
}

// ---- MidiSoftwareSynth ----

MidiSoftwareSynth::MidiSoftwareSynth() = default;

MidiSoftwareSynth::~MidiSoftwareSynth() {
    Close();
}

bool MidiSoftwareSynth::Open(const MidiSong& song, const SynthConfig& cfg, BankStatus* out_status) {
    Close();
    song_ = song;
    cfg_ = cfg;
    if (cfg_.sample_rate != 44100 && cfg_.sample_rate != 48000 && cfg_.sample_rate != 96000) {
        cfg_.sample_rate = 44100;
    }
    if (cfg_.max_polyphony < 32) cfg_.max_polyphony = 32;
    if (cfg_.max_polyphony > 512) cfg_.max_polyphony = 512;
    if (cfg_.gain_db < -18.0f) cfg_.gain_db = -18.0f;
    if (cfg_.gain_db > 18.0f) cfg_.gain_db = 18.0f;

    tsf_ = SoundBankCache::Instance().AcquireInstance(cfg_.soundbank_path, &status_);
    if (out_status) *out_status = status_;
    if (!tsf_) return false;

    tsf_set_max_voices(tsf_, cfg_.max_polyphony);
    reverb_.Configure(cfg_.sample_rate);
    reverb_.Reset();

    song_end_sec_ = static_cast<double>(song_.info.duration_ms) / 1000.0;
    if (!song_.events.empty() && song_.events.back().time_sec > song_end_sec_) {
        song_end_sec_ = song_.events.back().time_sec;
    }

    master_sysex_vol_ = 1.0f;
    RecomputeEffectiveGain();
    ResetChannels();

    event_cursor_ = 0;
    current_sec_ = 0.0;
    tail_elapsed_sec_ = 0.0;
    finished_ = false;
    return true;
}

void MidiSoftwareSynth::Close() {
    if (tsf_) {
        SoundBankCache::Instance().ReleaseInstance(tsf_);
        tsf_ = nullptr;
    }
    song_ = MidiSong{};
    event_cursor_ = 0;
    current_sec_ = 0.0;
    tail_elapsed_sec_ = 0.0;
    finished_ = false;
}

uint32_t MidiSoftwareSynth::PositionMs() const {
    double ms = current_sec_ * 1000.0;
    if (ms < 0.0) ms = 0.0;
    if (song_.info.duration_ms > 0 && ms > static_cast<double>(song_.info.duration_ms)) {
        ms = static_cast<double>(song_.info.duration_ms);
    }
    return static_cast<uint32_t>(std::llround(ms));
}

void MidiSoftwareSynth::SetLiveParams(int max_polyphony, float gain_db, bool reverb_enabled,
                                      float reverb_wet, bool loop_playback) {
    if (max_polyphony < 32) max_polyphony = 32;
    if (max_polyphony > 512) max_polyphony = 512;
    if (gain_db < -18.0f) gain_db = -18.0f;
    if (gain_db > 18.0f) gain_db = 18.0f;
    if (reverb_wet < 0.0f) reverb_wet = 0.0f;
    if (reverb_wet > 0.65f) reverb_wet = 0.65f;

    if (tsf_ && max_polyphony != cfg_.max_polyphony) {
        cfg_.max_polyphony = max_polyphony;
        tsf_set_max_voices(tsf_, cfg_.max_polyphony);
    } else {
        cfg_.max_polyphony = max_polyphony;
    }

    if (std::fabs(gain_db - cfg_.gain_db) > 0.001f) {
        cfg_.gain_db = gain_db;
        RecomputeEffectiveGain();
    }

    if (reverb_enabled != cfg_.reverb_enabled) {
        reverb_.Reset();
    }
    cfg_.reverb_enabled = reverb_enabled;
    cfg_.reverb_wet = reverb_wet;
    cfg_.loop_playback = loop_playback;
}

void MidiSoftwareSynth::RecomputeEffectiveGain() {
    if (!tsf_) return;
    float sysex_db = (master_sysex_vol_ > 0.0001f) ? (20.0f * std::log10(master_sysex_vol_)) : -80.0f;
    // Slight headroom offset (-3 dB) prevents clipping on dense polyphonic MIDI scores
    tsf_set_output(tsf_, TSF_STEREO_INTERLEAVED, cfg_.sample_rate, cfg_.gain_db + sysex_db - 3.0f);
}

void MidiSoftwareSynth::ResetChannels() {
    if (!tsf_) return;
    tsf_reset(tsf_);
    for (int ch = 0; ch < 16; ++ch) {
        bank_msb_[ch] = 0;
        bank_lsb_[ch] = 0;
        program_[ch] = 0;
        is_drum_[ch] = (ch == 9);
        ch_reverb_[ch] = 40.0f / 127.0f;
        tsf_channel_set_pitchwheel(tsf_, ch, 8192);
        tsf_channel_set_pitchrange(tsf_, ch, 2.0f);
        tsf_channel_set_pan(tsf_, ch, 0.5f);
        tsf_channel_set_volume(tsf_, ch, 100.0f / 127.0f);
        tsf_channel_set_sustain(tsf_, ch, 0);
        if (ch == 9) {
            SelectChannelPreset(ch, 0);
        } else {
            SelectChannelPreset(ch, 0);
        }
    }
}

void MidiSoftwareSynth::SelectChannelPreset(int ch, int program) {
    if (!tsf_ || ch < 0 || ch >= 16) return;
    program = std::max(0, std::min(127, program));
    program_[ch] = static_cast<uint8_t>(program);

    bool drum = is_drum_[ch] || bank_msb_[ch] == 127 || bank_msb_[ch] == 120;
    if (drum) {
        if (tsf_get_presetindex(tsf_, 128, program) >= 0) {
            tsf_channel_set_bank_preset(tsf_, ch, 128, program);
        } else if (tsf_get_presetindex(tsf_, 128, 0) >= 0) {
            tsf_channel_set_bank_preset(tsf_, ch, 128, 0);
        } else {
            tsf_channel_set_presetnumber(tsf_, ch, program, 1);
        }
        return;
    }

    int bank = bank_msb_[ch];
    if (tsf_get_presetindex(tsf_, bank, program) >= 0) {
        tsf_channel_set_bank_preset(tsf_, ch, bank, program);
    } else if (bank != 0 && tsf_get_presetindex(tsf_, 0, program) >= 0) {
        tsf_channel_set_bank_preset(tsf_, ch, 0, program);
    } else {
        tsf_channel_set_presetnumber(tsf_, ch, program, 0);
    }
}

void MidiSoftwareSynth::HandleSysEx(const std::vector<uint8_t>& sx) {
    if (sx.size() < 6 || sx[0] != 0xF0) return;

    // GM1 / GM2 Reset: F0 7E 7F 09 01 F7 or 03 F7
    if (sx[1] == 0x7E && sx[2] == 0x7F && sx[3] == 0x09 && (sx[4] == 0x01 || sx[4] == 0x03)) {
        master_sysex_vol_ = 1.0f;
        RecomputeEffectiveGain();
        ResetChannels();
        return;
    }
    // Roland GS Reset: F0 41 10 42 12 40 00 7F 00 41 F7
    if (sx.size() >= 10 && sx[1] == 0x41 && sx[3] == 0x42 && sx[4] == 0x12 &&
        sx[5] == 0x40 && sx[6] == 0x00 && sx[7] == 0x7F && sx[8] == 0x00) {
        master_sysex_vol_ = 1.0f;
        RecomputeEffectiveGain();
        ResetChannels();
        return;
    }
    // Roland GS Use For Rhythm Part: F0 41 dev 42 12 40 1x 15 mode csum F7
    if (sx.size() >= 10 && sx[1] == 0x41 && sx[3] == 0x42 && sx[4] == 0x12 &&
        sx[5] == 0x40 && (sx[6] & 0xF0) == 0x10 && sx[7] == 0x15) {
        int part = sx[6] & 0x0F;
        // GS part numbering: 0=ch10(9), 1..9=ch1..9(0..8), 10..15=ch11..16(10..15)
        int ch = (part == 0) ? 9 : ((part <= 9) ? (part - 1) : part);
        is_drum_[ch] = (sx[8] != 0);
        SelectChannelPreset(ch, program_[ch]);
        return;
    }
    // Yamaha XG System On: F0 43 10 4C 00 00 7E 00 F7
    if (sx.size() >= 9 && sx[1] == 0x43 && sx[3] == 0x4C &&
        sx[4] == 0x00 && sx[5] == 0x00 && sx[6] == 0x7E) {
        master_sysex_vol_ = 1.0f;
        RecomputeEffectiveGain();
        ResetChannels();
        return;
    }
    // Universal Real Time Master Volume: F0 7F 7F 04 01 lsb msb F7
    if (sx.size() >= 8 && sx[1] == 0x7F && sx[3] == 0x04 && sx[4] == 0x01) {
        int val14 = (static_cast<int>(sx[6] & 0x7F) << 7) | (sx[5] & 0x7F);
        master_sysex_vol_ = static_cast<float>(val14) / 16383.0f;
        RecomputeEffectiveGain();
        return;
    }
}

void MidiSoftwareSynth::ApplyEvent(const MidiEvent& ev, bool state_only) {
    if (!tsf_) return;
    if (ev.status == 0xF0) {
        HandleSysEx(ev.sysex);
        return;
    }
    uint8_t hi = ev.status & 0xF0u;
    int ch = ev.status & 0x0Fu;

    switch (hi) {
        case 0x80:
            if (!state_only) tsf_channel_note_off(tsf_, ch, ev.data1);
            break;
        case 0x90:
            if (!state_only) {
                if (ev.data2 == 0) {
                    tsf_channel_note_off(tsf_, ch, ev.data1);
                } else {
                    tsf_channel_note_on(tsf_, ch, ev.data1, static_cast<float>(ev.data2) / 127.0f);
                }
            }
            break;
        case 0xB0: {
            int cc = ev.data1;
            int val = ev.data2;
            if (cc == 0) {
                bank_msb_[ch] = static_cast<uint8_t>(val);
                // Keep tsf bank synchronized on Program Change via SelectChannelPreset
            } else if (cc == 32) {
                bank_lsb_[ch] = static_cast<uint8_t>(val);
            } else if (cc == 91) {
                ch_reverb_[ch] = static_cast<float>(val) / 127.0f;
            } else if (cc == 120 || cc == 123) {
                if (!state_only) tsf_channel_midi_control(tsf_, ch, cc, val);
            } else if (cc == 121) {
                ch_reverb_[ch] = 40.0f / 127.0f;
                tsf_channel_midi_control(tsf_, ch, cc, val);
            } else {
                tsf_channel_midi_control(tsf_, ch, cc, val);
            }
            break;
        }
        case 0xC0:
            SelectChannelPreset(ch, ev.data1);
            break;
        case 0xE0: {
            int pw = (static_cast<int>(ev.data2) << 7) | ev.data1;
            tsf_channel_set_pitchwheel(tsf_, ch, pw);
            break;
        }
        default:
            break;
    }
}

void MidiSoftwareSynth::SeekMs(uint32_t target_ms) {
    if (!tsf_) return;
    double target_sec = static_cast<double>(target_ms) / 1000.0;
    if (target_sec < 0.0) target_sec = 0.0;
    if (song_end_sec_ > 0.0 && target_sec > song_end_sec_) target_sec = song_end_sec_;

    master_sysex_vol_ = 1.0f;
    RecomputeEffectiveGain();
    ResetChannels();
    reverb_.Reset();

    // Replay all state-affecting non-note events up to target_sec
    size_t i = 0;
    const size_t n = song_.events.size();
    while (i < n && song_.events[i].time_sec < target_sec) {
        ApplyEvent(song_.events[i], /*state_only=*/true);
        ++i;
    }

    event_cursor_ = i;
    current_sec_ = target_sec;
    tail_elapsed_sec_ = 0.0;
    finished_ = false;
}

int MidiSoftwareSynth::RenderFloat(float* out_stereo, int max_frames) {
    if (!tsf_ || !out_stereo || max_frames <= 0 || finished_) return 0;

    const int sr = cfg_.sample_rate;
    const double inv_sr = 1.0 / static_cast<double>(sr);
    constexpr int kSubBlock = 64;
    constexpr double kMaxTailSec = 2.0;

    int rendered = 0;
    while (rendered < max_frames) {
        int todo = std::min(kSubBlock, max_frames - rendered);

        // Dispatch all events due at or before current_sec_
        while (event_cursor_ < song_.events.size() &&
               song_.events[event_cursor_].time_sec <= current_sec_) {
            ApplyEvent(song_.events[event_cursor_], /*state_only=*/false);
            ++event_cursor_;
        }

        // If the next event falls strictly inside this sub-block, split tightly to it
        if (event_cursor_ < song_.events.size()) {
            double dt = song_.events[event_cursor_].time_sec - current_sec_;
            int frames_to_ev = static_cast<int>(dt * static_cast<double>(sr));
            if (frames_to_ev > 0 && frames_to_ev < todo) {
                todo = frames_to_ev;
            }
        }

        float* dst = out_stereo + static_cast<size_t>(rendered) * 2;
        tsf_render_float(tsf_, dst, todo, 0);

        if (cfg_.reverb_enabled && cfg_.reverb_wet > 0.001f) {
            reverb_.Process(dst, todo, cfg_.reverb_wet);
        }

        for (int i = 0; i < todo * 2; ++i) {
            dst[i] = SoftLimit(dst[i]);
        }

        rendered += todo;
        double slice_sec = static_cast<double>(todo) * inv_sr;
        current_sec_ += slice_sec;

        // End-of-song / tail-decay handling
        if (event_cursor_ >= song_.events.size() && current_sec_ >= song_end_sec_) {
            if (cfg_.loop_playback && song_end_sec_ > 0.05) {
                SeekMs(0);
            } else {
                tail_elapsed_sec_ += slice_sec;
                int active = tsf_active_voice_count(tsf_);
                if ((active == 0 && tail_elapsed_sec_ >= 0.25) || tail_elapsed_sec_ >= kMaxTailSec) {
                    finished_ = true;
                    break;
                }
            }
        }
    }

    return rendered;
}

int MidiSoftwareSynth::RenderInt16(int16_t* out_stereo, int max_frames) {
    if (!out_stereo || max_frames <= 0) return 0;
    scratch_float_.resize(static_cast<size_t>(max_frames) * 2);
    int frames = RenderFloat(scratch_float_.data(), max_frames);
    for (int i = 0; i < frames * 2; ++i) {
        float s = scratch_float_[static_cast<size_t>(i)] * 32767.0f;
        if (s > 32767.0f) s = 32767.0f;
        if (s < -32768.0f) s = -32768.0f;
        out_stereo[i] = static_cast<int16_t>(s);
    }
    return frames;
}

}  // namespace midisynth
