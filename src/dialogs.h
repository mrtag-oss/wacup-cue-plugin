#pragma once

#include <windows.h>
#include <cstdint>
#include <string>

namespace cuesheet {

struct PluginSettings {
    bool auto_expand = true;
    bool remove_dup_audio = true;
    bool stop_at_pregap = false;
    bool ml_auto_add_playlist = true;
    bool ml_add_to_local_lib = true;
    bool dedup_album_tracks = true;
    bool sync_album_playlist = true;
    uint32_t cue_codepage = 0;  // 0 = Auto-detect, 1 = System ANSI, or explicit CP (1251, 1252, 866, 20866, 932, 936...)
};

PluginSettings& GetSettings();
void LoadSettings(HWND hwnd_winamp);
void SaveSettings(HWND hwnd_winamp);

void ShowConfigDialog(HWND hwnd_parent, HWND hwnd_winamp);
void ShowAboutDialog(HWND hwnd_parent);
void ShowTrackInfoDialog(HWND hwnd_parent, const wchar_t* filename);

} // namespace cuesheet
