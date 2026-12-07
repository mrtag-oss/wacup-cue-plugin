#pragma once

#include "tak_player.h"
#include "tak_settings.h"

#include <windows.h>

#include <string>

namespace takplugin {

void ShowConfigDialog(HWND hwnd_parent, HINSTANCE hinst);
void ShowAboutDialog(HWND hwnd_parent);

// Shows TAK technical stream details and editable APEv2 tags.
// Returns INFOBOX_EDITED (0) if tags were saved, INFOBOX_UNCHANGED (1) otherwise.
int ShowTrackInfoDialog(HWND hwnd_parent, HINSTANCE hinst, const std::wstring& path, const TakFileInfo& info);

}  // namespace takplugin
