#pragma once

#include "cue_parser.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cwctype>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cuesheet {

struct LibraryTrackMeta {
    std::wstring filename;
    std::wstring filename_norm;
    std::wstring title;
    std::wstring album;
    std::wstring artist;
    std::wstring albumartist;
    int track = -1;
    int disc = -1;
    int length = -1;
    int type = 0;
    int hasartwork = -1;
    int64_t lastplay = 0;
    int64_t lastupd = 0;
    int64_t filetime = 0;
    size_t original_index = 0;
};

struct StandaloneDedupResult {
    std::vector<std::wstring> filenames_to_remove;
    std::vector<std::wstring> norms_to_remove;
    std::unordered_set<std::wstring> removed_norm_set;
};

inline std::wstring NormalizeMetaForCompare(const std::wstring& s) {
    if (s.empty()) return L"";
    std::wstring cleaned;
    cleaned.reserve(s.size());
    bool prev_space = true;
    for (wchar_t ch : s) {
        switch (ch) {
            case L'\u2018':
            case L'\u2019':
            case L'\u201A':
            case L'\u2032':
                ch = L'\'';
                break;
            case L'\u201C':
            case L'\u201D':
            case L'\u201E':
            case L'\u2033':
                ch = L'"';
                break;
            case L'\u2013':
            case L'\u2014':
            case L'\u2212':
                ch = L'-';
                break;
            case L'\u00A0':
                ch = L' ';
                break;
            default:
                break;
        }
        if (iswspace(ch)) {
            if (!prev_space) {
                cleaned.push_back(L' ');
                prev_space = true;
            }
        } else {
            cleaned.push_back(ch);
            prev_space = false;
        }
    }
    while (!cleaned.empty() && cleaned.back() == L' ') {
        cleaned.pop_back();
    }
    return ToLowerUnicodeW(cleaned);
}

inline bool IsLocalAudioTrackRecord(const LibraryTrackMeta& rec) {
    if (rec.type != 0) return false;
    if (rec.filename.empty()) return false;
    if (IsAnyCueInput(rec.filename.c_str())) return false;
    if (rec.filename.find(L"://") != std::wstring::npos) return false;
    return true;
}

inline bool IsVariousArtistLabel(const std::wstring& norm_artist) {
    return norm_artist == L"various artists" || norm_artist == L"various" || norm_artist == L"va" ||
           norm_artist == L"v.a." || norm_artist == L"v/a";
}

inline bool AreSameAlbumGroup(const LibraryTrackMeta& a, const LibraryTrackMeta& b) {
    std::wstring alb_a = NormalizeMetaForCompare(StripFormatDisambiguationSuffix(a.album));
    std::wstring alb_b = NormalizeMetaForCompare(StripFormatDisambiguationSuffix(b.album));
    if (alb_a.empty() || alb_a != alb_b) {
        return false;
    }

    std::wstring aa_a = NormalizeMetaForCompare(a.albumartist);
    std::wstring aa_b = NormalizeMetaForCompare(b.albumartist);
    std::wstring ar_a = NormalizeMetaForCompare(a.artist);
    std::wstring ar_b = NormalizeMetaForCompare(b.artist);

    if (!aa_a.empty() && !aa_b.empty()) {
        if (aa_a == aa_b) return true;
        return (!ar_a.empty() && ar_a == ar_b);
    }
    if (!aa_a.empty() || !aa_b.empty()) {
        const std::wstring& aa = aa_a.empty() ? aa_b : aa_a;
        const std::wstring& other_ar = aa_a.empty() ? ar_a : ar_b;
        if (IsVariousArtistLabel(aa)) return true;
        if (!other_ar.empty() && other_ar == aa) return true;
        if (!ar_a.empty() && ar_a == ar_b) return true;
        return false;
    }
    // Neither has albumartist: require matching artist (or both empty) so unrelated "Greatest Hits" albums stay separate.
    return ar_a == ar_b;
}

inline bool AreSameStandaloneTrackSlot(const LibraryTrackMeta& a, const LibraryTrackMeta& b) {
    if (!IsLocalAudioTrackRecord(a) || !IsLocalAudioTrackRecord(b)) {
        return false;
    }
    const std::wstring norm_a = a.filename_norm.empty() ? NormalizePathForCompare(a.filename) : a.filename_norm;
    const std::wstring norm_b = b.filename_norm.empty() ? NormalizePathForCompare(b.filename) : b.filename_norm;
    if (norm_a.empty() || norm_b.empty() || norm_a == norm_b) {
        return false;
    }

    if (!AreSameAlbumGroup(a, b)) {
        return false;
    }

    // Keep distinct discs separate (e.g. Disc 1 Track 1 vs Disc 2 Track 1).
    if (a.disc > 0 && b.disc > 0 && a.disc != b.disc) {
        return false;
    }

    std::wstring t_a = NormalizeMetaForCompare(a.title);
    std::wstring t_b = NormalizeMetaForCompare(b.title);
    if (t_a.empty() || t_a != t_b) {
        return false;
    }

    std::wstring ar_a = NormalizeMetaForCompare(a.artist);
    std::wstring ar_b = NormalizeMetaForCompare(b.artist);
    if (!ar_a.empty() && !ar_b.empty() && ar_a != ar_b) {
        return false;
    }

    if (a.track > 0 && b.track > 0) {
        if (a.track != b.track) {
            return false;
        }
        // Guard against colliding a single-file full-album image carrying a track tag (e.g. 57 min)
        // with an individual split track of the same album/track/title (e.g. 2 min).
        if (a.length > 0 && b.length > 0) {
            int min_len = std::min(a.length, b.length);
            int diff = std::abs(a.length - b.length);
            int tol = std::max(15, min_len / 5);
            if (diff > tol) {
                return false;
            }
        }
        return true;
    }

    // If track number is missing on at least one side, only match across different formats with matching duration.
    std::wstring ext_a = GetFileExtensionLower(a.filename);
    std::wstring ext_b = GetFileExtensionLower(b.filename);
    if (ext_a.empty() || ext_b.empty() || ext_a == ext_b) {
        return false;
    }
    if (a.length > 0 && b.length > 0 && std::abs(a.length - b.length) <= 3) {
        return true;
    }
    return false;
}

inline bool IsBetterDuplicateWinner(const LibraryTrackMeta& candidate, const LibraryTrackMeta& current,
                                    const std::wstring& preferred_norm) {
    if (!preferred_norm.empty()) {
        bool cand_pref = (candidate.filename_norm == preferred_norm);
        bool cur_pref = (current.filename_norm == preferred_norm);
        if (cand_pref != cur_pref) {
            return cand_pref;
        }
    }
    int64_t lp_c = (candidate.lastplay > 0) ? candidate.lastplay : 0;
    int64_t lp_cur = (current.lastplay > 0) ? current.lastplay : 0;
    if (lp_c != lp_cur) return lp_c > lp_cur;

    int64_t lu_c = (candidate.lastupd > 0) ? candidate.lastupd : 0;
    int64_t lu_cur = (current.lastupd > 0) ? current.lastupd : 0;
    if (lu_c != lu_cur) return lu_c > lu_cur;

    int64_t ft_c = (candidate.filetime > 0) ? candidate.filetime : 0;
    int64_t ft_cur = (current.filetime > 0) ? current.filetime : 0;
    if (ft_c != ft_cur) return ft_c > ft_cur;

    return candidate.original_index > current.original_index;
}

inline StandaloneDedupResult FindDuplicateStandaloneTracksToRemove(const std::vector<LibraryTrackMeta>& records,
                                                                   const std::wstring& preferred_norm) {
    StandaloneDedupResult res;
    if (records.size() < 2) {
        return res;
    }

    // Pre-bucket by (normalized album, normalized title) so lookup is O(N) even for large libraries.
    std::unordered_map<std::wstring, std::vector<size_t>> buckets;
    for (size_t i = 0; i < records.size(); ++i) {
        const auto& r = records[i];
        if (!IsLocalAudioTrackRecord(r)) continue;
        std::wstring alb = NormalizeMetaForCompare(StripFormatDisambiguationSuffix(r.album));
        std::wstring ttl = NormalizeMetaForCompare(r.title);
        if (alb.empty() || ttl.empty()) continue;
        std::wstring key;
        key.reserve(alb.size() + 1 + ttl.size());
        key.append(alb);
        key.push_back(L'\x1F');
        key.append(ttl);
        buckets[key].push_back(i);
    }

    for (const auto& kv : buckets) {
        const auto& idxs = kv.second;
        if (idxs.size() < 2) continue;

        std::vector<bool> visited(idxs.size(), false);
        for (size_t i = 0; i < idxs.size(); ++i) {
            if (visited[i]) continue;
            visited[i] = true;
            std::vector<size_t> cluster;
            cluster.push_back(idxs[i]);
            for (size_t j = i + 1; j < idxs.size(); ++j) {
                if (visited[j]) continue;
                bool matches_any = false;
                for (size_t ci : cluster) {
                    if (AreSameStandaloneTrackSlot(records[ci], records[idxs[j]])) {
                        matches_any = true;
                        break;
                    }
                }
                if (matches_any) {
                    visited[j] = true;
                    cluster.push_back(idxs[j]);
                }
            }
            if (cluster.size() < 2) continue;

            size_t winner = cluster[0];
            for (size_t k = 1; k < cluster.size(); ++k) {
                if (IsBetterDuplicateWinner(records[cluster[k]], records[winner], preferred_norm)) {
                    winner = cluster[k];
                }
            }
            for (size_t ci : cluster) {
                if (ci == winner) continue;
                const auto& dup = records[ci];
                if (res.removed_norm_set.insert(dup.filename_norm).second) {
                    res.filenames_to_remove.push_back(dup.filename);
                    res.norms_to_remove.push_back(dup.filename_norm);
                }
            }
        }
    }

    return res;
}

inline int NaturalCompareW(const std::wstring& a, const std::wstring& b) {
    size_t i = 0, j = 0;
    while (i < a.size() && j < b.size()) {
        bool da = (a[i] >= L'0' && a[i] <= L'9');
        bool db = (b[j] >= L'0' && b[j] <= L'9');
        if (da && db) {
            size_t i0 = i, j0 = j;
            while (i < a.size() && a[i] == L'0') ++i;
            while (j < b.size() && b[j] == L'0') ++j;
            size_t i1 = i, j1 = j;
            while (i < a.size() && a[i] >= L'0' && a[i] <= L'9') ++i;
            while (j < b.size() && b[j] >= L'0' && b[j] <= L'9') ++j;
            size_t len_a = i - i1;
            size_t len_b = j - j1;
            if (len_a != len_b) return (len_a < len_b) ? -1 : 1;
            for (size_t k = 0; k < len_a; ++k) {
                if (a[i1 + k] != b[j1 + k]) return (a[i1 + k] < b[j1 + k]) ? -1 : 1;
            }
            // Equal numeric value: shorter leading-zero run first for strict weak ordering
            size_t full_a = i - i0;
            size_t full_b = j - j0;
            if (full_a != full_b) return (full_a < full_b) ? -1 : 1;
        } else {
            if (a[i] != b[j]) return (a[i] < b[j]) ? -1 : 1;
            ++i;
            ++j;
        }
    }
    if (i < a.size()) return 1;
    if (j < b.size()) return -1;
    return 0;
}

inline std::vector<LibraryTrackMeta> CollectSortedAlbumTracks(const std::vector<LibraryTrackMeta>& records,
                                                              const LibraryTrackMeta& anchor,
                                                              const std::unordered_set<std::wstring>& excluded_norms) {
    std::vector<LibraryTrackMeta> out;
    if (anchor.filename_norm.empty()) {
        return out;
    }
    std::wstring anchor_alb = NormalizeMetaForCompare(StripFormatDisambiguationSuffix(anchor.album));
    if (anchor_alb.empty()) {
        return out;
    }

    std::unordered_set<std::wstring> seen;
    const bool anchor_is_cue = IsAnyCueInput(anchor.filename.c_str());
    for (const auto& r : records) {
        if (r.type != 0 || r.filename.empty() || r.filename_norm.empty()) continue;
        if (excluded_norms.count(r.filename_norm) > 0) continue;
        if (IsBareCueFile(r.filename.c_str())) continue;
        if (!anchor_is_cue && IsAnyCueInput(r.filename.c_str())) continue;
        if (r.filename_norm == anchor.filename_norm || AreSameAlbumGroup(r, anchor)) {
            if (seen.insert(r.filename_norm).second) {
                out.push_back(r);
            }
        }
    }

    std::sort(out.begin(), out.end(), [](const LibraryTrackMeta& a, const LibraryTrackMeta& b) {
        int da = (a.disc > 0) ? a.disc : 1;
        int db = (b.disc > 0) ? b.disc : 1;
        if (da != db) return da < db;

        int ta = (a.track > 0) ? a.track : 999999;
        int tb = (b.track > 0) ? b.track : 999999;
        if (ta != tb) return ta < tb;

        std::wstring na = NormalizeMetaForCompare(a.title);
        std::wstring nb = NormalizeMetaForCompare(b.title);
        int ncmp = NaturalCompareW(na, nb);
        if (ncmp != 0) return ncmp < 0;

        return NaturalCompareW(a.filename_norm, b.filename_norm) < 0;
    });
    return out;
}

inline std::wstring FormatLibraryTrackDisplayTitle(const LibraryTrackMeta& rec) {
    if (!rec.artist.empty() && !rec.title.empty()) {
        return rec.artist + L" - " + rec.title;
    }
    if (!rec.title.empty()) {
        return rec.title;
    }
    std::wstring fname = GetFileNameOfPath(rec.filename);
    size_t dot = fname.find_last_of(L'.');
    if (dot != std::wstring::npos && dot > 0) {
        fname.resize(dot);
    }
    return fname;
}

} // namespace cuesheet
