#pragma once

#include "midi_parser.h"
#include "midi_settings.h"

#include <windows.h>

#include <string>

namespace midisynth {

void ShowConfigDialog(HWND hwnd_parent, HINSTANCE hinst);
void ShowAboutDialog(HWND hwnd_parent);
int ShowTrackInfoDialog(HWND hwnd_parent, HINSTANCE hinst, const std::wstring& file_path,
                        const MidiSongInfo& info);

}  // namespace midisynth
