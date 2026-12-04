#pragma once

#include "cue_parser.h"
#include "flac_decoder.h"
#include "mp3_decoder.h"
#include "ogg_decoder.h"
#include "opus_decoder.h"
#include "tak_decoder.h"
#include "tta_decoder.h"
#include "wacup_decoder.h"
#include "wav_decoder.h"
#include "wma_decoder.h"
#include "wv_decoder.h"

#include <cstdint>
#include <string>

namespace cuesheet {

// Probes audio format and duration for any supported audio file
// (FLAC, MP3/MP2/MP1, OGG Vorbis, Opus, WAV, TTA, TAK, WMA/ASF, WavPack, or WACUP input plugin).
bool ProbeAudioFile(const std::wstring& path, AudioFormatInfo& out_info);

// Computes exact track duration in milliseconds.
int64_t ComputeTrackDurationMs(const CueSheet& sheet, const CueTrack& track, bool stop_at_pregap = false);

// Unified audio track reader over FLAC (libflac.dll), MP3/MP2/MP1 (mpg123.dll),
// OGG Vorbis (libvorbis.dll), Ogg Opus (libopus.dll), PCM/float WAV (native),
// TTA1 True Audio (native), TAK (tak_deco_lib.dll), WMA/ASF (Media Foundation),
// WavPack (native libwavpack), or any WACUP-supported format (via in_*.dll winampGetExtendedRead_*).
class AudioTrackSource {
public:
    AudioTrackSource();
    ~AudioTrackSource();

    AudioTrackSource(const AudioTrackSource&) = delete;
    AudioTrackSource& operator=(const AudioTrackSource&) = delete;

    bool Open(const CueSheet& sheet, const CueTrack& track, bool stop_at_pregap = false, int preferred_bps = 0);
    // Sample-accurate gapless continuation onto the immediately contiguous next track
    // of the same underlying audio file (no reopen, no seek, no decoder state reset).
    bool ContinueTrack(const CueSheet& sheet, const CueTrack& track, bool stop_at_pregap = false);
    void Close();

    bool IsOpen() const { return mode_ != Mode::None; }
    bool SeekMs(int64_t track_ms, int* killswitch = nullptr);
    int ReadPcm(uint8_t* dst, size_t max_bytes, int* killswitch = nullptr);

    uint32_t SampleRate() const { return sample_rate_; }
    uint32_t Channels() const { return channels_; }
    uint32_t BitsPerSample() const { return bps_; }
    int BitrateKbps() const { return bitrate_kbps_; }
    int64_t DurationMs() const { return duration_ms_; }
    int64_t TotalTrackSamples() const { return track_samples_; }
    const std::wstring& CodecName() const { return codec_name_; }

private:
    enum class Mode { None, Flac, Mp3, Ogg, Opus, Wav, Tta, Tak, Wma, Wv, WacupExtended };

    Mode mode_ = Mode::None;
    FlacTrackDecoder flac_;
    Mp3TrackDecoder mp3_;
    OggTrackDecoder ogg_;
    OpusTrackDecoder opus_;
    WavTrackDecoder wav_;
    TtaTrackDecoder tta_;
    TakTrackDecoder tak_;
    WmaTrackDecoder wma_;
    WvTrackDecoder wv_;
    WacupExtendedDecoder wacup_;

    uint32_t sample_rate_ = 0;
    uint32_t channels_ = 0;
    uint32_t bps_ = 16;
    int bitrate_kbps_ = 0;
    int64_t duration_ms_ = 0;
    int64_t track_samples_ = 0;
    std::wstring codec_name_;
    std::wstring audio_path_norm_;
};

} // namespace cuesheet
