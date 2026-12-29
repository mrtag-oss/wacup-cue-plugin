#pragma once

#include "album_art_core.h"
#include "cue_parser.h"

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace cuesheet {

// Resolves cover art bytes & format for a CUE sheet/track:
// 1) Embedded artwork inside track->audio_file (FLAC/ID3v2/APEv2/Ogg/MP4/ASF)
// 2) Same-folder cover image (folder/cover/front/<cue_stem>/<album>/etc.)
// 3) Artwork subfolder strong front cover (Tier A, e.g. Cover\image01.jpg)
// 4) Existing WACUP Plugins\artcache\<SHA1(UTF16LE(artist+album))> entry (Tier B, read-only)
// 5) Artwork subfolder fallback scan (Tier C, e.g. Covers\booklet 1-40.png)
bool ResolveCueAlbumArt(const CueSheet& sheet,
                        const CueTrack* track,
                        const std::wstring& ini_dir,
                        std::vector<uint8_t>& out_bytes,
                        albumart::ArtImageInfo& out_info);

// Fast cached check of whether cover art exists for a CUE sheet (avoids reading multi-MB files).
bool HasCueAlbumArt(const CueSheet& sheet,
                    const std::wstring& ini_dir,
                    albumart::ArtImageInfo* out_info = nullptr);

// Clears internal CUE artwork resolution cache.
void ClearCueAlbumArtCache();

// Registers / deregisters CUE svc_albumArtProvider with WACUP's Wasabi api_service.
bool InitCueAlbumArtProvider(HWND hwnd_winamp, void* service_hint);
void ShutdownCueAlbumArtProvider();

// Resolves WACUP's INI directory (e.g. %APPDATA%\WACUP) for artcache lookups.
std::wstring GetWacupIniDirectoryForArt(HWND hwnd_winamp = nullptr);

} // namespace cuesheet
