#include "audio_source.h"

#include <algorithm>

namespace cuesheet {

bool ProbeAudioFile(const std::wstring& path, AudioFormatInfo& out_info) {
    if (path.empty() || !FileExistsW(path)) {
        return false;
    }
    std::wstring ext = GetFileExtensionLower(path);
    if (ext == L"flac" || ext == L"fla") {
        if (ProbeFlacFile(path, out_info)) {
            return true;
        }
    } else if (ext == L"wav") {
        if (ProbeWavFile(path, out_info)) {
            return true;
        }
    }
    return ProbeViaWacupPlugin(path, out_info);
}

int64_t ComputeTrackDurationMs(const CueSheet& sheet, const CueTrack& track, bool stop_at_pregap) {
    (void)sheet;
    int64_t end_frames = stop_at_pregap ? track.end_frames_excl_pregap : track.end_frames;
    if (end_frames >= 0 && end_frames >= track.index01_frames) {
        return CueFramesToMs(end_frames - track.index01_frames);
    }

    AudioFormatInfo info;
    if (!ProbeAudioFile(track.audio_file, info)) {
        return -1;
    }

    if (info.total_samples > 0 && info.sample_rate > 0) {
        int64_t start_sample = CueFramesToSamples(track.index01_frames, info.sample_rate);
        int64_t rem_samples = std::max<int64_t>(0, info.total_samples - start_sample);
        return SamplesToMs(rem_samples, info.sample_rate);
    }
    if (info.duration_ms > 0) {
        int64_t start_ms = CueFramesToMs(track.index01_frames);
        return std::max<int64_t>(0, info.duration_ms - start_ms);
    }
    return -1;
}

AudioTrackSource::AudioTrackSource() = default;

AudioTrackSource::~AudioTrackSource() {
    Close();
}

bool AudioTrackSource::Open(const CueSheet& sheet, const CueTrack& track, bool stop_at_pregap, int preferred_bps) {
    Close();

    if (track.audio_file.empty() || !FileExistsW(track.audio_file)) {
        return false;
    }

    int64_t end_frames = stop_at_pregap ? track.end_frames_excl_pregap : track.end_frames;
    std::wstring ext = GetFileExtensionLower(track.audio_file);

    // Primary path for FLAC: direct sample-accurate decoding via WACUP's libflac.dll
    if (ext == L"flac" || ext == L"fla") {
        AudioFormatInfo info;
        if (ProbeFlacFile(track.audio_file, info) && EnsureLibFlacLoaded()) {
            int64_t start_sample = CueFramesToSamples(track.index01_frames, info.sample_rate);
            int64_t end_sample = (end_frames >= 0) ? CueFramesToSamples(end_frames, info.sample_rate) : -1;
            if (flac_.Open(track.audio_file, start_sample, end_sample, preferred_bps)) {
                mode_ = Mode::Flac;
                sample_rate_ = flac_.SampleRate();
                channels_ = flac_.Channels();
                bps_ = flac_.OutputBps();
                bitrate_kbps_ = flac_.BitrateKbps();
                track_samples_ = flac_.TrackSamples();
                duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
                codec_name_ = L"FLAC";
                return true;
            }
        }
    }

    // Universal fallback: delegate to WACUP's loaded input plugin (APE, WV, WAV, MP3, OGG, Opus, M4A, TTA, etc.)
    if (wacup_.Open(track.audio_file, track.index01_frames, end_frames, preferred_bps)) {
        mode_ = Mode::WacupExtended;
        sample_rate_ = wacup_.SampleRate();
        channels_ = wacup_.Channels();
        bps_ = wacup_.OutputBps();
        bitrate_kbps_ = wacup_.BitrateKbps();
        track_samples_ = wacup_.TrackSamples();
        if (track_samples_ > 0 && sample_rate_ > 0) {
            duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
        } else {
            duration_ms_ = ComputeTrackDurationMs(sheet, track, stop_at_pregap);
        }
        codec_name_ = ext;
        for (wchar_t& ch : codec_name_) {
            if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - L'a' + L'A');
        }
        return true;
    }

    return false;
}

void AudioTrackSource::Close() {
    flac_.Close();
    wacup_.Close();
    mode_ = Mode::None;
    sample_rate_ = 0;
    channels_ = 0;
    bps_ = 16;
    bitrate_kbps_ = 0;
    duration_ms_ = 0;
    track_samples_ = 0;
    codec_name_.clear();
}

bool AudioTrackSource::SeekMs(int64_t track_ms) {
    if (track_ms < 0) track_ms = 0;
    if (duration_ms_ > 0 && track_ms > duration_ms_) track_ms = duration_ms_;

    if (mode_ == Mode::Flac) {
        return flac_.SeekToTrackSample(MsToSamples(track_ms, sample_rate_));
    }
    if (mode_ == Mode::WacupExtended) {
        return wacup_.SeekToTrackMs(track_ms);
    }
    return false;
}

int AudioTrackSource::ReadPcm(uint8_t* dst, size_t max_bytes, int* killswitch) {
    if (mode_ == Mode::Flac) {
        return flac_.ReadPcm(dst, max_bytes);
    }
    if (mode_ == Mode::WacupExtended) {
        return wacup_.ReadPcm(dst, max_bytes, killswitch);
    }
    return -1;
}

} // namespace cuesheet
