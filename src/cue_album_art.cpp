#include "cue_album_art.h"

#include "debug_log.h"
#include "wasabi_albumart.h"

#include <chrono>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

namespace cuesheet {

namespace {

enum class ArtSourceKind {
    None = 0,
    EmbeddedAudio,
    ImageFile
};

struct CueArtCacheEntry {
    ArtSourceKind kind = ArtSourceKind::None;
    std::wstring path; // audio file path (if EmbeddedAudio) or image path (if ImageFile)
    albumart::ArtImageInfo info;
    ULONGLONG tick_ms = 0;
};

constexpr ULONGLONG kArtCacheTtlMs = 30000ULL;
constexpr size_t kMaxArtCacheEntries = 256;

std::mutex g_art_cache_mtx;
std::unordered_map<std::wstring, CueArtCacheEntry> g_art_cache;

std::mutex g_ini_mtx;
std::wstring g_cached_ini_dir;
HWND g_cached_hwnd_winamp = nullptr;

std::wstring GetDirPart(const std::wstring& path) {
    size_t sl = path.find_last_of(L"\\/");
    if (sl == std::wstring::npos) return L"";
    return path.substr(0, sl);
}

std::wstring GetStemPart(const std::wstring& path) {
    size_t sl = path.find_last_of(L"\\/");
    std::wstring name = (sl == std::wstring::npos) ? path : path.substr(sl + 1);
    size_t dot = name.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) name.resize(dot);
    return name;
}

// Resolves and caches the artwork source for a CUE sheet (also optionally loads bytes if `out_bytes != nullptr`).
bool ResolveCueArtworkSource(const CueSheet& sheet,
                             const CueTrack* track,
                             const std::wstring& ini_dir,
                             CueArtCacheEntry& out_entry,
                             std::vector<uint8_t>* out_bytes) {
    out_entry = CueArtCacheEntry{};
    if (out_bytes) out_bytes->clear();

    const CueTrack* ref_track = track ? track : (!sheet.tracks.empty() ? &sheet.tracks.front() : nullptr);
    const std::wstring audio_file = ref_track ? ref_track->audio_file
                                              : (!sheet.files.empty() ? sheet.files.front() : L"");

    std::wstring key = NormalizePathForCompare(sheet.cue_path);
    if (sheet.files.size() > 1 && track != nullptr && !audio_file.empty()) {
        key += L'|';
        key += NormalizePathForCompare(audio_file);
    }

    const uint64_t now = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());

    bool cache_hit = false;
    {
        std::lock_guard<std::mutex> lock(g_art_cache_mtx);
        auto it = g_art_cache.find(key);
        if (it != g_art_cache.end() &&
            (now <= it->second.tick_ms || (now - it->second.tick_ms) < kArtCacheTtlMs)) {
            out_entry = it->second;
            cache_hit = true;
        }
    }

    if (cache_hit) {
        if (out_entry.kind == ArtSourceKind::None) {
            return false;
        }
        if (!out_bytes) {
            return true;
        }
        bool loaded = false;
        if (out_entry.kind == ArtSourceKind::EmbeddedAudio) {
            loaded = albumart::ExtractEmbeddedArtwork(out_entry.path, *out_bytes, out_entry.info);
        } else if (out_entry.kind == ArtSourceKind::ImageFile) {
            loaded = albumart::LoadImageFile(out_entry.path, *out_bytes, out_entry.info);
        }
        if (loaded) {
            return true;
        }
        // Cached source vanished or changed; erase only if untouched and fall through to re-resolve.
        {
            std::lock_guard<std::mutex> lock(g_art_cache_mtx);
            auto it = g_art_cache.find(key);
            if (it != g_art_cache.end() &&
                it->second.tick_ms == out_entry.tick_ms &&
                it->second.path == out_entry.path) {
                g_art_cache.erase(it);
            }
        }
        out_entry = CueArtCacheEntry{};
        out_bytes->clear();
    }

    auto store_cache = [&](const CueArtCacheEntry& entry) {
        std::lock_guard<std::mutex> lock(g_art_cache_mtx);
        if (g_art_cache.size() >= kMaxArtCacheEntries) {
            g_art_cache.clear();
        }
        g_art_cache[key] = entry;
    };

    // 1. Embedded artwork inside underlying audio file(s)
    if (track != nullptr) {
        if (!audio_file.empty()) {
            std::vector<uint8_t> embedded;
            albumart::ArtImageInfo info;
            if (albumart::ExtractEmbeddedArtwork(audio_file, embedded, info)) {
                out_entry.kind = ArtSourceKind::EmbeddedAudio;
                out_entry.path = audio_file;
                out_entry.info = info;
                out_entry.tick_ms = now;
                store_cache(out_entry);
                if (out_bytes) *out_bytes = std::move(embedded);
                return true;
            }
        }
    } else {
        std::unordered_set<std::wstring> probed_files;
        auto try_probe_file = [&](const std::wstring& cand_file) -> bool {
            if (cand_file.empty()) return false;
            if (!probed_files.insert(NormalizePathForCompare(cand_file)).second) return false;
            std::vector<uint8_t> embedded;
            albumart::ArtImageInfo info;
            if (albumart::ExtractEmbeddedArtwork(cand_file, embedded, info)) {
                out_entry.kind = ArtSourceKind::EmbeddedAudio;
                out_entry.path = cand_file;
                out_entry.info = info;
                out_entry.tick_ms = now;
                store_cache(out_entry);
                if (out_bytes) *out_bytes = std::move(embedded);
                return true;
            }
            return false;
        };
        for (const auto& f : sheet.files) {
            if (try_probe_file(f)) return true;
        }
        for (const auto& tr : sheet.tracks) {
            if (try_probe_file(tr.audio_file)) return true;
        }
    }

    const std::wstring cue_dir = GetDirPart(sheet.cue_path);
    const std::wstring cue_stem = GetStemPart(sheet.cue_path);
    const std::wstring audio_dir = GetDirPart(audio_file);
    const std::wstring audio_stem = GetStemPart(audio_file);

    // 2. Same-folder cover image (CUE directory, then audio directory if different)
    std::wstring img_path;
    albumart::ArtImageInfo info;
    if (albumart::FindFolderCoverImage(cue_dir, cue_stem, sheet.title, img_path, &info)) {
        if (!out_bytes || albumart::LoadImageFile(img_path, *out_bytes, info)) {
            out_entry.kind = ArtSourceKind::ImageFile;
            out_entry.path = img_path;
            out_entry.info = info;
            out_entry.tick_ms = now;
            store_cache(out_entry);
            return true;
        }
    }
    if (!audio_dir.empty() && NormalizePathForCompare(audio_dir) != NormalizePathForCompare(cue_dir)) {
        if (albumart::FindFolderCoverImage(audio_dir, audio_stem, sheet.title, img_path, &info)) {
            if (!out_bytes || albumart::LoadImageFile(img_path, *out_bytes, info)) {
                out_entry.kind = ArtSourceKind::ImageFile;
                out_entry.path = img_path;
                out_entry.info = info;
                out_entry.tick_ms = now;
                store_cache(out_entry);
                return true;
            }
        }
    }

    // 3. Dedicated artwork subfolder strong front cover (Tier A, e.g. Cover\image01.jpg)
    std::wstring sub_front, sub_fallback;
    albumart::ArtImageInfo sub_front_info, sub_fallback_info;
    albumart::FindSubfolderCoverImages(cue_dir, sheet.title,
                                       sub_front, &sub_front_info,
                                       sub_fallback, &sub_fallback_info);
    if (!sub_front.empty()) {
        if (!out_bytes || albumart::LoadImageFile(sub_front, *out_bytes, sub_front_info)) {
            out_entry.kind = ArtSourceKind::ImageFile;
            out_entry.path = sub_front;
            out_entry.info = sub_front_info;
            out_entry.tick_ms = now;
            store_cache(out_entry);
            return true;
        }
    }

    // 4. Existing WACUP Plugins\artcache entry (Tier B, read-only)
    const std::wstring effective_ini = !ini_dir.empty() ? ini_dir : GetWacupIniDirectoryForArt();
    if (!effective_ini.empty() && !sheet.title.empty()) {
        const std::wstring track_artist = (ref_track && !ref_track->performer.empty())
                                              ? ref_track->performer
                                              : sheet.performer;
        const std::wstring alb_artist = !sheet.album_artist.empty() ? sheet.album_artist : sheet.performer;
        std::wstring cache_path;
        albumart::ArtImageInfo cache_info;
        if (albumart::FindInWacupArtCache(effective_ini, track_artist, alb_artist, sheet.title,
                                          cache_path, &cache_info)) {
            if (!out_bytes || albumart::LoadImageFile(cache_path, *out_bytes, cache_info)) {
                out_entry.kind = ArtSourceKind::ImageFile;
                out_entry.path = cache_path;
                out_entry.info = cache_info;
                out_entry.tick_ms = now;
                store_cache(out_entry);
                return true;
            }
        }
    }

    // 5. Dedicated artwork subfolder fallback scan (Tier C, e.g. Covers\booklet 1-40.png)
    if (!sub_fallback.empty()) {
        if (!out_bytes || albumart::LoadImageFile(sub_fallback, *out_bytes, sub_fallback_info)) {
            out_entry.kind = ArtSourceKind::ImageFile;
            out_entry.path = sub_fallback;
            out_entry.info = sub_fallback_info;
            out_entry.tick_ms = now;
            store_cache(out_entry);
            return true;
        }
    }

    out_entry.kind = ArtSourceKind::None;
    out_entry.tick_ms = now;
    store_cache(out_entry);
    return false;
}

bool CueProviderIsMine(const wchar_t* filename) {
    return filename && filename[0] && IsAnyCueInput(filename);
}

bool CueProviderGetArt(const wchar_t* filename,
                       const wchar_t* /*type*/,
                       std::vector<uint8_t>& out_bytes,
                       std::wstring& out_ext) {
    std::wstring cue_path;
    int trk_num = 0;
    bool is_virt = false;
    if (!ParseCueUri(filename, cue_path, trk_num, is_virt) || cue_path.empty()) {
        return false;
    }

    auto sheet = GetCachedCueSheet(cue_path);
    if (!sheet || sheet->tracks.empty()) {
        return false;
    }

    const CueTrack* track = (is_virt && trk_num > 0) ? sheet->FindTrack(trk_num) : &sheet->tracks.front();
    if (!track) track = &sheet->tracks.front();

    albumart::ArtImageInfo info;
    if (!ResolveCueAlbumArt(*sheet, track, GetWacupIniDirectoryForArt(), out_bytes, info)) {
        return false;
    }
    out_ext = info.ext;
    DebugLog(L"CueAlbumArtProvider: served %zu bytes (%ls %ux%u) for '%ls'",
             out_bytes.size(), info.ext.c_str(), info.width, info.height, filename);
    return true;
}

// Unique Wasabi service factory GUID for in_cuesheet.dll album art provider:
// {6E7B94C2-3A51-4D8E-9C1F-52A84B6E10C3}
const GUID kCueAlbumArtProviderGuid = {
    0x6e7b94c2, 0x3a51, 0x4d8e, {0x9c, 0x1f, 0x52, 0xa8, 0x4b, 0x6e, 0x10, 0xc3}
};

albumart::WasabiAlbumArtHost g_cue_art_host(
    kCueAlbumArtProviderGuid,
    "CUE Sheet Album Art Provider",
    &CueProviderIsMine,
    &CueProviderGetArt);

} // namespace

std::wstring GetWacupIniDirectoryForArt(HWND hwnd_winamp) {
    {
        std::lock_guard<std::mutex> lock(g_ini_mtx);
        if (!g_cached_ini_dir.empty()) {
            return g_cached_ini_dir;
        }
    }

    // Only issue SendMessageW when explicitly called with a main HWND on the UI thread;
    // background worker threads (ml_ll album art loader) strictly read g_cached_ini_dir.
    if (hwnd_winamp && IsWindow(hwnd_winamp)) {
        const wchar_t* dir = reinterpret_cast<const wchar_t*>(
            SendMessageW(hwnd_winamp, WM_WA_IPC, 0, IPC_GETINIDIRECTORYW));
        if (dir && dir[0]) {
            std::wstring s(dir);
            while (!s.empty() && (s.back() == L'\\' || s.back() == L'/')) s.pop_back();
            std::lock_guard<std::mutex> lock(g_ini_mtx);
            g_cached_ini_dir = s;
            return s;
        }
    }
    return L"";
}

bool ResolveCueAlbumArt(const CueSheet& sheet,
                        const CueTrack* track,
                        const std::wstring& ini_dir,
                        std::vector<uint8_t>& out_bytes,
                        albumart::ArtImageInfo& out_info) {
    CueArtCacheEntry entry;
    if (!ResolveCueArtworkSource(sheet, track, ini_dir, entry, &out_bytes)) {
        out_bytes.clear();
        out_info = albumart::ArtImageInfo{};
        return false;
    }
    out_info = entry.info;
    return !out_bytes.empty();
}

bool HasCueAlbumArt(const CueSheet& sheet,
                    const std::wstring& ini_dir,
                    albumart::ArtImageInfo* out_info) {
    CueArtCacheEntry entry;
    if (!ResolveCueArtworkSource(sheet, nullptr, ini_dir, entry, nullptr)) {
        return false;
    }
    if (out_info) *out_info = entry.info;
    return true;
}

void ClearCueAlbumArtCache() {
    std::lock_guard<std::mutex> lock(g_art_cache_mtx);
    g_art_cache.clear();
}

bool InitCueAlbumArtProvider(HWND hwnd_winamp, void* service_hint) {
    {
        std::lock_guard<std::mutex> lock(g_ini_mtx);
        if (hwnd_winamp) g_cached_hwnd_winamp = hwnd_winamp;
    }
    GetWacupIniDirectoryForArt(hwnd_winamp);
    bool ok = g_cue_art_host.Register(hwnd_winamp, service_hint);
    DebugLog(L"InitCueAlbumArtProvider(hwnd=0x%p, svc=0x%p) -> %d",
             hwnd_winamp, service_hint, ok ? 1 : 0);
    return ok;
}

void ShutdownCueAlbumArtProvider() {
    g_cue_art_host.Shutdown();
    ClearCueAlbumArtCache();
    std::lock_guard<std::mutex> lock(g_ini_mtx);
    g_cached_ini_dir.clear();
    g_cached_hwnd_winamp = nullptr;
}

} // namespace cuesheet
