#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace albumart {

struct ArtImageInfo {
    std::wstring ext;   // lowercase extension without dot: L"jpg", L"png", L"bmp", L"gif", L"webp"
    uint32_t width = 0;
    uint32_t height = 0;

    bool IsValid() const { return !ext.empty(); }
    bool IsNearSquare() const {
        if (width == 0 || height == 0) return true; // unknown dimensions: don't penalize
        double ratio = static_cast<double>(width) / static_cast<double>(height);
        return ratio >= 0.65 && ratio <= 1.55;
    }
};

// Maximum image payload we will read into memory (32 MiB).
constexpr size_t kMaxArtworkBytes = 32u * 1024u * 1024u;

// Detects image format (JPEG/PNG/BMP/GIF/WebP) from magic bytes and parses pixel dimensions.
bool DetectImageFormatAndSize(const uint8_t* data, size_t len, ArtImageInfo& out);

// Fast header-only probe of an image file on disk (reads at most 64 KiB).
bool ProbeImageFileHeader(const std::wstring& path, ArtImageInfo& out);

// Reads an entire image file (up to kMaxArtworkBytes) and validates its format.
bool LoadImageFile(const std::wstring& path, std::vector<uint8_t>& out_bytes, ArtImageInfo& out_info);

// Extracts embedded front cover art from an audio file:
// FLAC (PICTURE), MP3/TTA/WAV (ID3v2 APIC/PIC), TAK/WV/APE/MPC (APEv2 Cover Art),
// Ogg Vorbis/Opus (METADATA_BLOCK_PICTURE), MP4/M4A (covr), WMA/ASF (WM/Picture).
bool ExtractEmbeddedArtwork(const std::wstring& audio_path,
                            std::vector<uint8_t>& out_bytes,
                            ArtImageInfo& out_info);

// Computes WACUP's Plugins\artcache filename stem: lowercase hex SHA-1 of UTF-16LE(artist + album).
std::wstring ComputeWacupArtCacheHash(const std::wstring& artist, const std::wstring& album);

// Looks up an already-cached cover image in <ini_dir>\Plugins\artcache\<sha1>.{jpg,jpeg,png,webp,bmp}.
// Skips 0-byte negative cache markers and validates the image header.
bool FindInWacupArtCache(const std::wstring& ini_dir,
                         const std::wstring& artist,
                         const std::wstring& album_artist,
                         const std::wstring& album,
                         std::wstring& out_path,
                         ArtImageInfo* out_info = nullptr);

// Searches the immediate directory `dir` for standard cover art files (folder/cover/front/<stem>/<album>/etc.).
bool FindFolderCoverImage(const std::wstring& dir,
                          const std::wstring& file_stem,
                          const std::wstring& album_title,
                          std::wstring& out_path,
                          ArtImageInfo* out_info = nullptr);

// Searches known artwork subdirectories (Cover, Covers, Artwork, Art, Scans, Booklet, etc.) inside `dir`.
// - `out_front_path`: strong front-cover candidate (Tier A, e.g. Cover\front.jpg or Cover\image01.jpg, near-square).
// - `out_fallback_path`: best remaining scan (Tier C, e.g. Covers\booklet 1-40.png > CD.png > back.png).
void FindSubfolderCoverImages(const std::wstring& dir,
                              const std::wstring& album_title,
                              std::wstring& out_front_path,
                              ArtImageInfo* out_front_info,
                              std::wstring& out_fallback_path,
                              ArtImageInfo* out_fallback_info);

// Resolves the best cover art for a standalone audio file (e.g. .tak / .wma):
// 1) Embedded artwork inside `audio_path`
// 2) Same-folder standard cover image
// 3) Dedicated artwork subfolder strong front cover (Tier A)
// 4) WACUP Plugins\artcache existing entry (Tier B, read-only)
// 5) Dedicated artwork subfolder fallback scan (Tier C)
bool ResolveStandaloneAudioAlbumArt(const std::wstring& audio_path,
                                    const std::wstring& ini_dir,
                                    const std::wstring& artist,
                                    const std::wstring& album_artist,
                                    const std::wstring& album,
                                    std::vector<uint8_t>& out_bytes,
                                    ArtImageInfo& out_info);

} // namespace albumart
