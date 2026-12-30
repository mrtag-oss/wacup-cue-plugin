#include "winmm_midi.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>

namespace midisynth {

std::vector<MidiOutDeviceInfo> EnumerateMidiOutDevices() {
    std::vector<MidiOutDeviceInfo> list;
    list.push_back({MIDI_MAPPER, L"Microsoft MIDI Mapper (Default)"});

    UINT count = midiOutGetNumDevs();
    for (UINT i = 0; i < count; ++i) {
        MIDIOUTCAPSW caps = {};
        if (midiOutGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            list.push_back({i, caps.szPname});
        }
    }
    return list;
}

WinMmMidiPlayer::WinMmMidiPlayer() = default;

WinMmMidiPlayer::~WinMmMidiPlayer() {
    Stop();
}

void WinMmMidiPlayer::SendShortLocked(uint32_t msg) {
    if (hmo_) {
        midiOutShortMsg(hmo_, msg);
    }
}

void WinMmMidiPlayer::SendSysExLocked(const std::vector<uint8_t>& sx) {
    if (!hmo_ || sx.empty() || sx.size() > 0x7FFFFFFFu) return;
    struct SysExPacket {
        MIDIHDR hdr = {};
        std::vector<uint8_t> buf;
    };
    auto pkt = std::make_unique<SysExPacket>();
    pkt->buf = sx;
    pkt->hdr.lpData = reinterpret_cast<LPSTR>(pkt->buf.data());
    pkt->hdr.dwBufferLength = static_cast<DWORD>(pkt->buf.size());
    if (midiOutPrepareHeader(hmo_, &pkt->hdr, sizeof(MIDIHDR)) != MMSYSERR_NOERROR) {
        return;
    }

    MMRESULT send_res = midiOutLongMsg(hmo_, &pkt->hdr, sizeof(MIDIHDR));
    if (send_res == MMSYSERR_NOERROR) {
        // Wait in bounded slices for driver completion (scale with payload size, min 500ms, max 5000ms).
        const int wait_ms = std::min(5000, std::max(500, static_cast<int>(pkt->buf.size()) / 2 + 200));
        for (int elapsed = 0; elapsed < wait_ms; ++elapsed) {
            if ((static_cast<const volatile DWORD&>(pkt->hdr.dwFlags) & MHDR_DONE) != 0) {
                break;
            }
            if (stop_req_.load(std::memory_order_acquire)) {
                break;
            }
            Sleep(1);
        }
    }

    MMRESULT unprep = midiOutUnprepareHeader(hmo_, &pkt->hdr, sizeof(MIDIHDR));
    if (unprep == MIDIERR_STILLPLAYING) {
        // Driver still references hdr/buf: cancel pending buffers and retry for a bounded window (~1.5s).
        midiOutReset(hmo_);
        for (int retry = 0; retry < 300 && unprep == MIDIERR_STILLPLAYING; ++retry) {
            Sleep(retry < 20 ? 1 : 5);
            if (retry == 100 || retry == 200) {
                midiOutReset(hmo_);
            }
            unprep = midiOutUnprepareHeader(hmo_, &pkt->hdr, sizeof(MIDIHDR));
        }
        if (unprep == MIDIERR_STILLPLAYING) {
            // Hung/unplugged driver never released the buffer: intentionally leak heap packet
            // rather than causing use-after-free or freezing playback teardown forever.
            pkt.release();
        }
    }
}

void WinMmMidiPlayer::SendMasterVolumeLocked(int vol_255) {
    if (!hmo_) return;
    vol_255 = std::max(0, std::min(255, vol_255));
    // 1. Standard device volume (if supported by driver)
    uint32_t v16 = static_cast<uint32_t>((vol_255 * 65535) / 255);
    midiOutSetVolume(hmo_, v16 | (v16 << 16));

    // 2. Universal Real-Time Master Volume SysEx (supported by Microsoft GS Wavetable & VirtualMIDISynth)
    int val14 = (vol_255 * 16383) / 255;
    std::vector<uint8_t> sx = {
        0xF0, 0x7F, 0x7F, 0x04, 0x01,
        static_cast<uint8_t>(val14 & 0x7F),
        static_cast<uint8_t>((val14 >> 7) & 0x7F),
        0xF7
    };
    SendSysExLocked(sx);

    // 3. Also rescale active CC 7 channel volumes so devices ignoring Master Volume SysEx still respond
    for (int ch = 0; ch < 16; ++ch) {
        int scaled = (static_cast<int>(ch_vol_[ch]) * vol_255) / 255;
        uint32_t msg = static_cast<uint32_t>(0xB0 | ch) | (7u << 8) | (static_cast<uint32_t>(scaled & 0x7F) << 16);
        SendShortLocked(msg);
    }
}

void WinMmMidiPlayer::SilenceAllChannelsLocked(bool hard_cut) {
    if (!hmo_) return;
    for (int ch = 0; ch < 16; ++ch) {
        // Sustain Off (CC 64 = 0)
        SendShortLocked(static_cast<uint32_t>(0xB0 | ch) | (64u << 8));
        // All Notes Off (CC 123 = 0)
        SendShortLocked(static_cast<uint32_t>(0xB0 | ch) | (123u << 8));
        if (hard_cut) {
            // All Sound Off (CC 120 = 0)
            SendShortLocked(static_cast<uint32_t>(0xB0 | ch) | (120u << 8));
        }
    }
}

void WinMmMidiPlayer::DispatchEventLocked(const MidiEvent& ev, bool state_only) {
    if (!hmo_) return;
    if (ev.status == 0xF0) {
        SendSysExLocked(ev.sysex);
        return;
    }

    uint8_t hi = ev.status & 0xF0u;
    uint8_t ch = ev.status & 0x0Fu;

    if (state_only && (hi == 0x80u || hi == 0x90u)) {
        return;
    }

    uint8_t d1 = ev.data1;
    uint8_t d2 = ev.data2;

    if (hi == 0xB0u && d1 == 7) {
        ch_vol_[ch] = d2;
        int vol = volume_255_.load();
        d2 = static_cast<uint8_t>((static_cast<int>(d2) * vol) / 255);
    } else if (hi == 0xB0u && d1 == 121) {
        ch_vol_[ch] = 100;
    }

    uint32_t msg = static_cast<uint32_t>(ev.status) |
                   (static_cast<uint32_t>(d1) << 8) |
                   (static_cast<uint32_t>(d2) << 16);
    SendShortLocked(msg);
}

void WinMmMidiPlayer::ApplySeekLocked(uint32_t target_ms) {
    double target_sec = static_cast<double>(target_ms) / 1000.0;
    SilenceAllChannelsLocked(true);

    for (int ch = 0; ch < 16; ++ch) {
        ch_vol_[ch] = 100;
        // Reset All Controllers (CC 121 = 0) + default center pitch bend
        SendShortLocked(static_cast<uint32_t>(0xB0 | ch) | (121u << 8));
        SendShortLocked(static_cast<uint32_t>(0xE0 | ch) | (0x40u << 16));
    }
    SendMasterVolumeLocked(volume_255_.load());

    size_t i = 0;
    const size_t n = song_.events.size();
    while (i < n && song_.events[i].time_sec < target_sec) {
        DispatchEventLocked(song_.events[i], /*state_only=*/true);
        ++i;
    }
    cursor_ = i;
    position_ms_.store(target_ms);
}

bool WinMmMidiPlayer::Start(const MidiSong& song, UINT device_id, bool loop, int initial_vol_255,
                            HWND notify_hwnd, UINT eof_msg) {
    Stop();

    UINT open_id = device_id;
    if (open_id != MIDI_MAPPER && open_id >= midiOutGetNumDevs()) {
        open_id = MIDI_MAPPER;
    }

    HMIDIOUT hmo = nullptr;
    MMRESULT mm = midiOutOpen(&hmo, open_id, 0, 0, CALLBACK_NULL);
    if (mm != MMSYSERR_NOERROR && open_id != MIDI_MAPPER) {
        open_id = MIDI_MAPPER;
        mm = midiOutOpen(&hmo, open_id, 0, 0, CALLBACK_NULL);
    }
    if (mm != MMSYSERR_NOERROR || !hmo) {
        return false;
    }

    song_ = song;
    device_id_ = open_id;
    loop_.store(loop, std::memory_order_release);
    notify_hwnd_ = notify_hwnd;
    eof_msg_ = eof_msg;
    hmo_ = hmo;

    stop_req_.store(false);
    paused_.store(false);
    finished_.store(false);
    volume_255_.store(std::max(0, std::min(255, initial_vol_255)));
    pending_seek_ms_.store(-1);
    position_ms_.store(0);
    cursor_ = 0;
    for (int ch = 0; ch < 16; ++ch) ch_vol_[ch] = 100;

    {
        std::lock_guard<std::mutex> lock(midi_mutex_);
        // Send GM System On to ensure clean synth state
        SendSysExLocked({0xF0, 0x7E, 0x7F, 0x09, 0x01, 0xF7});
        SendMasterVolumeLocked(volume_255_.load());
    }

    running_.store(true);
    thread_ = std::thread(&WinMmMidiPlayer::ThreadMain, this);
    return true;
}

void WinMmMidiPlayer::Stop() {
    stop_req_.store(true);
    if (thread_.joinable()) {
        thread_.join();
    }
    std::lock_guard<std::mutex> lock(midi_mutex_);
    if (hmo_) {
        SilenceAllChannelsLocked(true);
        midiOutReset(hmo_);
        midiOutClose(hmo_);
        hmo_ = nullptr;
    }
    running_.store(false);
}

void WinMmMidiPlayer::SetPaused(bool paused) {
    bool prev = paused_.exchange(paused);
    if (paused && !prev) {
        std::lock_guard<std::mutex> lock(midi_mutex_);
        SilenceAllChannelsLocked(false);
    }
}

void WinMmMidiPlayer::SeekMs(uint32_t target_ms) {
    if (song_.info.duration_ms > 0 && target_ms > song_.info.duration_ms) {
        target_ms = song_.info.duration_ms;
    }
    pending_seek_ms_.store(static_cast<int32_t>(target_ms));
}

void WinMmMidiPlayer::SetVolume(int vol_255) {
    vol_255 = std::max(0, std::min(255, vol_255));
    volume_255_.store(vol_255);
    std::lock_guard<std::mutex> lock(midi_mutex_);
    SendMasterVolumeLocked(vol_255);
}

uint32_t WinMmMidiPlayer::PositionMs() const {
    return position_ms_.load();
}

void WinMmMidiPlayer::ThreadMain() {
    timeBeginPeriod(1);

    LARGE_INTEGER freq = {};
    QueryPerformanceFrequency(&freq);
    const double inv_freq = (freq.QuadPart > 0) ? (1.0 / static_cast<double>(freq.QuadPart)) : 0.0;

    LARGE_INTEGER prev_qpc = {};
    QueryPerformanceCounter(&prev_qpc);

    double cur_sec = 0.0;
    double end_sec = static_cast<double>(song_.info.duration_ms) / 1000.0;
    if (!song_.events.empty() && song_.events.back().time_sec > end_sec) {
        end_sec = song_.events.back().time_sec;
    }

    while (!stop_req_.load()) {
        int32_t seek_req = pending_seek_ms_.exchange(-1);
        if (seek_req >= 0) {
            std::lock_guard<std::mutex> lock(midi_mutex_);
            ApplySeekLocked(static_cast<uint32_t>(seek_req));
            cur_sec = static_cast<double>(seek_req) / 1000.0;
            QueryPerformanceCounter(&prev_qpc);
        }

        if (paused_.load()) {
            Sleep(10);
            QueryPerformanceCounter(&prev_qpc);
            continue;
        }

        LARGE_INTEGER now_qpc = {};
        QueryPerformanceCounter(&now_qpc);
        double dt = static_cast<double>(now_qpc.QuadPart - prev_qpc.QuadPart) * inv_freq;
        prev_qpc = now_qpc;
        if (dt < 0.0) dt = 0.0;
        if (dt > 0.1) dt = 0.1;  // Clamp clock jumps (e.g., system sleep)
        cur_sec += dt;

        {
            std::lock_guard<std::mutex> lock(midi_mutex_);
            while (cursor_ < song_.events.size() && song_.events[cursor_].time_sec <= cur_sec) {
                DispatchEventLocked(song_.events[cursor_], /*state_only=*/false);
                ++cursor_;
            }
        }

        uint32_t ms = static_cast<uint32_t>(std::llround(std::min(cur_sec, end_sec) * 1000.0));
        position_ms_.store(ms);

        if (cursor_ >= song_.events.size() && cur_sec >= end_sec + 0.5) {
            if (loop_.load(std::memory_order_acquire) && end_sec > 0.05) {
                std::lock_guard<std::mutex> lock(midi_mutex_);
                ApplySeekLocked(0);
                cur_sec = 0.0;
                QueryPerformanceCounter(&prev_qpc);
                continue;
            }
            finished_.store(true);
            running_.store(false);
            if (notify_hwnd_ && eof_msg_) {
                PostMessageW(notify_hwnd_, eof_msg_, 0, 0);
            }
            break;
        }

        // Sleep finely until next event (max 5ms)
        DWORD sleep_ms = 5;
        if (cursor_ < song_.events.size()) {
            double rem_ms = (song_.events[cursor_].time_sec - cur_sec) * 1000.0;
            if (rem_ms <= 1.0) sleep_ms = 0;
            else if (rem_ms < 5.0) sleep_ms = static_cast<DWORD>(rem_ms);
        }
        if (sleep_ms > 0) Sleep(sleep_ms);
    }

    timeEndPeriod(1);
}

}  // namespace midisynth
