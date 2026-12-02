#pragma once

#include "flac_decoder.h"

#include <cstdint>
#include <string>
#include <vector>

namespace cuesheet {

// Returns true if extension is Tom's lossless Audio Kompressor (.tak).
bool IsTakExtension(const std::wstring& ext_lower);

// Returns true if tak_deco_lib.dll (matching architecture) is available and loaded.
bool EnsureTakDecoLibLoaded(const std::wstring& search_dir = L"");

// Probes format, exact sample count, duration, and bitrate for a .tak file via tak_deco_lib.dll.
// Results are cached by (normalized path, mtime, file size).
bool ProbeTakFile(const std::wstring& path, AudioFormatInfo& out_info);

// Sample-accurate TAK decoder bounded to [start_sample, end_sample), backed by tak_deco_lib.dll.
// Supports both x86 and x64 via official TAK 2.3.3 Seekable Stream Decoder (SSD) API.
class TakTrackDecoder {
public:
    TakTrackDecoder();
    ~TakTrackDecoder();

    TakTrackDecoder(const TakTrackDecoder&) = delete;
    TakTrackDecoder& operator=(const TakTrackDecoder&) = delete;

    // Opens a TAK file and restricts decoding to [start_sample, end_sample).
    // If end_sample < 0, decodes until end of file.
    // preferred_bps: 0 = native (16 for <=16-bit, 24 for >16-bit), or 16 / 24.
    bool Open(const std::wstring& path, int64_t start_sample, int64_t end_sample, int preferred_bps = 0);
    void Close();

    bool IsOpen() const { return ssd_ != nullptr; }

    // Seek relative to track start (0 == start_sample).
    bool SeekToTrackSample(int64_t rel_sample);

    // Gapless continuation without re-opening or seeking.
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

private:
    void* file_handle_ = nullptr; // HANDLE
    void* ssd_ = nullptr;         // TtakSeekableStreamDecoder
    uint64_t file_size_ = 0;

    uint32_t sample_rate_ = 0;
    uint32_t channels_ = 0;
    uint32_t src_bps_ = 16;
    uint32_t src_block_size_ = 4;
    uint32_t output_bps_ = 16;
    int64_t total_file_samples_ = 0;
    int bitrate_kbps_ = 0;

    int64_t start_sample_ = 0;
    int64_t end_sample_ = 0;
    int64_t delivered_samples_ = 0;
    bool eof_ = false;
    bool stream_eof_ = false;

    std::vector<uint8_t> raw_buf_;
};

} // namespace cuesheet
