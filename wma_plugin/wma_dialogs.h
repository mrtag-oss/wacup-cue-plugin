#pragma once

#include "wma_mf_decoder.h"
#include "wma_settings.h"

#include <windows.h>

#include <string>

namespace wmaplugin {

void ShowConfigDialog(HWND hwndParent, HINSTANCE hinst);
void ShowAboutDialog(HWND hwndParent);
int ShowTrackInfoDialog(HWND hwndParent, HINSTANCE hinst, const std::wstring& path, const WmaFileInfo& info);

}  // namespace wmaplugin
