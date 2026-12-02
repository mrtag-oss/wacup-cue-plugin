#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace cuesheet {

struct AudioFormatInfo {
    uint32_t sample_rate = 0;
    uint32_t channels = 0;
    uint32_t bits_per_sample = 0;
    uint32_t min_blocksize = 0;
    uint32_t max_blocksize = 0;
    int64_t total_samples = 0;
    int64_t duration_ms = 0;
    int bitrate_kbps = 0;
    uint64_t file_size = 0;
    std::wstring codec_name;
};

// Fast direct header probe for .flac files (reads STREAMINFO without creating a decoder).
bool ProbeFlacFile(const std::wstring& path, AudioFormatInfo& out_info);

// Returns true if WACUP's libflac.dll is available and loaded.
bool EnsureLibFlacLoaded(const std::wstring& search_dir = L"");

// Sample-accurate FLAC decoder bounded to [start_sample, end_sample).
class FlacTrackDecoder {
public:
    FlacTrackDecoder();
    ~FlacTrackDecoder();

    FlacTrackDecoder(const FlacTrackDecoder&) = delete;
    FlacTrackDecoder& operator=(const FlacTrackDecoder&) = delete;

    // Opens a FLAC file and restricts decoding to [start_sample, end_sample).
    // If end_sample < 0, decodes until end of file.
    // preferred_bps: 0 = native (16 for <=16-bit, 24 for >16-bit), or 16 / 24.
    bool Open(const std::wstring& path, int64_t start_sample, int64_t end_sample, int preferred_bps = 0);
    void Close();

    bool IsOpen() const { return decoder_ != nullptr; }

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

private:
    struct ImplCallbacks;
    friend struct ImplCallbacks;

    void* file_handle_ = nullptr; // HANDLE
    void* decoder_ = nullptr;     // FLAC__StreamDecoder*
    uint64_t file_size_ = 0;

    uint32_t sample_rate_ = 0;
    uint32_t channels_ = 0;
    uint32_t native_bps_ = 0;
    uint32_t output_bps_ = 16;
    uint32_t min_blocksize_ = 0;
    int64_t total_file_samples_ = 0;
    int bitrate_kbps_ = 0;

    int64_t start_sample_ = 0;
    int64_t end_sample_ = 0;
    int64_t clip_min_sample_ = 0;    // ignore decoded samples before this absolute sample
    int64_t delivered_samples_ = 0;  // relative to start_sample_
    bool eof_ = false;
    bool stream_eof_ = false;
    bool error_ = false;

    std::vector<uint8_t> pcm_fifo_;
    size_t pcm_fifo_pos_ = 0;

    void ClearFifo();
    void AppendFramePcm(const void* frame_ptr, const int32_t* const* buffers);
};

} // namespace cuesheet
