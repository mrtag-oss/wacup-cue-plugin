#pragma once

#include <windows.h>
#include <string>

namespace cuesheet {

struct PluginSettings {
    bool auto_expand = true;
    bool remove_dup_audio = true;
    bool stop_at_pregap = false;
};

PluginSettings& GetSettings();
void LoadSettings(HWND hwnd_winamp);
void SaveSettings(HWND hwnd_winamp);

void ShowConfigDialog(HWND hwnd_parent, HWND hwnd_winamp);
void ShowAboutDialog(HWND hwnd_parent);
void ShowTrackInfoDialog(HWND hwnd_parent, const wchar_t* filename);

} // namespace cuesheet
