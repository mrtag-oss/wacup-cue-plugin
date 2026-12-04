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
    } else if (IsMp3Extension(ext)) {
        if (ProbeMp3File(path, out_info)) {
            return true;
        }
    } else if (IsOpusExtension(ext)) {
        if (ProbeOpusFile(path, out_info)) {
            return true;
        }
    } else if (IsOggExtension(ext)) {
        if (ProbeOggFile(path, out_info)) {
            return true;
        }
        if (ProbeOpusFile(path, out_info)) {
            return true;
        }
    } else if (IsWavExtension(ext)) {
        if (ProbeWavFile(path, out_info)) {
            return true;
        }
    } else if (IsTtaExtension(ext)) {
        if (ProbeTtaFile(path, out_info)) {
            return true;
        }
    } else if (IsTakExtension(ext)) {
        if (ProbeTakFile(path, out_info)) {
            return true;
        }
    } else if (IsWmaExtension(ext)) {
        if (ProbeWmaFile(path, out_info)) {
            return true;
        }
    } else if (IsWvExtension(ext)) {
        if (ProbeWvFile(path, out_info)) {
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
    std::wstring path_norm = NormalizePathForCompare(track.audio_file);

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
                audio_path_norm_ = path_norm;
                return true;
            }
        }
    }

    // Primary path for MP3/MP2/MP1: direct sample-accurate decoding via WACUP's mpg123.dll
    if (IsMp3Extension(ext)) {
        AudioFormatInfo info;
        if (ProbeMp3File(track.audio_file, info) && EnsureMpg123Loaded()) {
            int64_t start_sample = CueFramesToSamples(track.index01_frames, info.sample_rate);
            int64_t end_sample = (end_frames >= 0) ? CueFramesToSamples(end_frames, info.sample_rate) : -1;
            if (mp3_.Open(track.audio_file, start_sample, end_sample, preferred_bps)) {
                mode_ = Mode::Mp3;
                sample_rate_ = mp3_.SampleRate();
                channels_ = mp3_.Channels();
                bps_ = mp3_.OutputBps();
                bitrate_kbps_ = mp3_.BitrateKbps();
                track_samples_ = mp3_.TrackSamples();
                duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
                codec_name_ = mp3_.CodecName();
                audio_path_norm_ = path_norm;
                return true;
            }
        }
    }

    // Primary path for Ogg Vorbis: direct sample-accurate decoding via WACUP's libvorbis.dll
    // (non-Vorbis Ogg streams such as Ogg Opus/FLAC return false and fall through to WacupExtendedDecoder).
    if (IsOggExtension(ext)) {
        AudioFormatInfo info;
        if (ProbeOggFile(track.audio_file, info) && EnsureLibVorbisLoaded()) {
            int64_t start_sample = CueFramesToSamples(track.index01_frames, info.sample_rate);
            int64_t end_sample = (end_frames >= 0) ? CueFramesToSamples(end_frames, info.sample_rate) : -1;
            if (ogg_.Open(track.audio_file, start_sample, end_sample)) {
                mode_ = Mode::Ogg;
                sample_rate_ = ogg_.SampleRate();
                channels_ = ogg_.Channels();
                bps_ = ogg_.OutputBps();
                bitrate_kbps_ = ogg_.BitrateKbps();
                track_samples_ = ogg_.TrackSamples();
                duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
                codec_name_ = L"OGG";
                audio_path_norm_ = path_norm;
                return true;
            }
        }
    }

    // Primary path for Ogg Opus (.opus, or .ogg/.oga carrying Opus): direct sample-accurate decoding via WACUP's libopus.dll
    if (IsOpusExtension(ext) || IsOggExtension(ext)) {
        AudioFormatInfo info;
        if (ProbeOpusFile(track.audio_file, info) && EnsureLibOpusLoaded()) {
            int64_t start_sample = CueFramesToSamples(track.index01_frames, info.sample_rate);
            int64_t end_sample = (end_frames >= 0) ? CueFramesToSamples(end_frames, info.sample_rate) : -1;
            if (opus_.Open(track.audio_file, start_sample, end_sample)) {
                mode_ = Mode::Opus;
                sample_rate_ = opus_.SampleRate();
                channels_ = opus_.Channels();
                bps_ = opus_.OutputBps();
                bitrate_kbps_ = opus_.BitrateKbps();
                track_samples_ = opus_.TrackSamples();
                duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
                codec_name_ = L"OPUS";
                audio_path_norm_ = path_norm;
                return true;
            }
        }
    }

    // Primary path for uncompressed PCM / IEEE-float WAV: direct sample-accurate decoding (x86 & x64)
    if (IsWavExtension(ext)) {
        AudioFormatInfo info;
        if (ProbeWavFile(track.audio_file, info)) {
            int64_t start_sample = CueFramesToSamples(track.index01_frames, info.sample_rate);
            int64_t end_sample = (end_frames >= 0) ? CueFramesToSamples(end_frames, info.sample_rate) : -1;
            if (wav_.Open(track.audio_file, start_sample, end_sample, preferred_bps)) {
                mode_ = Mode::Wav;
                sample_rate_ = wav_.SampleRate();
                channels_ = wav_.Channels();
                bps_ = wav_.OutputBps();
                bitrate_kbps_ = wav_.BitrateKbps();
                track_samples_ = wav_.TrackSamples();
                duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
                codec_name_ = L"WAV";
                audio_path_norm_ = path_norm;
                return true;
            }
        }
    }

    // Primary path for TTA1 (True Audio): direct sample-accurate decoding via seek table (x86 & x64)
    if (IsTtaExtension(ext)) {
        AudioFormatInfo info;
        if (ProbeTtaFile(track.audio_file, info)) {
            int64_t start_sample = CueFramesToSamples(track.index01_frames, info.sample_rate);
            int64_t end_sample = (end_frames >= 0) ? CueFramesToSamples(end_frames, info.sample_rate) : -1;
            if (tta_.Open(track.audio_file, start_sample, end_sample, preferred_bps)) {
                mode_ = Mode::Tta;
                sample_rate_ = tta_.SampleRate();
                channels_ = tta_.Channels();
                bps_ = tta_.OutputBps();
                bitrate_kbps_ = tta_.BitrateKbps();
                track_samples_ = tta_.TrackSamples();
                duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
                codec_name_ = L"TTA";
                audio_path_norm_ = path_norm;
                return true;
            }
        }
    }

    // Primary path for TAK (Tom's lossless Audio Kompressor): sample-accurate decoding via tak_deco_lib.dll
    if (IsTakExtension(ext)) {
        AudioFormatInfo info;
        if (ProbeTakFile(track.audio_file, info) && EnsureTakDecoLibLoaded()) {
            int64_t start_sample = CueFramesToSamples(track.index01_frames, info.sample_rate);
            int64_t end_sample = (end_frames >= 0) ? CueFramesToSamples(end_frames, info.sample_rate) : -1;
            if (tak_.Open(track.audio_file, start_sample, end_sample, preferred_bps)) {
                mode_ = Mode::Tak;
                sample_rate_ = tak_.SampleRate();
                channels_ = tak_.Channels();
                bps_ = tak_.OutputBps();
                bitrate_kbps_ = tak_.BitrateKbps();
                track_samples_ = tak_.TrackSamples();
                duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
                codec_name_ = L"TAK";
                audio_path_norm_ = path_norm;
                return true;
            }
        }
    }

    // Primary path for WMA / ASF (Standard, Pro, Lossless): pull-model Windows Media Foundation
    // (avoids WACUP in_what.dll's unbounded DirectShow vector-memmove memory & latency blowup).
    if (IsWmaExtension(ext)) {
        AudioFormatInfo info;
        if (ProbeWmaFile(track.audio_file, info) && EnsureMfLoaded()) {
            int64_t start_sample = CueFramesToSamples(track.index01_frames, info.sample_rate);
            int64_t end_sample = (end_frames >= 0) ? CueFramesToSamples(end_frames, info.sample_rate) : -1;
            if (wma_.Open(track.audio_file, start_sample, end_sample, preferred_bps)) {
                mode_ = Mode::Wma;
                sample_rate_ = wma_.SampleRate();
                channels_ = wma_.Channels();
                bps_ = wma_.OutputBps();
                bitrate_kbps_ = wma_.BitrateKbps();
                track_samples_ = wma_.TrackSamples();
                duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
                codec_name_ = wma_.IsLossless() ? L"WMA Lossless" : L"WMA";
                audio_path_norm_ = path_norm;
                return true;
            }
        }
    }

    // Primary path for WavPack (.wv / .wvc): native bit-exact libwavpack 5.8.1 decoder
    // (bypasses WACUP in_wv.dll's hardcoded soft-clipper and provides exact 64-bit seeking & gapless).
    if (IsWvExtension(ext)) {
        AudioFormatInfo info;
        if (ProbeWvFile(track.audio_file, info)) {
            int64_t start_sample = CueFramesToSamples(track.index01_frames, info.sample_rate);
            int64_t end_sample = (end_frames >= 0) ? CueFramesToSamples(end_frames, info.sample_rate) : -1;
            if (wv_.Open(track.audio_file, start_sample, end_sample, preferred_bps)) {
                mode_ = Mode::Wv;
                sample_rate_ = wv_.SampleRate();
                channels_ = wv_.Channels();
                bps_ = wv_.OutputBps();
                bitrate_kbps_ = wv_.BitrateKbps();
                track_samples_ = wv_.TrackSamples();
                duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
                codec_name_ = L"WavPack";
                audio_path_norm_ = path_norm;
                return true;
            }
        }
    }

    // Universal fallback: delegate to WACUP's input plugin (APE, M4A, MPC, compressed WAV, etc.)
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
        audio_path_norm_ = path_norm;
        return true;
    }

    return false;
}

bool AudioTrackSource::ContinueTrack(const CueSheet& sheet, const CueTrack& track, bool stop_at_pregap) {
    if (mode_ == Mode::None || sample_rate_ == 0 || track.audio_file.empty()) {
        return false;
    }
    if (NormalizePathForCompare(track.audio_file) != audio_path_norm_) {
        return false;
    }

    int64_t end_frames = stop_at_pregap ? track.end_frames_excl_pregap : track.end_frames;
    int64_t start_sample = CueFramesToSamples(track.index01_frames, sample_rate_);
    int64_t end_sample = (end_frames >= 0) ? CueFramesToSamples(end_frames, sample_rate_) : -1;

    switch (mode_) {
    case Mode::Flac:
        if (!flac_.ContinueToRange(start_sample, end_sample)) return false;
        track_samples_ = flac_.TrackSamples();
        duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
        return true;
    case Mode::Mp3:
        if (!mp3_.ContinueToRange(start_sample, end_sample)) return false;
        track_samples_ = mp3_.TrackSamples();
        duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
        return true;
    case Mode::Ogg:
        if (!ogg_.ContinueToRange(start_sample, end_sample)) return false;
        track_samples_ = ogg_.TrackSamples();
        duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
        return true;
    case Mode::Opus:
        if (!opus_.ContinueToRange(start_sample, end_sample)) return false;
        track_samples_ = opus_.TrackSamples();
        duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
        return true;
    case Mode::Wav:
        if (!wav_.ContinueToRange(start_sample, end_sample)) return false;
        track_samples_ = wav_.TrackSamples();
        duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
        return true;
    case Mode::Tta:
        if (!tta_.ContinueToRange(start_sample, end_sample)) return false;
        track_samples_ = tta_.TrackSamples();
        duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
        return true;
    case Mode::Tak:
        if (!tak_.ContinueToRange(start_sample, end_sample)) return false;
        track_samples_ = tak_.TrackSamples();
        duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
        return true;
    case Mode::Wma:
        if (!wma_.ContinueToRange(start_sample, end_sample)) return false;
        track_samples_ = wma_.TrackSamples();
        duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
        return true;
    case Mode::Wv:
        if (!wv_.ContinueToRange(start_sample, end_sample)) return false;
        track_samples_ = wv_.TrackSamples();
        duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
        return true;
    case Mode::WacupExtended:
        if (!wacup_.ContinueToRange(track.index01_frames, end_frames)) return false;
        track_samples_ = wacup_.TrackSamples();
        if (track_samples_ > 0 && sample_rate_ > 0) {
            duration_ms_ = SamplesToMs(track_samples_, sample_rate_);
        } else {
            duration_ms_ = ComputeTrackDurationMs(sheet, track, stop_at_pregap);
        }
        return true;
    case Mode::None:
        break;
    }
    return false;
}

void AudioTrackSource::Close() {
    flac_.Close();
    mp3_.Close();
    ogg_.Close();
    opus_.Close();
    wav_.Close();
    tta_.Close();
    tak_.Close();
    wma_.Close();
    wv_.Close();
    wacup_.Close();
    mode_ = Mode::None;
    sample_rate_ = 0;
    channels_ = 0;
    bps_ = 16;
    bitrate_kbps_ = 0;
    duration_ms_ = 0;
    track_samples_ = 0;
    codec_name_.clear();
    audio_path_norm_.clear();
}

bool AudioTrackSource::SeekMs(int64_t track_ms, int* killswitch) {
    if (track_ms < 0) track_ms = 0;
    if (duration_ms_ > 0 && track_ms > duration_ms_) track_ms = duration_ms_;

    if (mode_ == Mode::Flac) {
        return flac_.SeekToTrackSample(MsToSamples(track_ms, sample_rate_));
    }
    if (mode_ == Mode::Mp3) {
        return mp3_.SeekToTrackSample(MsToSamples(track_ms, sample_rate_));
    }
    if (mode_ == Mode::Ogg) {
        return ogg_.SeekToTrackSample(MsToSamples(track_ms, sample_rate_));
    }
    if (mode_ == Mode::Opus) {
        return opus_.SeekToTrackSample(MsToSamples(track_ms, sample_rate_));
    }
    if (mode_ == Mode::Wav) {
        return wav_.SeekToTrackSample(MsToSamples(track_ms, sample_rate_));
    }
    if (mode_ == Mode::Tta) {
        return tta_.SeekToTrackSample(MsToSamples(track_ms, sample_rate_));
    }
    if (mode_ == Mode::Tak) {
        return tak_.SeekToTrackSample(MsToSamples(track_ms, sample_rate_));
    }
    if (mode_ == Mode::Wma) {
        return wma_.SeekToTrackSample(MsToSamples(track_ms, sample_rate_));
    }
    if (mode_ == Mode::Wv) {
        return wv_.SeekToTrackSample(MsToSamples(track_ms, sample_rate_));
    }
    if (mode_ == Mode::WacupExtended) {
        return wacup_.SeekToTrackMs(track_ms, killswitch);
    }
    return false;
}

int AudioTrackSource::ReadPcm(uint8_t* dst, size_t max_bytes, int* killswitch) {
    if (mode_ == Mode::Flac) {
        return flac_.ReadPcm(dst, max_bytes);
    }
    if (mode_ == Mode::Mp3) {
        return mp3_.ReadPcm(dst, max_bytes);
    }
    if (mode_ == Mode::Ogg) {
        return ogg_.ReadPcm(dst, max_bytes);
    }
    if (mode_ == Mode::Opus) {
        return opus_.ReadPcm(dst, max_bytes);
    }
    if (mode_ == Mode::Wav) {
        return wav_.ReadPcm(dst, max_bytes);
    }
    if (mode_ == Mode::Tta) {
        return tta_.ReadPcm(dst, max_bytes);
    }
    if (mode_ == Mode::Tak) {
        return tak_.ReadPcm(dst, max_bytes);
    }
    if (mode_ == Mode::Wma) {
        return wma_.ReadPcm(dst, max_bytes);
    }
    if (mode_ == Mode::Wv) {
        return wv_.ReadPcm(dst, max_bytes);
    }
    if (mode_ == Mode::WacupExtended) {
        return wacup_.ReadPcm(dst, max_bytes, killswitch);
    }
    return -1;
}

} // namespace cuesheet
