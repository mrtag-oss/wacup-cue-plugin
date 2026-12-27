#pragma once

#include "midi_parser.h"

#include <windows.h>
#include <mmsystem.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace midisynth {

struct MidiOutDeviceInfo {
    UINT id = MIDI_MAPPER;
    std::wstring name;
};

// Enumerates MIDI_MAPPER + all Windows winmm.dll MIDI Out ports.
std::vector<MidiOutDeviceInfo> EnumerateMidiOutDevices();

// Dedicated high-precision Windows winmm.dll MIDI Out player.
class WinMmMidiPlayer {
public:
    WinMmMidiPlayer();
    ~WinMmMidiPlayer();

    WinMmMidiPlayer(const WinMmMidiPlayer&) = delete;
    WinMmMidiPlayer& operator=(const WinMmMidiPlayer&) = delete;

    // Starts playback on device_id (e.g., MIDI_MAPPER or 0..N-1).
    // Posts WM_WA_MPEG_EOF to notify_hwnd when finished (if not looping).
    bool Start(const MidiSong& song, UINT device_id, bool loop, int initial_vol_255,
               HWND notify_hwnd, UINT eof_msg);
    void Stop();

    void SetPaused(bool paused);
    bool IsPaused() const { return paused_.load(); }

    void SeekMs(uint32_t target_ms);
    void SetVolume(int vol_255);
    void SetLoop(bool loop) { loop_.store(loop, std::memory_order_release); }

    uint32_t PositionMs() const;
    uint32_t DurationMs() const { return song_.info.duration_ms; }
    bool IsPlaying() const { return running_.load(); }
    bool IsFinished() const { return finished_.load(); }

private:
    void ThreadMain();
    void SendShortLocked(uint32_t msg);
    void SendSysExLocked(const std::vector<uint8_t>& sx);
    void SendMasterVolumeLocked(int vol_255);
    void DispatchEventLocked(const MidiEvent& ev, bool state_only);
    void SilenceAllChannelsLocked(bool hard_cut);
    void ApplySeekLocked(uint32_t target_ms);

    MidiSong song_;
    UINT device_id_ = MIDI_MAPPER;
    std::atomic<bool> loop_{false};
    HWND notify_hwnd_ = nullptr;
    UINT eof_msg_ = 0;

    HMIDIOUT hmo_ = nullptr;
    std::mutex midi_mutex_;
    std::thread thread_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_req_{false};
    std::atomic<bool> paused_{false};
    std::atomic<bool> finished_{false};
    std::atomic<int> volume_255_{255};
    std::atomic<int32_t> pending_seek_ms_{-1};
    std::atomic<uint32_t> position_ms_{0};

    uint8_t ch_vol_[16] = {};
    size_t cursor_ = 0;
};

}  // namespace midisynth
