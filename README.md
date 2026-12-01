# CUE Sheet Input Plug-in for WACUP (`in_cuesheet.dll`)

Native **x86 (32-bit)** and **x64 (64-bit)** input plug-in for **WACUP (WinAmp Community Update Project)** adding full `.cue` sheet playback, automatic playlist expansion, metadata, seeking, and ExtendedRead support.

> Named `in_cuesheet.dll` (not `in_cue.dll`) because WACUP disables legacy `in_cue.dll` / `gen_cue.dll` in `profile.ini` by default.

## x86 vs x64 Compatibility Note

- **WACUP 32-bit (`C:\Program Files (x86)\WACUP\wacup.exe`)**: Fully supported and verified end-to-end live inside WACUP (`build\x86\in_cuesheet.dll`).
- **WACUP 64-bit (`C:\Program Files\WACUP\wacup.exe`)**: Native 64-bit DLL (`build\x64\in_cuesheet.dll`) compiles cleanly, matches x64 WACUP's `In_Module` ABI (304 bytes), and passes all unit, metadata, sample-accurate FLAC decoding (`C:\Program Files\WACUP\libflac.dll`), seeking, and playback lifecycle tests. However, **WACUP x64 Preview build `1.99.58.25694` currently refuses to load third-party plug-ins** (marks `in_cuesheet.dll` as `NOT LOADED` without invoking `LoadLibrary`/`DllMain`, even with `portable=0` and `no_plugins=0`), as documented in `C:\Program Files\WACUP\version.rtf`. Once WACUP x64 enables third-party x64 plug-in loading, `build\x64\in_cuesheet.dll` is ready to run.

## Features

- **Full `.cue` sheet parser (`src/cue_parser.cpp`)**
  - Encodings: UTF-8 (with/without BOM), UTF-16 LE/BE, and automatic ANSI (`CP_ACP`, e.g., Windows-1251 / Windows-1252) fallback.
  - Supports single-file and multi-file CUE sheets, `TITLE`, `PERFORMER`, `SONGWRITER`, `CATALOG`, `ISRC`, `PREGAP`, `POSTGAP`, `INDEX 00`/`01`, `REM GENRE`/`DATE`/`DISCID`/`COMMENT`/`DISCNUMBER`/`TOTALDISCS`/`ALBUMARTIST`/`REPLAYGAIN_*`, and skips non-AUDIO data tracks.
  - Smart source audio file resolution (handles double spaces in filenames and `.wav`-to-`.flac`/`.wv`/`.ape`/`.mp3`/etc. remapping).
- **Sample-accurate FLAC decoding (`src/flac_decoder.cpp`)**
  - Uses WACUP's bundled `libflac.dll` directly for exact sample-accurate track boundaries and seeking (16-bit and 24-bit PCM).
- **Universal format support (`src/wacup_decoder.cpp`)**
  - Automatically delegates non-FLAC CUE images (`.ape`, `.wv`, `.wav`, `.mp3`, `.tta`, `.ogg`, `.opus`, `.m4a`, `.mpc`, `.shn`, `.dsf`, etc.) to WACUP's loaded `in_*.dll` plug-ins via `winampGetExtendedRead_*`.
- **Automatic playlist expansion (`src/playlist_hook.cpp`)**
  - Opening or dropping a `.cue` file automatically expands it into individual `<path>.cue#NN.cue` virtual track entries (with full backward compatibility for legacy `cue://NN|<path>` playlists) with artist, title, and exact track durations.
  - Deduplicates the standalone source audio image file (e.g. `album.flac`) when a folder containing both `.cue` and `.flac` is dropped into WACUP.
  - Persists cleanly in `winamp.m3u8` across WACUP restarts.
- **Media Library integration (`src/ml_integration.cpp`)**
  - **Media Library -> Playlists (`ml_playlists`)**: Imports `.cue` sheets as managed UTF-8 `.m3u8` playlists (`Playlists` tree node, `playlists.xml` + `Plugins\ml\playlists\*.m3u8`) with track titles, artists, durations, and total playlist time.
  - **Media Library -> Local Library -> Audio (`ml_ll`)**: Optionally inserts all CUE tracks with full metadata (title, artist, album, album artist, year, genre, track/tracks, duration, bitrate, estimated size) into `library.dat` so CUE tracks appear and play directly from Local Library views.
  - **UI Entry Points**:
    - Media Library bottom-left **`Library`** button menu -> `Import CUE Playlist to Media Library...` / `Add CUE Tracks to Local Library...`
    - Media Library **`Playlists`** menu, Main **`File`** menu, and Playlist Editor **`File`** menu
    - Media Library **`Send to:`** menu (`Add CUE Playlist to Media Library` / `Add CUE Tracks to Local Library`)
    - Plug-in Settings dialog (`Configure`): direct `"Import CUE Playlist to Media Library..."` button plus checkboxes for `"Automatically add opened .cue to Media Library Playlists"` (enabled by default) and `"Also add CUE tracks to Local Library (Audio)"` (enabled by default).
- **Extended WACUP integration (`src/in_cuesheet.cpp`, `src/dialogs.cpp`)**
  - Exports `winampGetExtendedFileInfoW` (title, artist, album, albumartist, year, genre, track, totaltracks, length, bitrate, srate, nch, bps, replaygain).
  - Exports `winampGetExtendedRead_openW` / `getData` / `setTime` / `close` (compatible with Waveform Seeker, ReplayGain scanner, and Transcoder).
  - Configuration dialog (Preferences -> Plug-ins -> Input -> `CUE Sheet Input Plug-in v1.0` -> Configure) and `Alt+3` Track Info dialog.

## Installation

Run `.\install.bat` (or `.\install.ps1 -Arch auto|x86|x64|both`), which requests UAC elevation and copies the matching architecture DLL(s) with SHA-256 verification:

- 32-bit WACUP: `build\x86\in_cuesheet.dll` -> `C:\Program Files (x86)\WACUP\Plugins\in_cuesheet.dll`
- 64-bit WACUP: `build\x64\in_cuesheet.dll` -> `C:\Program Files\WACUP\Plugins\in_cuesheet.dll`

> Note: If you run 32-bit WACUP in **Portable Mode** (`portable=1`), enable **Preferences -> Advanced -> Portable Mode -> Allow 3rd party plug-ins**. For standard installs (`portable=0`), third-party plug-ins load automatically.

## Building & Testing

```powershell
.\build.ps1 -Arch all   # or -Arch x86 / -Arch x64
```

Outputs:
- `build\x86\in_cuesheet.dll`, `build\x86\test_cuesheet.exe`, `build\x86\test_live_wacup.exe`
- `build\x64\in_cuesheet.dll`, `build\x64\test_cuesheet.exe`, `build\x64\test_live_wacup.exe`
