#pragma once

#include <windows.h>

#include <string>
#include <vector>

namespace cuesheet {

struct AlbumSyncTrack {
    std::wstring filename;
    std::wstring filename_norm;
    std::wstring display_title;
    int length_sec = -1;
};

void InstallPlaylistHook(HWND hwnd_winamp);
void UninstallPlaylistHook();

// Schedules asynchronous playlist expansion on Winamp's UI thread.
// If auto_play is true, playback will start on the first expanded track of the current cue.
void ScheduleCuePlaylistExpansion(bool auto_play);

// Returns true if the given path is currently present in Winamp's playlist.
bool IsFileInWinampPlaylist(const wchar_t* path);

// Returns true if ANY bare or virtual .cue entry currently in Winamp's Playlist Editor
// references audio_path (or matches the same album slot as audio_path's companion .cue).
bool IsCueForAudioFileInPlaylist(const std::wstring& audio_path);

// Removes superseded duplicate track paths from Playlist Editor and, when appropriate,
// populates/orders the current album's tracks from Local Library without interrupting playback.
void SyncPlaylistEditorWithAlbum(const std::vector<std::wstring>& removed_dup_norms,
                                 const std::wstring& playing_norm,
                                 const std::vector<AlbumSyncTrack>& album_tracks,
                                 bool allow_album_populate,
                                 bool removed_any_dup_in_ml);

} // namespace cuesheet
