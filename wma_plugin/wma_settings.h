#pragma once

namespace wmaplugin {

enum class OutputBpsMode : int {
    Auto = 0,       // Match WACUP 16/24-bit preference for 24-bit WMA Pro/Lossless sources
    Force16 = 1,    // Always output 16-bit PCM
    Prefer24 = 2    // Prefer 24-bit PCM when source is 24-bit (fallback to 16-bit if outMod rejects)
};

struct WmaPluginSettings {
    OutputBpsMode output_bps = OutputBpsMode::Auto;
    bool downmix_to_stereo = false;
};

WmaPluginSettings GetPluginSettings();
void SetPluginSettings(const WmaPluginSettings& s);

}  // namespace wmaplugin
