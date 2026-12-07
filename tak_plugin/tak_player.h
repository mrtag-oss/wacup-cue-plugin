#pragma once

#include "apev2_tag.h"
#include "tak_api.h"
#include "tak_settings.h"

#include <cstdint>
#include <string>
#include <vector>

namespace takplugin {

struct TakFileInfo {
    bool valid = false;
    uint64_t file_size = 0;

    int sample_rate = 0;
    int channels = 0;
    int sample_bits = 0;          // 8, 16, or 24
    int valid_bits = 0;
    int block_size = 0;           // bytes per sample frame
    uint32_t speaker_mask = 0;
    int64_t total_samples = 0;
    int duration_ms = 0;
    int avg_bitrate_kbps = 0;
    double compression_ratio_pct = 0.0;

    int32_t codec_id = 0;
    std::wstring codec_name;
    int32_t frame_size_samples = 0;

    bool has_encoder_info = false;
    int32_t encoder_version = 0;
    int32_t encoder_preset = 0;
    int32_t encoder_eval = 0;

    bool has_md5 = false;
    uint8_t md5[16] = {};

    ApeTagCollection tags;
};

// Probes TAK stream metadata & APEv2 tags with a thread-safe LRU cache keyed by (path, mtime, size).
bool ProbeTakFileCached(const std::wstring& path, TakFileInfo& out_info);
void InvalidateTakInfoCache(const std::wstring& path = L"");

// Full-featured seekable TAK stream decoder backed by tak_deco_lib.dll (x86 & x64).
class TakStreamDecoder {
public:
    TakStreamDecoder();
    ~TakStreamDecoder();

    TakStreamDecoder(const TakStreamDecoder&) = delete;
    TakStreamDecoder& operator=(const TakStreamDecoder&) = delete;

    // Opens a .tak file.
    // out_bps: 16, 24, or 32 (32 = IEEE float). Pass 0 to auto-choose (16 for <=16-bit, 24 for 24-bit).
    bool Open(const std::wstring& path, int out_bps, const TakPluginSettings& settings);
    void Close();

    bool IsOpen() const { return ssd_ != nullptr; }

    bool SeekSample(int64_t sample_pos);
    bool SeekMs(int time_ms);

    // Reads up to max_frames frames into dst in the configured output format (16-bit LE, 24-bit LE, or 32-bit float).
    // Returns frames decoded (0 on EOF, -1 on fatal error).
    int ReadFrames(void* dst, int max_frames);

    // Converts 24-bit signed PCM frames (from ReadFrames when OutputBps()==24) to 16-bit signed PCM
    // for Winamp/WACUP visualization plugins (SAAddPCMData / VSAAddPCMData).
    static void Downconvert24To16(const uint8_t* src24, int16_t* dst16, int total_samples);

    const TakFileInfo& Info() const { return info_; }
    int SampleRate() const { return info_.sample_rate; }
    int Channels() const { return info_.channels; }
    int SourceBps() const { return info_.sample_bits; }
    int OutputBps() const { return out_bps_; }
    int DurationMs() const { return info_.duration_ms; }
    int64_t TotalSamples() const { return info_.total_samples; }
    int64_t CurrentSample() const { return current_sample_; }
    int CurrentPosMs() const;
    int CurrentBitrateKbps(bool live_frame) const;
    int64_t DamagedSamples() const { return damaged_samples_; }
    bool IsEof() const { return eof_; }

private:
    static void __cdecl OnDamage(void* user, TtakSSDDamageItem* damage);

    HANDLE file_handle_ = INVALID_HANDLE_VALUE;
    void* ssd_ = nullptr;
    TakFileInfo info_;
    int out_bps_ = 16;
    int64_t current_sample_ = 0;
    int64_t damaged_samples_ = 0;
    bool eof_ = false;
    std::vector<uint8_t> raw_buf_;
};

}  // namespace takplugin
