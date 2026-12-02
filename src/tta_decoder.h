#pragma once

#include "flac_decoder.h"

#include <cstdint>
#include <string>
#include <vector>

namespace cuesheet {

// Returns true if extension is True Audio (.tta).
bool IsTtaExtension(const std::wstring& ext_lower);

// Fast direct header probe for TTA1 (.tta) files (reads TTA1 header without decoding audio).
bool ProbeTtaFile(const std::wstring& path, AudioFormatInfo& out_info);

// Sample-accurate native TTA1 (True Audio 1.0) decoder bounded to [start_sample, end_sample).
// Uses TTA1's built-in frame seek table for instant (< 1 ms) sample-exact seeking on both x86 and x64.
class TtaTrackDecoder {
public:
    TtaTrackDecoder();
    ~TtaTrackDecoder();

    TtaTrackDecoder(const TtaTrackDecoder&) = delete;
    TtaTrackDecoder& operator=(const TtaTrackDecoder&) = delete;

    // Opens a TTA1 file and restricts decoding to [start_sample, end_sample).
    // If end_sample < 0, decodes until end of file.
    // preferred_bps: 0 = native (16 for <=16-bit, 24 for 24-bit), or 16 / 24.
    bool Open(const std::wstring& path, int64_t start_sample, int64_t end_sample, int preferred_bps = 0);
    void Close();

    bool IsOpen() const { return file_handle_ != nullptr; }

    // Seek relative to track start (0 == start_sample).
    bool SeekToTrackSample(int64_t rel_sample);

    // Gapless continuation without re-opening or re-decoding the current frame.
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
    bool DecodeFrame(uint32_t frame_index);

    void* file_handle_ = nullptr; // HANDLE
    uint64_t file_size_ = 0;

    uint32_t sample_rate_ = 0;
    uint32_t channels_ = 0;
    uint32_t src_bps_ = 0;
    uint32_t output_bps_ = 16;
    uint32_t frame_len_ = 0;
    uint32_t total_frames_ = 0;
    int64_t total_file_samples_ = 0;
    int bitrate_kbps_ = 0;

    std::vector<uint32_t> frame_sizes_;
    std::vector<uint64_t> frame_offsets_;

    int64_t start_sample_ = 0;
    int64_t end_sample_ = 0;
    int64_t delivered_samples_ = 0;
    bool eof_ = false;
    bool stream_eof_ = false;

    uint32_t cur_frame_index_ = UINT32_MAX;
    uint32_t cur_frame_samples_ = 0;
    uint32_t cur_frame_pos_ = 0; // sample index within cur_frame_pcm_
    std::vector<uint8_t> cur_frame_pcm_;
    std::vector<uint8_t> frame_raw_buf_;
};

} // namespace cuesheet
