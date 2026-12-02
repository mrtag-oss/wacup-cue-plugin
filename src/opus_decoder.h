#pragma once

#include "flac_decoder.h"

#include <cstdint>
#include <string>
#include <vector>

namespace cuesheet {

// Returns true if extension is .opus (or .oga/.ogg may also be probed if Vorbis probe fails).
bool IsOpusExtension(const std::wstring& ext_lower);

// Returns true if WACUP's libopus.dll is available and loaded.
bool EnsureLibOpusLoaded(const std::wstring& search_dir = L"");

// Probes format, exact 48 kHz sample count, duration, and bitrate for an Ogg Opus file (RFC 7845).
bool ProbeOpusFile(const std::wstring& path, AudioFormatInfo& out_info);

// Sample-accurate Ogg Opus decoder bounded to [start_sample, end_sample) (at 48 kHz),
// backed directly by WACUP's libopus.dll with binary-search Ogg page seeking and 80 ms Opus pre-roll.
class OpusTrackDecoder {
public:
    OpusTrackDecoder();
    ~OpusTrackDecoder();

    OpusTrackDecoder(const OpusTrackDecoder&) = delete;
    OpusTrackDecoder& operator=(const OpusTrackDecoder&) = delete;

    // Opens an Ogg Opus file and restricts decoding to [start_sample, end_sample) in 48 kHz samples.
    // If end_sample < 0, decodes until end of file.
    bool Open(const std::wstring& path, int64_t start_sample, int64_t end_sample);
    void Close();

    bool IsOpen() const { return decoder_ != nullptr; }

    // Seek relative to track start (0 == start_sample, in 48 kHz samples).
    bool SeekToTrackSample(int64_t rel_sample);

    // Gapless continuation without resetting Opus decoder state or re-seeking.
    bool ContinueToRange(int64_t new_start_sample, int64_t new_end_sample);

    // Reads interleaved 16-bit signed little-endian PCM bytes into dst.
    // Returns bytes written (0 on EOF, -1 on error).
    int ReadPcm(uint8_t* dst, size_t max_bytes);

    uint32_t SampleRate() const { return 48000; }
    uint32_t Channels() const { return channels_; }
    uint32_t OutputBps() const { return 16; }
    int64_t StartSample() const { return start_sample_; }
    int64_t EndSample() const { return end_sample_; }
    int64_t TrackSamples() const { return end_sample_ > start_sample_ ? (end_sample_ - start_sample_) : 0; }
    int64_t CurrentTrackSample() const { return delivered_samples_; }
    int BitrateKbps() const { return bitrate_kbps_; }

private:
    struct OggPage {
        uint64_t file_offset = 0;
        uint32_t page_size = 0;
        uint8_t header_type = 0;
        int64_t granule_pos = -1;
        uint32_t serial = 0;
        uint32_t seq = 0;
        std::vector<uint8_t> lacing;
        std::vector<uint8_t> body;
    };

    void* file_handle_ = nullptr; // HANDLE
    void* decoder_ = nullptr;     // OpusDecoder* or OpusMSDecoder*
    bool is_multistream_ = false;
    uint64_t file_size_ = 0;

    uint32_t stream_serial_ = 0;
    uint64_t data_start_offset_ = 0;
    uint64_t last_page_offset_ = 0;
    uint32_t channels_ = 0;
    uint16_t pre_skip_ = 0;
    int16_t output_gain_q8_ = 0;
    float gain_scale_ = 1.0f;
    int64_t end_granule_ = 0;
    int64_t total_file_samples_ = 0;
    int bitrate_kbps_ = 0;

    int64_t start_sample_ = 0;
    int64_t end_sample_ = 0;
    int64_t clip_min_granule_ = 0;
    int64_t clip_max_granule_ = 0;
    int64_t cur_granule_ = -1;
    int64_t delivered_samples_ = 0;
    uint64_t read_offset_ = 0;
    bool discard_leading_continuation_ = false;
    bool eof_ = false;
    bool stream_eof_ = false;

    std::vector<uint8_t> pending_packet_;
    std::vector<uint8_t> pcm_fifo_;
    size_t pcm_fifo_pos_ = 0;

    void ClearFifo();
    bool ResetOpusState();
    bool ReadNextStreamPage(OggPage& out_page);
    bool DecodeNextPage();
    void EmitDecodedPacket(const int16_t* pcm, int nsamp, int64_t pkt_start_granule, int64_t page_end_granule);
};

} // namespace cuesheet
