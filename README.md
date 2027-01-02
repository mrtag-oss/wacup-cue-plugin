# WACUP CUE Sheet Plug-in (`in_cuesheet.dll`), SQLite NDE Bridge (`nde.dll`), x64 Plug-in Loader (`gen_bigclock2.dll`), MIDI Synthesizer (`in_midisynth.dll`), TAK Decoder (`in_takdeco.dll`) & WMA Media Foundation Decoder (`in_mfwma.dll`)

**English** | [Русский](README.ru.md)

Native **x86 (32-bit)** and **x64 (64-bit)** components for **WACUP (WinAmp Community Update Project)**:
1. **`in_cuesheet.dll`** — full `.cue` sheet input plug-in with native sample-accurate decoders (FLAC, WavPack, MP3, Ogg Vorbis, Opus, WAV, TTA1, TAK, WMA + universal WACUP plug-in fallback), gapless playback, automatic playlist expansion, standalone cross-format album deduplication & Playlist Editor auto-sync, and Media Library integration.
2. **`nde.dll`** — drop-in **SQLite 3.54.1**-backed replacement for WACUP's Nullsoft Database Engine (`nde.dll`), with full 75-ordinal ABI compatibility, NDE query compiler, and automatic one-time migration from existing `.dat`/`.idx` (`NDETABLE` v1 / `NDETBLv2`) databases.
3. **`gen_bigclock2.dll` (x64)** — zero-patch **third-party x64 plug-in loader** for 64-bit WACUP builds, enabling native 64-bit third-party `in_*.dll`, `gen_*.dll`, `out_*.dll`, and `ml_*.dll` plug-ins along with automatic file-type registration in Open file(s) and Media Library.
4. **`in_midisynth.dll` (x86 & x64)** — standalone hybrid MIDI input plug-in supporting `.mid`, `.midi`, `.rmi`, `.rmid`, `.kar`, and `.smf` with an embedded **TinySoundFont** software PCM synthesizer (any `.sf2` SoundFont or automatic built-in Windows `gm.dls` Roland GS bank + stereo reverb), optional **System Windows MIDI Out (`winmm.dll`)** backend, `ExtendedRead` support, and native Configure / `Alt+3` Track Info dialogs.
5. **`in_takdeco.dll` (x86 & x64)** — standalone Unicode `.tak` (Tom's lossless Audio Kompressor) input plug-in built against **TAK 2.3.3 SDK** (`tak_deco_lib.dll`), supporting 8/16/24-bit & multichannel PCM, sample-accurate seeking, full UTF-8 **APEv2** metadata reading & atomic tag editing, ReplayGain, `ExtendedRead` (16/24-bit int & 32-bit float), Media Library integration on both x86 and x64, and native Configure / `Alt+3` Track Info & Tag Editor dialogs.
6. **`in_mfwma.dll` (x86 & x64)** — standalone Windows Media Audio (`.wma`) input plug-in powered by native **Windows Media Foundation** (`mfplat.dll` + `mfreadwrite.dll`), replacing DirectShow (`in_what.dll` / `quartz.dll`, which hits a `0xC0000409` CFG crash on both x64 and x86) with fast pure-C++ ASF header/tag parsing (Standard, Pro 24-bit/surround, Lossless, Voice), Shell `IPropertyStore` tag editing, `ExtendedRead` (16/24-bit int & 32-bit float), and native Configure / `Alt+3` dialogs.
7. **`gen_wacupfix.dll` (x86 & x64)** — standalone General Purpose bug-fix plug-in for stock WACUP runtime bugs (independently toggleable in Preferences): Media Library navigation tree freeze (`SkinnedTreeCtrl` orphaned `TVN_ITEMEXPANDINGW` redraw lock), stalled untitled Playlist Editor entries (`Winamp.dll` stale scan cursor / lock contention), and Media Library auto-add delayed/dropped plays & missing immediate UI view refresh (`ml_ll.dll` / `Winamp.dll`).

> Named `in_cuesheet.dll` (not `in_cue.dll`) because WACUP disables legacy `in_cue.dll` / `gen_cue.dll` in `profile.ini` by default.

## Quick Install (`WACUP_Plugins_Setup.exe`)

Download the standalone **`WACUP_Plugins_Setup.exe`** GUI installer from **[GitHub Releases](https://github.com/mrtag-oss/wacup-cue-plugin/releases/latest)** (zero dependencies; embeds all 15 compressed x86 & x64 DLLs with SHA-256 verification, PE/ABI checks, RU/EN interface, NTFS overwrite protection, built-in GitHub Releases self-update, and drag-and-drop `SafeUpdate` for `WACUP_Preview_*.exe`):
- Double-click **`WACUP_Plugins_Setup.exe`** to select x86 / x64 WACUP folders and components, install/update, restore after a WACUP update, unlock, or uninstall cleanly.
- **Built-in installer auto-update**: checks GitHub Releases automatically in the background on startup (silently skipped when offline) and via the **Check Updates** button — downloads the new `.exe` over HTTPS (`WinHTTP`), verifies its **SHA-256** against the GitHub Release digest, replaces itself atomically in-place, and restarts automatically.
- Drag-and-drop any `WACUP_Preview_*.exe` onto `WACUP_Plugins_Setup.exe` (or into its open window) to run **Safe Update** automatically.
- Headless CLI mode is also supported (`--install`, `--uninstall`, `--restore`, `--lock`, `--unlock`, `--status`, `--safe-update <exe>`, `--check-update`, `--self-update`, `--no-update-check`, `--components cue,nde,loader,midi,tak,wma,fix`, `--arch x86|x64|both`, `--silent`).

> **Note:** When using experimental components (`nde.dll` or x64 `gen_bigclock2.dll`), please disable WACUP's Crash Reporter so third-party crash reports are not sent to the WACUP developer.

## x86 vs x64 Support

- **WACUP 32-bit (`C:\Program Files (x86)\WACUP\wacup.exe`)**: Fully supported and verified end-to-end live inside WACUP (`build\x86\in_cuesheet.dll`, `build\x86\nde.dll`).
- **WACUP 64-bit (`C:\Program Files\WACUP\wacup.exe`)**: Fully supported and verified end-to-end live inside 64-bit WACUP via the x64 3rd-Party Plug-in Loader (`build\x64\gen_bigclock2.dll`, `build\x64\in_cuesheet.dll`, `build\x64\nde.dll`), matching WACUP x64's exact binary ABI (`In_Module` 304 bytes with merged `Pause(int)` and UTF-16LE `FileExtensions`, `itemRecordW` 192 bytes, and `IPC_GETWND(4)` Media Library integration).

---

## 1. CUE Sheet Input Plug-in (`in_cuesheet.dll`)

### Features
- **Full `.cue` sheet parser (`src/cue_parser.cpp`)**
  - Encodings: UTF-8 (with/without BOM), UTF-16 LE/BE, and automatic ANSI (`CP_ACP`, e.g., Windows-1251 / Windows-1252) fallback.
  - Supports single-file and multi-file CUE sheets, `TITLE`, `PERFORMER`, `SONGWRITER`, `CATALOG`, `ISRC`, `PREGAP`, `POSTGAP`, `INDEX 00`/`01`, `REM GENRE`/`DATE`/`DISCID`/`COMMENT`/`DISCNUMBER`/`TOTALDISCS`/`ALBUMARTIST`/`REPLAYGAIN_*`, and skips non-AUDIO data tracks.
  - Smart source audio file resolution (handles double spaces in filenames and `.wav`-to-`.flac`/`.wv`/`.ape`/`.mp3`/etc. remapping).
- **Native sample-accurate WavPack decoding (`src/wv_decoder.cpp` + `third_party/wavpack/`)**
  - Statically linked **libwavpack 5.8.1** with Unicode `CreateFileW` reader callbacks, sample-exact `WavpackSeekSample64`, clean PCM output (bypassing `in_wv.dll`'s soft-clipper and seeking jitter), and support for lossless, hybrid (`.wvc`), 32-bit float, and DSD/PCM modes (both x86 and x64).
- **Sample-accurate FLAC decoding (`src/flac_decoder.cpp`)**
  - Uses WACUP's bundled `libflac.dll` directly for exact sample-accurate track boundaries and seeking (16-bit and 24-bit PCM).
- **Sample-accurate MP3/MP2/MP1 decoding (`src/mp3_decoder.cpp`)**
  - Uses WACUP's bundled `mpg123.dll` directly (both x86 and x64) with Unicode `CreateFileW` callbacks, LAME gapless handling, and full frame-table scanning (`mpg123_scan`) for sample-accurate track boundaries and seeking on CBR/ABR/VBR MP3 images.
- **Sample-accurate Ogg Vorbis decoding (`src/ogg_decoder.cpp`)**
  - Uses WACUP's bundled `libvorbis.dll` directly (both x86 and x64) with Unicode `CreateFileW` callbacks (`ov_open_callbacks`) and sample-exact `ov_pcm_seek`.
- **Sample-accurate Ogg Opus decoding (`src/opus_decoder.cpp`)**
  - Uses WACUP's bundled `libopus.dll` directly (both x86 and x64) with full RFC 7845 `OggS` / `OpusHead` / `OpusTags` parsing, `pre_skip` and EOS end-trimming, `output_gain`, binary-search `OggS` page seeking with 80 ms Opus pre-roll, and multistream (>2 ch) support.
- **Sample-accurate PCM/IEEE-float WAV decoding (`src/wav_decoder.cpp`)**
  - Direct zero-dependency decoding and instant `< 1 ms` sample-exact seeking for 8/16/24/32-bit PCM, 32/64-bit IEEE float, `WAVE_FORMAT_EXTENSIBLE`, and RF64 WAV images (both x86 and x64), falling back to `in_wave.dll` for compressed WAV codecs.
- **Sample-accurate TTA1 (True Audio) decoding (`src/tta_decoder.cpp`)**
  - Native zero-dependency TTA1 decoder (8/16/24-bit, mono/stereo/multi-channel, optional ID3v2 skip, CRC-32 verified) using TTA1's frame seek table for instant sample-exact track boundaries and seeking (both x86 and x64).
- **Sample-accurate TAK decoding (`src/tak_decoder.cpp`)**
  - Dynamically loads Thomas Becker's official `tak_deco_lib.dll` (both x86 and x64, staged in `build\{x86,x64}\tak_deco_lib.dll` and installed automatically alongside `in_cuesheet.dll` by `install.bat` / `install.ps1`).
- **Native Windows Media Audio decoding (`src/wma_decoder.cpp`) & universal fallback (`src/wacup_decoder.cpp`)**
  - Delegates remaining formats (`.ape`, `.m4a`/`.mp4` AAC & ALAC, `.mpc`, `.shn`, `.dsf`/`.dsd`, etc.) to WACUP's loaded `in_*.dll` plug-ins via `winampGetExtendedRead_*`.
- **Automatic playlist expansion & cross-format deduplication (`src/playlist_hook.cpp`)**
  - Opening or dropping a `.cue` file expands it into `<path>.cue#NN.cue` virtual track entries (preserving backward compatibility with legacy `cue://NN|<path>` playlists).
  - Deduplicates standalone source audio image files when a folder containing both `.cue` and audio image is dropped, and automatically replaces previous format tracks of the same album inside the same playlist without creating duplicates.
- **Media Library integration & album synchronization (`src/ml_integration.cpp`, `src/album_sync.h`)**
  - **Media Library -> Playlists (`ml_playlists`)**: Imports `.cue` sheets as managed UTF-8 `.m3u8` playlists.
  - **Media Library -> Local Library -> Audio (`ml_ll`)**: Inserts CUE tracks with full metadata into `library.dat` and removes duplicate source-image entries so albums are not doubled in Local Library.
  - **Standalone cross-format deduplication & Playlist Editor auto-sync**: Automatically deduplicates standalone tracks of the same album across different formats (e.g., FLAC/MP3/WAV) keeping the most recently played version, recovers dropped `ml_ll` play-adds when `autoaddplays` is enabled, and keeps the Playlist Editor synchronized with all unique album tracks without interrupting playback (both configurable in the plug-in's Configure dialog).
- **Gapless playback & ExtendedRead (`src/in_cuesheet.cpp`, `src/dialogs.cpp`)**
  - True sample-accurate gapless continuation across contiguous tracks of the same image (no decoder reopen, no seek, no `outMod` reset).
  - Exports `winampGetExtendedFileInfoW`, `winampGetExtendedRead_openW` / `openW_float`, Configure dialog, and `Alt+3` Track Info dialog.

### Installing `in_cuesheet.dll`

Run `.\install.bat` (or `.\install.ps1 -Arch auto|x86|x64|both`):
- 32-bit WACUP: `build\x86\in_cuesheet.dll` (+ `tak_deco_lib.dll`) -> `C:\Program Files (x86)\WACUP\Plugins\`
- 64-bit WACUP: `build\x64\in_cuesheet.dll` (+ `tak_deco_lib.dll`) -> `C:\Program Files\WACUP\Plugins\`

> Note: In **Portable Mode** (`portable=1`), enable **Preferences -> Advanced -> Portable Mode -> Allow 3rd party plug-ins**.

---

## 2. Drop-in SQLite NDE Bridge (`nde.dll`)

Replaces WACUP's legacy flat-file NDE engine (`nde.dll`) with an embedded **SQLite 3.54.1** backend (`nde_sqlite/` + `third_party/sqlite/`):

- **Full ABI parity**: All 75 WACUP ordinals and 19 named exports, shared `winamp.dll` heap for `ndestring` / `itemRecordW` (`@181..@183`), zero external runtime DLLs.
- **Full NDE Query Engine**: Compiles NDE filter expressions (`AND`/`OR`/`&`/`|`, `NOT`/`!`, `=`/`!=`/`<`/`<=`/`>`/`>=`, `HAS`/`NOTHAS`/`BEGINS`/`ENDS`/`LIKE`/`BEGINSLIKE`, `ISEMPTY`/`ISNOTEMPTY`, `extension`, `$year`, `MM:SS`, relative/absolute `[...]` dates) to parameterized SQLite SQL with covering B-tree indexes (`COLLATE NOCASE`) and full Unicode case folding (`NDE_NOCASE`).
- **Standard SQLite 3 storage**: Each `.dat` table (`library.dat`, `history.dat`, etc.) is a genuine SQLite 3 database in WAL mode containing `nde_columns`, `nde_indexes`, `nde_records`, and a human-readable SQL view `nde_view` that opens cleanly in DB Browser for SQLite, `sqlite3`, or Python (`PRAGMA integrity_check = ok`).
- **Automatic migration & safety backup**: On first open of an existing NDE v1 (`NDETABLE`) or WACUP gzip-compressed v2 (`NDETBLv2`) table, automatically backs up the originals as `*.nde_bak` and migrates all columns, indexes, and records into SQLite.
- **Optional diagnostics**: Set environment variable `WACUP_NDE_LOG=<path>` to log database opens, migrations, and SQL errors.

### Installing / Rolling back `nde.dll`

Close WACUP completely, then run:
```powershell
.\install_nde.bat            # Backs up original nde.dll -> nde.orig.dll and installs SQLite nde.dll
.\install_nde.bat -Restore   # Restores original nde.dll from nde.orig.dll
```

> **After updating WACUP:** The WACUP updater overwrites `nde.dll` with the stock version. Use `.\protect_wacup.bat` (see Section 7 below) to lock and auto-restore your plug-ins around updates, or re-run `.\install_nde.bat` before launching the updated WACUP if your `library.dat` / `history.dat` databases have already been migrated to SQLite.

---

## 3. WACUP x64 3rd-Party Plug-in Loader (`gen_bigclock2.dll`)

Enables loading **native 64-bit third-party plug-ins** (`in_*.dll`, `gen_*.dll`, `out_*.dll`, `ml_*.dll`) in 64-bit WACUP without modifying or patching `wacup.exe` or `Winamp.dll` (`dsp_*.dll` and `vis_*.dll` already scan natively):

- **Zero-patch startup slot**: Ships as `Plugins\gen_bigclock2.dll`, an unused built-in General Purpose slot in `Winamp.dll` x64 that WACUP loads automatically at startup (and skips automatically in Safe Mode).
- **Update-proof dynamic resolution (`x64_loader/pe_inspector.h`)**: Locates `Winamp.dll`'s 4 native single-plugin loaders (`LoadSingleInputPlugin`, `LoadSingleGenPlugin`, `LoadSingleOutPlugin`, `LoadSingleMlPlugin`) and `GetInModulesVector` dynamically in memory via PE `.rdata`/`.text`/`.pdata` scanning — zero hardcoded RVAs.
- **Safe pre-load PE32+ inspection**: Inspects candidate DLLs read-only before calling `LoadLibrary` — cleanly skips stock WACUP DLLs, 32-bit x86 DLLs (no error dialogs), helper DLLs without Winamp exports, and corrupt binaries.
- **Full file-type registration (`x64_loader/x64_plugin_loader.cpp`)**:
  - Automatically converts classic narrow ANSI `In_Module::FileExtensions` to UTF-16LE (which WACUP x64 unconditionally requires in Open file(s), `IPC_GET_EXTLISTW`, folder scans, drag-and-drop, and Preferences -> File Types).
  - Promotes loaded third-party input plug-ins to the front of `in_modules` so their formats appear both in **All supported types** and in the **Open file(s)** format dropdown.
- **Built-in Configuration UI**: Open **Preferences -> Plug-ins -> General Purpose -> x64 3rd-Party Plug-in Loader -> Configure** to toggle categories, view detected DLLs and registered file types, disable specific plug-ins, or click **Scan & Load Now** to load newly dropped x64 plug-ins without restarting WACUP.

### Installing / Uninstalling `gen_bigclock2.dll`

Close WACUP completely, then run:
```powershell
.\install_x64_loader.bat            # Installs build\x64\gen_bigclock2.dll -> C:\Program Files\WACUP\Plugins\
.\install_x64_loader.bat -Uninstall # Removes gen_bigclock2.dll
```

> **Note:** 32-bit (x86) plug-ins cannot run inside a 64-bit process and are safely skipped. In **Portable Mode** (`portable=1` in `paths.ini`), set `no_plugins=0` under `[Winamp]` in `winamp.ini` (standard installs under `C:\Program Files\WACUP` work out of the box). After updating 64-bit WACUP, the installer may overwrite an existing `Plugins\gen_bigclock2.dll` with a stock copy of `gen_bigclock.dll` — use `.\protect_wacup.bat` (Section 7) or re-run `.\install_x64_loader.bat` (dynamic symbol resolution handles shifted `Winamp.dll` offsets automatically).

---

## 4. Standalone MIDI Synthesizer Input Plug-in (`in_midisynth.dll`)

Native **x86** and **x64** MIDI input plug-in (`midi_plugin/` + MIT-licensed `third_party/tsf/tsf.h`), completely independent of `in_cuesheet.dll`:

- **Supported formats (`midi_plugin/midi_parser.cpp`)**: Standard MIDI Files (SMF Format 0/1/2: `.mid`, `.midi`, `.kar`, `.smf`) and RIFF MIDI (`.rmi`, `.rmid`) with multi-track tempo maps, SMPTE/PPQN timing, SysEx (GM/GM2/GS/XG resets & master volume), RIFF `INFO` tags, and Karaoke `@T` / Lyrics metadata.
- **Hybrid dual-engine synthesis**:
  - **Software PCM Synthesizer (default — `midi_plugin/synth_engine.cpp` + `midi_plugin/dls_loader.cpp`)**: Renders stereo PCM directly through WACUP's output plug-in (`outMod`) for full WACUP EQ, volume/pan, DSP, Waveform Seeker, spectrum/oscilloscope visualizations, and Format Converter support. Supports any `.sf2` SoundFont 2 bank, includes a native in-memory **DLS -> SF2 converter** that automatically loads Windows' built-in `gm.dls` (235 Roland GS presets + drum kits) with zero setup, plus toggleable stereo Schroeder reverb and soft limiter.
  - **System Windows MIDI Out (`midi_plugin/winmm_midi.cpp`)**: Optional `winmm.dll` playback routing directly to Microsoft MIDI Mapper, Microsoft GS Wavetable Synth, CoolSoft VirtualMIDISynth, or any external/virtual MIDI Out port, with volume scaling and state-accurate pause/seek.
- **State-accurate seeking, ExtendedRead & Media Library auto-add (`midi_plugin/in_midisynth.cpp`, `midi_plugin/midi_dialogs.cpp`)**: Replays Program Change, Bank Select, CC, Pitch Bend, and SysEx state up to any seek target; exports `winampGetExtendedFileInfoW` and `winampGetExtendedRead_openW`/`openW_float` (always PCM-rendered even when playback uses WinMM); automatically registers all queued MIDI tracks in the current Playlist Editor into Local Library (`ml_ll`, toggleable in Configure) so whole MIDI folders/albums appear in Media Library immediately; includes native Win32 Configure and `Alt+3` Track Info dialogs.

### Installing / Uninstalling `in_midisynth.dll`

Close WACUP completely, then run:
```powershell
.\install_midi.bat            # Installs x86 & x64 in_midisynth.dll; disables legacy x86 in_midi.dll -> in_midi.dll.off
.\install_midi.bat -Uninstall # Removes in_midisynth.dll and restores x86 in_midi.dll
```

> **Note:** On 64-bit WACUP, make sure `gen_bigclock2.dll` (`.\install_x64_loader.bat`) is installed so WACUP loads third-party x64 plug-ins and automatically prioritizes `in_midisynth.dll` ahead of AdPlug (`in_addanotherplug.dll`).

---

## 5. Standalone TAK Lossless Audio Decoder Plug-in (`in_takdeco.dll`)

Native **x86** and **x64** Unicode `.tak` input plug-in (`tak_plugin/`) backed by Thomas Becker's official **TAK 2.3.3 SDK** (`tak_deco_lib.dll`), completely independent of `in_cuesheet.dll`:

- **Full TAK 2.3.3 lossless decoding (`tak_plugin/tak_api.cpp`, `tak_plugin/tak_player.cpp`)**: Full Win32 Unicode (`CreateFileW`) stream I/O interface (supports Cyrillic/Unicode paths), 8/16/24-bit mono/stereo/multichannel PCM, sample-accurate seeking, automatic 24-bit output mode with safe 16-bit fallback when the active `outMod` rejects 24-bit, 24->16-bit visualization downconversion (`SAAddPCMData`/`VSAAddPCMData`), live frame bitrate readout, and configurable damaged-frame skipping / CPU SIMD optimizations.
- **Full UTF-8 APEv2 metadata & atomic tag editor (`tak_plugin/apev2_tag.cpp`, `tak_plugin/tak_dialogs.cpp`)**: Reads APEv2 tags via the official `tak_SSD_GetAPEv2Tag` API with `Track`/`Disc` `N/Total` splitting, ReplayGain fields, and `lossless=1` / `samplerate` / `bitrate` / `formatinformation` reporting; exports `winampGetExtendedFileInfoW`, `winampSetExtendedFileInfoW`, and `winampWriteExtendedFileInfo` (with full WACUP x64 `In_Module::wacup_flags` support) for native Media Library scanning and in-place atomic APEv2 tag editing (preserving untouched/binary items such as cover art), plus native Win32 Configure and `Alt+3` Track Info & APEv2 Tag Editor dialogs.
- **ExtendedRead (`tak_plugin/in_takdeco.cpp`)**: Exports `winampGetExtendedRead_openW`, `winampGetExtendedRead_openW_float` (32-bit IEEE float), `_getData`, `_setTime`, and `_close` for Waveform Seeker, ReplayGain Scanner, and Format Converter.

### Installing / Uninstalling `in_takdeco.dll`

Close WACUP completely, then run:
```powershell
.\install_tak.bat            # Installs x86 & x64 in_takdeco.dll + tak_deco_lib.dll; disables legacy x86 in_tak.dll -> in_tak.dll.off
.\install_tak.bat -Uninstall # Removes in_takdeco.dll and restores legacy x86 in_tak.dll
```

> **Note:** On 64-bit WACUP, make sure `gen_bigclock2.dll` (`.\install_x64_loader.bat`) is installed so 64-bit WACUP loads third-party x64 input plug-ins.

---

## 6. Standalone WMA Media Foundation Decoder Plug-in (`in_mfwma.dll`)

Native **x86** and **x64** `.wma` input plug-in (`wma_plugin/`) backed by **Windows Media Foundation**, completely avoiding DirectShow / `quartz.dll`:

- **Media Foundation decoding (`wma_plugin/wma_mf_decoder.cpp`)**: Supports WMA Standard, WMA Pro (24-bit & multichannel with optional stereo downmix / automatic fallback), WMA Lossless (`lossless=1`, 16/24-bit PCM), and WMA Voice, with sample-accurate ASF keyframe pre-roll seeking and strict single-thread COM isolation.
- **Fast native ASF parser & Shell tag editor (`wma_plugin/asf_tag.cpp`, `wma_plugin/wma_dialogs.cpp`)**: Parses ASF File Properties, Stream Properties, Content Description, Extended Content Description, and Header Extension Metadata/Metadata Library objects (including `WM/Picture` cover art and ReplayGain) in `< 0.1 ms` per file without spinning up COM/MF during Media Library scans; edits standard WMA tags via Windows Shell `IPropertyStore` (`winampSetExtendedFileInfoW` / `winampWriteExtendedFileInfo` + `Alt+3` dialog).
- **Automatic priority over `in_what.dll` & `ExtendedRead` (`wma_plugin/in_mfwma.cpp`)**: Loaded and promoted ahead of WACUP x64's built-in `in_what.dll` by `gen_bigclock2.dll` (leaving `in_what.dll` intact for video formats); exports 64-bit `intptr_t*` `winampGetExtendedRead_openW` and `_openW_float`.

### Installing / Uninstalling `in_mfwma.dll`

Close WACUP completely, then run:
```powershell
.\install_wma.bat            # Installs x86 & x64 in_mfwma.dll -> WACUP\Plugins\
.\install_wma.bat -Uninstall # Removes in_mfwma.dll
```

> **Note:** On 64-bit WACUP, requires `gen_bigclock2.dll` (`.\install_x64_loader.bat`). On 32-bit WACUP, `in_mfwma.dll` sorts alphabetically ahead of `in_what.dll` and takes priority for `.wma` automatically.

---

## 7. Standalone WACUP Bug Fixes Plug-in (`gen_wacupfix.dll`)

Native **x86** and **x64** General Purpose plug-in (`wacup_fixes/gen_wacupfix.cpp`) that isolates runtime workarounds for stock WACUP bugs into a dedicated DLL (works with or without `in_cuesheet.dll`, and exposes per-fix toggles + live counters in *Preferences → Plug-ins → General Purpose → Configure*):

- **Media Library Navigation Tree Freeze Fix (`fix_ml_tree_freeze`)**: Balances orphaned `SkinnedTreeCtrl::LockRedraw()` calls when `COMCTL32!TV_Expand` aborts after `TVN_ITEMEXPANDINGW` without sending `TVN_ITEMEXPANDEDW`, preventing the left navigation tree (`SysTreeView32`) from staying permanently invisible/unclickable until restart.
- **Stalled Untitled Playlist Entries Fix (`fix_playlist_titles`)**: Detects visible playlist entries stuck displaying raw file paths due to `Winamp.dll`'s stale background scan cursor or `TryEnterCriticalSection` skips (while respecting `riol=2`), and wakes scanning via targeted `IPC_REFRESHPLCACHE`.
- **Media Library Auto-Add & Immediate UI Refresh Fix (`fix_ml_autoadd`)**: Forces an immediate Local Library view refresh when `ml_ll.dll` adds a newly played track while another album/artist sub-filter is selected, canonicalizes ANSI 8.3 short paths (`IPC_PLAYING_FILE` vs `IPC_PLAYING_FILEW`), and recovers dropped `Winamp.dll` track-switch play-adds via `ML_IPC_DB_ADDORUPDATEFILEW` + `ML_IPC_DB_UPDATEITEMW` (`playcount=1`, `lastplay=now`, preserving all metadata/artwork while respecting `autoaddplays=0` and explicit `ML_IPC_DB_REMOVEITEMW` removals).

### Installing / Uninstalling `gen_wacupfix.dll`

Close WACUP completely, then run:
```powershell
.\install_wacupfix.bat            # Installs x86 & x64 gen_wacupfix.dll -> WACUP\Plugins\
.\install_wacupfix.bat -Uninstall # Removes gen_wacupfix.dll
```

> **Note:** On 64-bit WACUP, requires `gen_bigclock2.dll` (`.\install_x64_loader.bat`).

---

## 8. Update Overwrite Protection (`protect_wacup.bat`)

Two-layer protection (`protect_wacup.bat`, `protect_wacup.ps1`, `wacup_guard_common.ps1`) that prevents WACUP preview/release updates from silently replacing `nde.dll`, `Plugins\gen_bigclock2.dll` (x64), `in_cuesheet.dll`, `in_midisynth.dll`, `in_takdeco.dll`, `tak_deco_lib.dll`, `in_mfwma.dll`, or `gen_wacupfix.dll` across both x86 and x64 installations:

- **Layer 1 — Locale-safe NTFS Write/Delete Lock**: Applies a Deny-Write/Delete ACE on universal SID `*S-1-1-0` (works on any Windows language) while keeping `Read & Execute` and `ChangePermissions` intact so WACUP runs normally and installers/unlocking never get stuck.
- **Layer 2 — Golden Backup Vault & ABI-Verified Restore**: Stores verified copies and SHA-256 hashes in `%ProgramData%\WACUP_PluginGuard\{x86,x64}\` (`manifest.json` + `guard.log`). When restoring after an update (including `MoveFileEx`-based reinstalls), automatically verifies the updated `Winamp.dll` x64 ABI via `build\x64\test_x64_loader.exe`, checks new stock `nde.dll` PE export counts, archives the updated stock `nde.dll` -> `nde.orig.dll`, restores all protected DLLs, re-disables recreated legacy x86 `in_midi.dll` / `in_tak.dll` -> `.off`, and re-locks everything.
- **Seamless installer integration**: All six `install*.bat` / `install*.ps1` scripts automatically unlock locked target DLLs before copying, update the vault snapshot, and re-apply the NTFS lock afterward.

### Usage

```powershell
.\protect_wacup.bat                                  # Interactive menu
.\protect_wacup.bat -Lock                            # Snapshot vault + lock protected DLLs (x86 & x64)
.\protect_wacup.bat -Status                          # Read-only status, hashes & x64 Winamp.dll ABI check
.\protect_wacup.bat -Restore                         # ABI-checked restore + archive stock nde.dll -> nde.orig.dll + re-lock
.\protect_wacup.bat -Unlock                          # Remove NTFS locks (for manual uninstall/maintenance)
.\protect_wacup.bat -InstallerPath <WACUP_Setup.exe> # SafeUpdate: unlock -> run installer -> verify ABI -> restore -> re-lock
.\protect_wacup.bat -InstallTask                     # Optional: register hidden Logon Auto-Guard scheduled task
.\protect_wacup.bat -RemoveTask                      # Remove Logon Auto-Guard scheduled task
```

> **Tip:** You can also **drag-and-drop** any `WACUP_Preview_*.exe` installer directly onto `protect_wacup.bat` to run `SafeUpdate` automatically.

---

## Building & Testing

Set `WACUP_TOOLCHAIN_DIR` (or pass `-GxxX86Path` / `-GxxX64Path` for MinGW/w64devkit `g++.exe`):

```powershell
# Build CUE Sheet plug-in (x86 & x64) + unit/live tests
.\build.ps1 -Arch all

# Build SQLite NDE bridge (x86 & x64) + standalone NDE test suite
.\build_nde.ps1 -Arch all

# Build WACUP x64 3rd-Party Plug-in Loader + unit tests
.\build_x64_loader.ps1

# Build standalone MIDI Synthesizer plug-in (x86 & x64) + unit/ABI tests
.\build_midi.ps1 -Arch all

# Build standalone TAK Lossless Audio Decoder plug-in (x86 & x64) + unit/ABI tests
.\build_tak.ps1 -Arch all

# Build standalone WMA Media Foundation Decoder plug-in (x86 & x64) + unit/ABI tests
.\build_wma.ps1 -Arch all

# Build standalone WACUP Bug Fixes plug-in (x86 & x64) + unit/ABI tests
.\build_wacupfix.ps1 -Arch all

# Pack all 15 x86/x64 binaries into standalone GUI/CLI WACUP_Plugins_Setup.exe
.\build_installer.ps1
```

Outputs:
- `WACUP_Plugins_Setup.exe` (standalone single-file GUI & CLI installer with all 15 compressed x86/x64 DLLs)
- `build\{x86,x64}\in_cuesheet.dll`, `tak_deco_lib.dll`, `test_cuesheet.exe`, `test_live_wacup.exe`
- `build\{x86,x64}\nde.dll`, `test_nde_sqlite.exe`
- `build\x64\gen_bigclock2.dll`, `test_x64_loader.exe`
- `build\{x86,x64}\in_midisynth.dll`, `test_midisynth.exe`
- `build\{x86,x64}\in_takdeco.dll`, `tak_deco_lib.dll`, `test_takdeco.exe`
- `build\{x86,x64}\in_mfwma.dll`, `test_mfwma.exe`
- `build\{x86,x64}\gen_wacupfix.dll`, `test_wacupfix.exe`
