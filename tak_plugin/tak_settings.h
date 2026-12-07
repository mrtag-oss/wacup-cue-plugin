#pragma once

#include <string>

namespace takplugin {

enum class OutputBpsMode : int {
    Auto = 0,       // Match WACUP 24-bit output setting (16-bit for <=16-bit sources, 24-bit when allowed)
    Force16 = 1,    // Always output 16-bit signed PCM
    Prefer24 = 2    // Output 24-bit for 24-bit sources (falls back to 16-bit if outMod rejects 24-bit)
};

struct TakPluginSettings {
    OutputBpsMode output_bps = OutputBpsMode::Auto;
    bool buffer_input = true;
    bool live_frame_bitrate = true;
    bool skip_damaged_frames = false;  // false = mute damaged frames (preserves timeline), true = skip
    bool use_cpu_optimizations = true;
};

TakPluginSettings GetPluginSettings();
void SetPluginSettings(const TakPluginSettings& s);
std::wstring GetSettingsIniPath();

}  // namespace takplugin
