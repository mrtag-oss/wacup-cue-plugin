#pragma once

#include "flac_decoder.h"

#include <cstdint>
#include <string>
#include <vector>

struct IMFSourceReader;

namespace cuesheet {

bool IsWmaExtension(const std::wstring& ext_lower);
bool EnsureMfLoaded();
bool ProbeWmaFile(const std::wstring& path, AudioFormatInfo& out_info);

// Pull-model WMA / ASF (Standard, Pro, Lossless) track decoder via Windows Media Foundation
// (dynamically loads mfplat.dll & mfreadwrite.dll; works natively on both x86 and x64 with
// constant low memory usage, <1 ms packet reads, and zero DirectShow vector-memmove stalls).
class WmaTrackDecoder {
public:
    WmaTrackDecoder();
    ~WmaTrackDecoder();

    WmaTrackDecoder(const WmaTrackDecoder&) = delete;
    WmaTrackDecoder& operator=(const WmaTrackDecoder&) = delete;

    bool Open(const std::wstring& path, int64_t start_sample, int64_t end_sample, int preferred_bps = 0);
    bool ContinueToRange(int64_t new_start_sample, int64_t new_end_sample);
    void Close();

    bool IsOpen() const { return reader_ != nullptr; }
    bool SeekToTrackSample(int64_t rel_sample);
    int ReadPcm(uint8_t* dst, size_t max_bytes);

    uint32_t SampleRate() const { return sample_rate_; }
    uint32_t Channels() const { return channels_; }
    uint32_t OutputBps() const { return output_bps_; }
    int BitrateKbps() const { return bitrate_kbps_; }
    int64_t TrackSamples() const {
        if (end_sample_ > start_sample_) return end_sample_ - start_sample_;
        if (end_sample_ == 0 && total_file_samples_ > start_sample_) return total_file_samples_ - start_sample_;
        return 0;
    }
    bool IsLossless() const { return is_lossless_; }

private:
    bool SeekToAbsoluteSample(int64_t target_sample);
    bool RefillPcmBuffer();

    IMFSourceReader* reader_ = nullptr;
    uint32_t com_init_thread_id_ = 0;
    uint32_t sample_rate_ = 0;
    uint32_t channels_ = 0;
    uint32_t output_bps_ = 16;
    int bitrate_kbps_ = 0;
    bool is_lossless_ = false;

    int64_t total_file_samples_ = 0;
    int64_t start_sample_ = 0;
    int64_t end_sample_ = 0;
    int64_t cur_abs_sample_ = 0;
    bool stream_eof_ = false;
    bool eof_ = false;

    std::vector<uint8_t> pcm_buf_;
    size_t pcm_read_pos_ = 0;
};

} // namespace cuesheet
