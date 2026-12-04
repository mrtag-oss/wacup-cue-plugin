#pragma once

#include "flac_decoder.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace cuesheet {

struct WvStreamState;

// Returns true for WavPack audio file extensions (.wv).
bool IsWvExtension(const std::wstring& ext_lower);

// Fast direct header probe for .wv files (supports optional companion .wvc correction file,
// 8/16/24/32-bit integer PCM, 32-bit IEEE float, DSD-as-PCM, and legacy WavPack 3.x).
bool ProbeWvFile(const std::wstring& path, AudioFormatInfo& out_info);

// Sample-accurate native WavPack decoder (libwavpack 5.8.1) bounded to [start_sample, end_sample).
// Decodes directly inside in_cuesheet.dll without delegating to WACUP's in_wv.dll.
class WvTrackDecoder {
public:
    WvTrackDecoder();
    ~WvTrackDecoder();

    WvTrackDecoder(const WvTrackDecoder&) = delete;
    WvTrackDecoder& operator=(const WvTrackDecoder&) = delete;

    // Opens a WavPack file (and companion .wvc correction file if present) and restricts
    // decoding to [start_sample, end_sample). If end_sample < 0, decodes until end of file.
    // preferred_bps: 0 = native (16 for <=16-bit int, 24 for >16-bit int / float / DSD), or 16 / 24.
    bool Open(const std::wstring& path, int64_t start_sample, int64_t end_sample, int preferred_bps = 0);
    void Close();

    bool IsOpen() const { return wpc_ != nullptr; }

    // Seek relative to track start (0 == start_sample).
    bool SeekToTrackSample(int64_t rel_sample);

    // Gapless continuation: re-arms [new_start_sample, new_end_sample) without re-opening or seeking
    // when this decoder has reached the exact sample boundary new_start_sample == end_sample_.
    bool ContinueToRange(int64_t new_start_sample, int64_t new_end_sample);

    // Reads interleaved signed little-endian PCM bytes into dst.
    // Returns bytes written (0 on EOF, -1 on error).
    int ReadPcm(uint8_t* dst, size_t max_bytes);

    uint32_t SampleRate() const { return sample_rate_; }
    uint32_t Channels() const { return channels_; }
    uint32_t OutputBps() const { return output_bps_; }
    uint32_t NativeBps() const { return native_bps_; }
    int64_t StartSample() const { return start_sample_; }
    int64_t EndSample() const { return end_sample_; }
    int64_t TrackSamples() const { return end_sample_ > start_sample_ ? (end_sample_ - start_sample_) : 0; }
    int64_t CurrentTrackSample() const { return delivered_samples_; }
    int BitrateKbps() const { return bitrate_kbps_; }
    bool HasWvc() const { return has_wvc_; }
    bool IsFloat() const { return is_float_; }
    bool IsLossless() const { return is_lossless_; }

private:
    void* wpc_ = nullptr; // WavpackContext*
    std::unique_ptr<WvStreamState> wv_stream_;
    std::unique_ptr<WvStreamState> wvc_stream_;

    uint32_t sample_rate_ = 0;
    uint32_t channels_ = 0;
    uint32_t native_bps_ = 0;
    uint32_t bytes_per_sample_ = 0;
    uint32_t output_bps_ = 16;
    int64_t total_file_samples_ = 0;
    int bitrate_kbps_ = 0;
    bool is_float_ = false;
    bool is_lossless_ = true;
    bool has_wvc_ = false;

    int64_t start_sample_ = 0;
    int64_t end_sample_ = 0;
    int64_t delivered_samples_ = 0;
    bool eof_ = false;
    bool stream_eof_ = false;

    std::vector<int32_t> unpack_buf_;
};

} // namespace cuesheet
