#pragma once

#include <windows.h>

namespace cuesheet {

void InstallPlaylistHook(HWND hwnd_winamp);
void UninstallPlaylistHook();

// Schedules asynchronous playlist expansion on Winamp's UI thread.
// If auto_play is true, playback will start on the first expanded track of the current cue.
void ScheduleCuePlaylistExpansion(bool auto_play);

// Returns true if the given bare .cue path is currently present in Winamp's playlist.
bool IsFileInWinampPlaylist(const wchar_t* path);

} // namespace cuesheet
