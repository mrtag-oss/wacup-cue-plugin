#pragma once

#include "flac_decoder.h"

#include <cstdint>
#include <string>

namespace cuesheet {

// Returns true if extension is an Ogg container that may contain Vorbis (.ogg, .oga).
bool IsOggExtension(const std::wstring& ext_lower);

// Returns true if WACUP's libvorbis.dll is available and loaded.
bool EnsureLibVorbisLoaded(const std::wstring& search_dir = L"");

// Probes format, exact sample count, duration, and bitrate for an Ogg Vorbis file via libvorbis.dll.
// Returns false cleanly for non-Vorbis Ogg streams (e.g. Ogg Opus / Ogg FLAC) so fallback decoders can handle them.
bool ProbeOggFile(const std::wstring& path, AudioFormatInfo& out_info);

// Sample-accurate Ogg Vorbis decoder bounded to [start_sample, end_sample), backed by WACUP's libvorbis.dll.
class OggTrackDecoder {
public:
    OggTrackDecoder();
    ~OggTrackDecoder();

    OggTrackDecoder(const OggTrackDecoder&) = delete;
    OggTrackDecoder& operator=(const OggTrackDecoder&) = delete;

    // Opens an Ogg Vorbis file and restricts decoding to [start_sample, end_sample).
    // If end_sample < 0, decodes until end of file.
    bool Open(const std::wstring& path, int64_t start_sample, int64_t end_sample);
    void Close();

    bool IsOpen() const { return vf_open_; }

    // Seek relative to track start (0 == start_sample).
    bool SeekToTrackSample(int64_t rel_sample);

    // Gapless continuation without re-opening or seeking.
    bool ContinueToRange(int64_t new_start_sample, int64_t new_end_sample);

    // Reads interleaved 16-bit signed little-endian PCM bytes into dst.
    // Returns bytes written (0 on EOF, -1 on error).
    int ReadPcm(uint8_t* dst, size_t max_bytes);

    uint32_t SampleRate() const { return sample_rate_; }
    uint32_t Channels() const { return channels_; }
    uint32_t OutputBps() const { return 16; }
    int64_t StartSample() const { return start_sample_; }
    int64_t EndSample() const { return end_sample_; }
    int64_t TrackSamples() const { return end_sample_ > start_sample_ ? (end_sample_ - start_sample_) : 0; }
    int64_t CurrentTrackSample() const { return delivered_samples_; }
    int BitrateKbps() const { return bitrate_kbps_; }

private:
    void* file_handle_ = nullptr; // HANDLE
    alignas(16) uint8_t vf_buf_[4096] = {};
    bool vf_open_ = false;
    uint64_t file_size_ = 0;

    uint32_t sample_rate_ = 0;
    uint32_t channels_ = 0;
    int64_t total_file_samples_ = 0;
    int bitrate_kbps_ = 0;

    int64_t start_sample_ = 0;
    int64_t end_sample_ = 0;
    int64_t delivered_samples_ = 0;
    bool eof_ = false;
    bool stream_eof_ = false;
};

} // namespace cuesheet
