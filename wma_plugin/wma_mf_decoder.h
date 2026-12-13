#pragma once

#include "asf_tag.h"

#include <cstdint>
#include <string>
#include <vector>

struct IMFSourceReader;

namespace wmaplugin {

struct WmaFileInfo {
    uint64_t file_size = 0;
    int sample_rate = 0;
    int channels = 0;
    int bits_per_sample = 16;
    int avg_bitrate_kbps = 0;
    int duration_ms = 0;
    int64_t total_samples = 0;
    bool is_lossless = false;
    bool is_vbr = false;
    std::wstring codec_name;
    AsfTagCollection tags;
};

bool IsWmaExtension(const wchar_t* path);
bool EnsureMfLoaded();
void ShutdownMf();
bool IsMfReady();
std::wstring GetMfStatusText();

bool ProbeWmaFileCached(const std::wstring& path, WmaFileInfo& out_info);
void InvalidateWmaInfoCache(const std::wstring& path = L"");

// Pull-model Media Foundation WMA decoder (Standard, Pro, Lossless, Voice).
// Always Open() and Close() on the same thread to keep COM apartment affinity clean.
class WmaStreamDecoder {
public:
    WmaStreamDecoder();
    ~WmaStreamDecoder();

    WmaStreamDecoder(const WmaStreamDecoder&) = delete;
    WmaStreamDecoder& operator=(const WmaStreamDecoder&) = delete;

    // requested_bps: 0 = auto (24 for 24-bit sources else 16), 16, 24, or 32 (with as_float=true).
    bool Open(const std::wstring& path, int requested_bps, bool as_float, bool downmix_stereo);
    void Close();

    bool IsOpen() const { return reader_ != nullptr; }
    int ReadFrames(void* dst, int max_frames);
    bool SeekMs(int target_ms);

    int SampleRate() const { return sample_rate_; }
    int Channels() const { return channels_; }
    int SourceBps() const { return source_bps_; }
    int OutputBps() const { return output_bps_; }
    bool IsFloatOutput() const { return output_float_; }
    bool IsLossless() const { return is_lossless_; }
    int BitrateKbps() const { return bitrate_kbps_; }
    int DurationMs() const { return duration_ms_; }
    int64_t TotalSamples() const { return total_samples_; }
    int64_t CurrentSample() const { return cur_sample_; }
    const std::wstring& CodecName() const { return codec_name_; }

private:
    bool SeekToSample(int64_t target_sample);
    bool RefillBuffer();

    IMFSourceReader* reader_ = nullptr;
    uint32_t com_init_thread_id_ = 0;

    int sample_rate_ = 0;
    int channels_ = 0;
    int source_bps_ = 16;
    int output_bps_ = 16;
    int reader_bps_ = 16;
    bool output_float_ = false;
    bool reader_is_float_ = false;
    bool is_lossless_ = false;
    int bitrate_kbps_ = 0;
    int duration_ms_ = 0;
    int64_t total_samples_ = 0;
    int64_t cur_sample_ = 0;
    bool stream_eof_ = false;
    std::wstring codec_name_;

    std::vector<uint8_t> pcm_buf_;
    size_t pcm_read_pos_ = 0;
};

}  // namespace wmaplugin
