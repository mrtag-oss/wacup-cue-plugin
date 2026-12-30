#pragma once

#include "cue_parser.h"

#include <windows.h>
#include <string>

namespace cuesheet {

// Command IDs used in Winamp/WACUP menus (16-bit WM_COMMAND range, collision-free).
constexpr UINT kCmdImportCueToMlPlaylist = 0xE510;
constexpr UINT kCmdAddCueToLocalLibrary  = 0xE511;

// Cross-process WM_COPYDATA dwData magic for importing a .cue path (UTF-16LE) into Media Library.
constexpr ULONG_PTR kCopyDataImportCueToMl = 0x4355454D; // 'CUEM'

// Initialize / shutdown Media Library hooks (safe to call even if Media Library loads lazily).
void InitMediaLibraryIntegration(HWND hwnd_winamp, HINSTANCE hinst);
void ShutdownMediaLibraryIntegration();

// Attempt lazy hook registration once Media Library has finished initializing.
void PollMediaLibraryReady();

// Handle WM_COMMAND / WM_COPYDATA / custom IPC messages forwarded from Winamp's main WndProc.
// Returns true if the message was handled (with result written to out_result).
bool HandleMediaLibraryWindowMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, LRESULT& out_result);

// Returns Media Library HWND if available, else nullptr.
HWND GetMediaLibraryHwnd();

// Creates a WACUP Media Library playlist (under Playlists) from a .cue file.
// Optionally also inserts all tracks into Local Library (Audio).
// If skip_if_duplicate is true and a playlist with the exact same name already exists, skips creating a duplicate.
bool ImportCuePlaylistToMediaLibrary(const std::wstring& cue_path,
                                     bool also_add_to_local_library,
                                     bool show_and_switch,
                                     bool skip_if_duplicate = false);

// Auto-imports a .cue into Media Library (skipping duplicates); if Media Library is not yet initialized
// during WACUP startup, queues it and imports automatically as soon as Media Library becomes ready.
void QueueAutoImportCueToMediaLibrary(const std::wstring& cue_path);

// Adds or updates all tracks of a parsed CUE sheet into Media Library -> Local Library.
bool AddCueTracksToLocalLibrary(const CueSheet& sheet);

// Scans Local Library for bare .cue entries (expanding them into virtual tracks) and removes
// standalone linked audio image files that duplicate CUE tracks already in Local Library.
void ReconcileMediaLibraryCueDuplicates();

// Schedules debounced UI-thread Media Library reconciliation (safe to call from any thread).
void ScheduleMediaLibraryReconcile(bool delayed_followups = true);

// Notifications from playback/metadata hooks so Media Library stays in sync between CUE and standalone formats.
void NotifyMediaLibraryFilePlayed(const wchar_t* fn);
void NotifyMediaLibraryCuePlayed(const wchar_t* cue_uri);
void NotifyMediaLibraryBareCueQueried(const wchar_t* cue_path);
void ClearPendingStandaloneAlbumSync();

// Opens a multi-select file dialog for .cue file(s) and imports them to Media Library.
// If add_to_local_lib_override >= 0, overrides GetSettings().ml_add_to_local_lib (0=false, non-zero=true).
void PromptImportCuePlaylistToMediaLibrary(HWND hwnd_parent, bool playlist_and_maybe_db, bool db_only,
                                           int add_to_local_lib_override = -1);

} // namespace cuesheet
