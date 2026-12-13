#pragma once

#include "flac_decoder.h"

#include <windows.h>
#include <cstdint>
#include <string>

namespace cuesheet {

// Set our own plugin HMODULE so we never recursively delegate to ourselves.
void SetSelfPluginModule(HMODULE hmod);

// Probes audio format/duration via a WACUP input plugin (in_*.dll).
bool ProbeViaWacupPlugin(const std::wstring& path, AudioFormatInfo& out_info);

// Queries a metadata field from the underlying audio file via WACUP's input plugin (e.g., replaygain).
bool QueryUnderlyingMetadata(const std::wstring& path, const char* key, std::wstring& out_val);

// Universal track decoder delegating to WACUP's loaded in_*.dll via winampGetExtendedRead_*.
class WacupExtendedDecoder {
public:
    WacupExtendedDecoder();
    ~WacupExtendedDecoder();

    WacupExtendedDecoder(const WacupExtendedDecoder&) = delete;
    WacupExtendedDecoder& operator=(const WacupExtendedDecoder&) = delete;

    // Opens audio_file and restricts playback to [start_ms, end_ms).
    // If end_ms < 0, plays until EOF.
    bool Open(const std::wstring& path, int64_t start_frames, int64_t end_frames, int preferred_bps = 0);
    void Close();

    bool IsOpen() const { return handle_ != 0; }

    bool SeekToTrackMs(int64_t rel_ms, int* killswitch = nullptr);
    bool ContinueToRange(int64_t new_start_frames, int64_t new_end_frames);
    int ReadPcm(uint8_t* dst, size_t max_bytes, int* killswitch = nullptr);

    uint32_t SampleRate() const { return sample_rate_; }
    uint32_t Channels() const { return channels_; }
    uint32_t OutputBps() const { return bps_; }
    int64_t TrackSamples() const { return end_sample_ > start_sample_ ? (end_sample_ - start_sample_) : 0; }
    int64_t CurrentTrackSample() const { return delivered_samples_; }
    int BitrateKbps() const { return bitrate_kbps_; }

private:
    typedef intptr_t (__cdecl *OpenWFn)(const wchar_t* fn, intptr_t* size, int* bps, int* nch, int* srate);
    typedef intptr_t (__cdecl *GetDataFn)(intptr_t handle, char* dest, size_t len, int* killswitch);
    typedef int (__cdecl *SetTimeFn)(intptr_t handle, int millisecs);
    typedef void (__cdecl *CloseFn)(intptr_t handle);

    OpenWFn fn_open_ = nullptr;
    GetDataFn fn_getdata_ = nullptr;
    SetTimeFn fn_settime_ = nullptr;
    CloseFn fn_close_ = nullptr;

    intptr_t handle_ = 0;
    std::wstring path_;
    int preferred_bps_ = 16;
    uint32_t sample_rate_ = 0;
    uint32_t channels_ = 0;
    uint32_t bps_ = 16;
    int bitrate_kbps_ = 0;

    int64_t start_sample_ = 0;
    int64_t end_sample_ = 0;      // <= 0 means unbounded (until underlying EOF)
    int64_t cur_abs_sample_ = 0;  // current absolute PCM sample position of handle_
    int64_t delivered_samples_ = 0;
    bool need_initial_skip_ = false;
    bool eof_ = false;
    bool stream_eof_ = false;

    bool SkipForwardTo(int64_t target_abs, int* killswitch);
};

} // namespace cuesheet
