#pragma once

#include "flac_decoder.h"

#include <cstdint>
#include <string>

namespace cuesheet {

// Returns true if extension is an MPEG audio format handled directly by mpg123.dll (.mp3, .mp2, .mp1, .mpa).
bool IsMp3Extension(const std::wstring& ext_lower);

// Returns true if WACUP's mpg123.dll is available and loaded.
bool EnsureMpg123Loaded(const std::wstring& search_dir = L"");

// Probes format, exact sample count, duration, and bitrate for an MPEG audio file via mpg123.dll.
// Results are cached by (normalized path, mtime, file size).
bool ProbeMp3File(const std::wstring& path, AudioFormatInfo& out_info);

// Sample-accurate MP3/MP2/MP1 decoder bounded to [start_sample, end_sample), backed by WACUP's mpg123.dll.
class Mp3TrackDecoder {
public:
    Mp3TrackDecoder();
    ~Mp3TrackDecoder();

    Mp3TrackDecoder(const Mp3TrackDecoder&) = delete;
    Mp3TrackDecoder& operator=(const Mp3TrackDecoder&) = delete;

    // Opens an MPEG audio file and restricts decoding to [start_sample, end_sample).
    // If end_sample < 0, decodes until end of file.
    // preferred_bps: 0 or 16 = 16-bit signed PCM, 24 = 24-bit signed PCM (with fallback to 16-bit).
    bool Open(const std::wstring& path, int64_t start_sample, int64_t end_sample, int preferred_bps = 0);
    void Close();

    bool IsOpen() const { return mh_ != nullptr; }

    // Seek relative to track start (0 == start_sample).
    bool SeekToTrackSample(int64_t rel_sample);

    // Gapless continuation without re-scanning or seeking.
    bool ContinueToRange(int64_t new_start_sample, int64_t new_end_sample);

    // Reads interleaved signed little-endian PCM bytes into dst.
    // Returns bytes written (0 on EOF, -1 on error).
    int ReadPcm(uint8_t* dst, size_t max_bytes);

    uint32_t SampleRate() const { return sample_rate_; }
    uint32_t Channels() const { return channels_; }
    uint32_t OutputBps() const { return output_bps_; }
    int64_t StartSample() const { return start_sample_; }
    int64_t EndSample() const { return end_sample_; }
    int64_t TrackSamples() const { return end_sample_ > start_sample_ ? (end_sample_ - start_sample_) : 0; }
    int64_t CurrentTrackSample() const { return delivered_samples_; }
    int BitrateKbps() const { return bitrate_kbps_; }
    const std::wstring& CodecName() const { return codec_name_; }

private:
    void* file_handle_ = nullptr; // HANDLE
    void* mh_ = nullptr;          // mpg123_handle*
    uint64_t file_size_ = 0;

    uint32_t sample_rate_ = 0;
    uint32_t channels_ = 0;
    uint32_t output_bps_ = 16;
    int64_t total_file_samples_ = 0;
    int bitrate_kbps_ = 0;
    std::wstring codec_name_;

    int64_t start_sample_ = 0;
    int64_t end_sample_ = 0;
    int64_t skip_samples_ = 0;       // extra samples to discard if seek landed slightly before target
    int64_t delivered_samples_ = 0;  // relative to start_sample_
    bool eof_ = false;
    bool stream_eof_ = false;
};

} // namespace cuesheet
