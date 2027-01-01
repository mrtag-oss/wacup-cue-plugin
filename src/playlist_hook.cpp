#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0601
#endif

#include "playlist_hook.h"
#include "audio_source.h"
#include "cue_parser.h"
#include "debug_log.h"
#include "dialogs.h"
#include "ml_integration.h"

#include "../sdk/Winamp/ipc_pe.h"
#include "../sdk/Winamp/wa_ipc.h"
#include "../sdk/Winamp/wa_msgids.h"

#include <commctrl.h>
#include <atomic>
#include <climits>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace cuesheet {

namespace {

constexpr UINT WM_APP_EXPAND_CUE = WM_APP + 0x4355;
constexpr UINT_PTR kTimerPollMl = 0x4355;
constexpr UINT_PTR kTimerHealUntitledPl = 0x4356;
constexpr UINT_PTR kWinampSubclassId = 0x43554550u;

std::atomic<HWND> g_hwnd_winamp{nullptr};
bool g_winamp_subclassed = false;
std::atomic<bool> g_expand_posted{false};
std::atomic<bool> g_autoplay_requested{false};
bool g_expanding = false;
int g_ml_poll_ticks = 0;
int g_heal_last_missing = -1;
int g_heal_last_total = -1;
int g_heal_progress_ticks = 0;
int g_heal_attempts = 0;
std::wstring g_last_playing_filew_norm;
ULONGLONG g_last_playing_filew_tick = 0;

HWND GetPlaylistEditorWnd() {
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (!hwnd_wa || !IsWindow(hwnd_wa)) return nullptr;
    HWND pe = reinterpret_cast<HWND>(SendMessageW(hwnd_wa, WM_WA_IPC, IPC_GETWND_PE, IPC_GETWND));
    if (IsWindow(pe)) return pe;
    return FindWindowW(L"Winamp PE", nullptr);
}

int GetReadInfoOnLoadMode(HWND hwnd_wa) {
    if (!hwnd_wa || !IsWindow(hwnd_wa)) return 4;
    const wchar_t* ini = reinterpret_cast<const wchar_t*>(
        SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETINIFILEW));
    if (!ini || !ini[0]) return 4;
    // Winamp.dll default is 4 (read on display/background); 2 = read only on play.
    return static_cast<int>(GetPrivateProfileIntW(L"Winamp", L"riol", 4, ini));
}

void ResetPlaylistUntitledHealState() {
    g_heal_last_missing = -1;
    g_heal_last_total = -1;
    g_heal_progress_ticks = 0;
    g_heal_attempts = 0;
}

void SchedulePlaylistUntitledHeal(HWND hwnd_wa) {
    if (!hwnd_wa || !IsWindow(hwnd_wa)) return;
    ResetPlaylistUntitledHealState();
    SetTimer(hwnd_wa, kTimerHealUntitledPl, 250, nullptr);
}

// Workaround for stock WACUP Winamp.dll (Build 25892+, x86 & x64) background title-scanner bugs:
// 1. When playing an album from Media Library (ML_IPC_SENDTOWINAMP -> PlaylistLoad), Winamp.dll enters
//    batch lock, appends entries with title=NULL and DB length>0 (which skips per-item QueueBgRead),
//    and skips resetting its background scan cursor (next_scan_idx / prev_topidx) in PlaylistDirty.
//    If the previous playlist left next_scan_idx > 0 while topidx stayed 0, the visible-row scanner
//    starts past the new shorter playlist's end and exits immediately, leaving non-playing tracks
//    permanently rendering their full file path alongside their DB duration.
// 2. The visible-row scanner also uses TryEnterCriticalSection(playlist_cs) and still increments
//    next_scan_idx on contention, permanently skipping any track that collided with the UI thread.
// Calling documented IPC_REFRESHPLCACHE with a specific untitled filename resets the scan cursor
// and queues that entry directly onto the blocking background reader queue without flushing titled rows.
void HealStalledPlaylistTitles(HWND hwnd_wa) {
    if (!hwnd_wa || !IsWindow(hwnd_wa)) return;
    if (g_expanding) return;

    HWND hwnd_pe = GetPlaylistEditorWnd();
    const int total = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETLISTLENGTH));
    if (!hwnd_pe || !IsWindow(hwnd_pe) || total <= 0) {
        KillTimer(hwnd_wa, kTimerHealUntitledPl);
        ResetPlaylistUntitledHealState();
        return;
    }

    const int riol = GetReadInfoOnLoadMode(hwnd_wa);
    if (riol == 2) {
        // User explicitly configured "Read metadata only when played" — respect it.
        KillTimer(hwnd_wa, kTimerHealUntitledPl);
        ResetPlaylistUntitledHealState();
        return;
    }

    int vis_rows = (riol == 0) ? 12 : 20;
    RECT rc = {};
    if (GetClientRect(hwnd_pe, &rc) && rc.bottom > rc.top) {
        int list_h = (rc.bottom - rc.top) - 54;
        int est = (list_h > 0) ? (list_h / 12 + 2) : 8;
        int min_rows = (riol == 0) ? 6 : 12;
        int max_rows = (riol == 0) ? 32 : 48;
        if (est < min_rows) est = min_rows;
        if (est > max_rows) est = max_rows;
        vis_rows = est;
    }

    const int head_end = (total < vis_rows) ? total : vis_rows;
    const int cur_pos = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETLISTPOS));

    std::vector<int> indices;
    indices.reserve(static_cast<size_t>(head_end) + static_cast<size_t>(vis_rows) + 4u);
    for (int i = 0; i < head_end; ++i) {
        indices.push_back(i);
    }
    if (cur_pos >= 0 && cur_pos < total) {
        int win_start = cur_pos - 4;
        if (win_start < head_end) win_start = head_end;
        int win_end = cur_pos + vis_rows;
        if (win_end > total) win_end = total;
        for (int i = win_start; i < win_end; ++i) {
            indices.push_back(i);
        }
    }

    int missing_count = 0;
    std::vector<std::wstring> missing_fns;
    std::unordered_set<std::wstring> missing_norms;
    for (int idx : indices) {
        fileinfo2W fi = {};
        fi.fileindex = idx;
        if (SendMessageW(hwnd_pe, WM_WA_IPC, IPC_PE_GETINDEXTITLEW, reinterpret_cast<LPARAM>(&fi)) != 0) {
            continue;
        }
        if (fi.filetitle[0] != L'\0') {
            continue;
        }
        const wchar_t* fn = reinterpret_cast<const wchar_t*>(
            SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(idx), IPC_GETPLAYLISTFILEW));
        if (!fn || !fn[0] || fn[0] == L'*') {
            continue;
        }
        if (wcsstr(fn, L"://") != nullptr || IsBareCueFile(fn)) {
            continue;
        }
        ++missing_count;
        if (missing_fns.size() < 16) {
            std::wstring norm = NormalizePathForCompare(fn);
            if (!norm.empty() && missing_norms.insert(norm).second) {
                missing_fns.emplace_back(fn);
            }
        }
    }

    if (missing_count == 0) {
        KillTimer(hwnd_wa, kTimerHealUntitledPl);
        ResetPlaylistUntitledHealState();
        return;
    }

    if (g_heal_last_missing < 0 || g_heal_last_total != total) {
        g_heal_last_missing = missing_count;
        g_heal_last_total = total;
        g_heal_progress_ticks = 0;
        return;
    }

    if (missing_count < g_heal_last_missing && g_heal_progress_ticks < 6) {
        g_heal_last_missing = missing_count;
        ++g_heal_progress_ticks;
        return;
    }

    if (g_heal_attempts >= 2) {
        KillTimer(hwnd_wa, kTimerHealUntitledPl);
        ResetPlaylistUntitledHealState();
        return;
    }

    ++g_heal_attempts;
    g_heal_last_missing = missing_count;
    // Attempt 1: send a single targeted IPC_REFRESHPLCACHE to reset Winamp.dll's stale
    // next_scan_idx / prev_topidx cursor and wake BgTitleLoop to scan the visible rows natively.
    // Attempt 2: if specific rows remained skipped (e.g. TryEnterCriticalSection contention),
    // queue each remaining visible untitled entry directly.
    size_t refresh_count = (g_heal_attempts == 1) ? 1u : missing_fns.size();
    if (refresh_count > missing_fns.size()) refresh_count = missing_fns.size();
    for (size_t i = 0; i < refresh_count; ++i) {
        SendMessageW(hwnd_wa, WM_WA_IPC, reinterpret_cast<WPARAM>(missing_fns[i].c_str()), IPC_REFRESHPLCACHE);
    }
    DebugLog(L"HealStalledPlaylistTitles: refreshed %zu/%zu stalled untitled entries (missing=%d, total=%d, vis=%d, attempt=%d)",
             refresh_count, missing_fns.size(), missing_count, total, vis_rows, g_heal_attempts);
    SetTimer(hwnd_wa, kTimerHealUntitledPl, 350, nullptr);
}

bool InsertPlaylistEntryW(HWND hwnd_pe, int index, bool at_end, const std::wstring& uri,
                          const std::wstring& title, int duration_sec,
                          bool* out_appended_at_end = nullptr) {
    if (out_appended_at_end) *out_appended_at_end = false;
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);

    // When inserting at the end of the playlist, IPC_ENQUEUEFILEW with enqueueFileWithMetaStructW
    // supplies filename, title, and length synchronously in one call (no MAX_PATH limit, no async title race).
    if (at_end && hwnd_wa && IsWindow(hwnd_wa)) {
        enqueueFileWithMetaStructW ef = {};
        ef.filename = uri.c_str();
        ef.title = title.c_str();
        ef.length = duration_sec;
        SendMessageW(hwnd_wa, WM_WA_IPC, reinterpret_cast<WPARAM>(&ef), IPC_ENQUEUEFILEW);
        if (out_appended_at_end) *out_appended_at_end = true;
        return true;
    }

    std::wstring insert_uri = uri;

    // fileinfoW::file has fixed length MAX_PATH (260).
    // If URI exceeds MAX_PATH-1, try Win32 8.3 short path.
    if (insert_uri.size() >= MAX_PATH) {
        std::wstring cue_path;
        int trk = 0;
        bool is_virt = false;
        if (ParseCueUri(insert_uri.c_str(), cue_path, trk, is_virt) && is_virt) {
            wchar_t short_buf[MAX_PATH] = {};
            DWORD n = GetShortPathNameW(cue_path.c_str(), short_buf, MAX_PATH);
            if (n > 0 && n < MAX_PATH) {
                std::wstring shorter = MakeCueTrackUri(short_buf, trk);
                if (shorter.size() < MAX_PATH) {
                    insert_uri = shorter;
                }
            }
        } else {
            wchar_t short_buf[MAX_PATH] = {};
            DWORD n = GetShortPathNameW(insert_uri.c_str(), short_buf, MAX_PATH);
            if (n > 0 && n < MAX_PATH) {
                insert_uri = short_buf;
            }
        }
    }

    if (insert_uri.size() < MAX_PATH && hwnd_pe && IsWindow(hwnd_pe)) {
        fileinfoW fi = {};
        wcsncpy(fi.file, insert_uri.c_str(), MAX_PATH - 1);
        fi.file[MAX_PATH - 1] = 0;
        fi.index = index;

        COPYDATASTRUCT cds = {};
        cds.dwData = IPC_PE_INSERTFILENAMEW;
        cds.lpData = &fi;
        cds.cbData = sizeof(fi);
        SendMessageW(hwnd_pe, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds));
        return true;
    }

    if (hwnd_wa && IsWindow(hwnd_wa)) {
        enqueueFileWithMetaStructW ef = {};
        ef.filename = uri.c_str();
        ef.title = title.c_str();
        ef.length = duration_sec;
        SendMessageW(hwnd_wa, WM_WA_IPC, reinterpret_cast<WPARAM>(&ef), IPC_ENQUEUEFILEW);
        if (out_appended_at_end) *out_appended_at_end = true;
        return true;
    }
    return false;
}

void ExpandCueEntriesInPlaylist(bool force_autoplay) {
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    DebugLog(L"ExpandCueEntriesInPlaylist(force_autoplay=%d) g_expanding=%d hMain=0x%p",
             force_autoplay ? 1 : 0, g_expanding ? 1 : 0, hwnd_wa);
    if (g_expanding || !hwnd_wa || !IsWindow(hwnd_wa)) {
        return;
    }
    if (!GetSettings().auto_expand) {
        return;
    }

    HWND hwnd_pe = GetPlaylistEditorWnd();
    if (!hwnd_pe || !IsWindow(hwnd_pe)) {
        return;
    }

    int total = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETLISTLENGTH));
    if (total <= 0) {
        return;
    }

    // Pass 1: Pre-scan for bare .cue entries (detecting intra-batch same-album superseding so only
    // the latest format of a given album expands) and collect referenced audio image files from
    // both bare .cue entries AND already-expanded virtual CUE tracks.
    struct BareCueCandidate {
        int index = -1;
        std::shared_ptr<const CueSheet> sheet;
        bool superseded = false;
    };
    const bool remove_dup_audio = GetSettings().remove_dup_audio;
    bool has_bare_cue = false;
    bool has_dup_audio = false;
    std::vector<BareCueCandidate> bare_cues;
    std::unordered_set<std::wstring> scanned_cues;
    std::unordered_set<std::wstring> referenced_audio_files;
    for (int i = 0; i < total; ++i) {
        const wchar_t* fn = reinterpret_cast<const wchar_t*>(
            SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(i), IPC_GETPLAYLISTFILEW));
        if (!fn || !fn[0]) continue;
        if (IsBareCueFile(fn)) {
            auto sheet = GetCachedCueSheet(fn);
            if (sheet && !sheet->tracks.empty()) {
                has_bare_cue = true;
                bare_cues.push_back({i, sheet, false});
                if (scanned_cues.insert(NormalizePathForCompare(sheet->cue_path)).second) {
                    for (const auto& f : sheet->files) {
                        referenced_audio_files.insert(NormalizePathForCompare(f));
                    }
                }
            }
        } else if (remove_dup_audio && IsVirtualCueUri(fn)) {
            std::wstring cue_path;
            int trk = 0;
            bool is_virt = false;
            if (ParseCueUri(fn, cue_path, trk, is_virt) && !cue_path.empty()) {
                if (scanned_cues.insert(NormalizePathForCompare(cue_path)).second) {
                    auto sheet = GetCachedCueSheet(cue_path);
                    if (sheet && !sheet->tracks.empty()) {
                        for (const auto& f : sheet->files) {
                            referenced_audio_files.insert(NormalizePathForCompare(f));
                        }
                    }
                }
            }
        }
    }
    // If multiple bare .cue files for the same album slot were enqueued in one batch,
    // let the later format replace the earlier one directly without expanding the superseded one.
    std::unordered_set<int> superseded_bare_indices;
    for (size_t i = 0; i < bare_cues.size(); ++i) {
        for (size_t j = i + 1; j < bare_cues.size(); ++j) {
            if (AreCueSheetsSameAlbumSlot(*bare_cues[i].sheet, *bare_cues[j].sheet)) {
                bare_cues[i].superseded = true;
                superseded_bare_indices.insert(bare_cues[i].index);
                break;
            }
        }
    }

    if (!has_bare_cue && remove_dup_audio && !referenced_audio_files.empty()) {
        for (int i = 0; i < total; ++i) {
            const wchar_t* fn = reinterpret_cast<const wchar_t*>(
                SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(i), IPC_GETPLAYLISTFILEW));
            if (fn && fn[0] && !IsAnyCueInput(fn) &&
                referenced_audio_files.count(NormalizePathForCompare(fn)) > 0) {
                has_dup_audio = true;
                break;
            }
        }
    }
    if (!has_bare_cue && !has_dup_audio) {
        return;
    }

    g_expanding = true;

    const int orig_cur_pos = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETLISTPOS));
    int cur_pos = orig_cur_pos;
    bool expanded_cur = false;
    bool expanded_any = false;
    bool removed_dup_audio = false;
    bool removed_active_dup_audio = false;
    bool inserted_in_middle = false;
    int first_expanded_index = -1;
    const bool stop_pregap = GetSettings().stop_at_pregap;

    // Pass 2: Remove duplicate standalone audio image files and superseded intra-batch bare .cue entries
    // FIRST (in reverse order) so playlist indices never shift underneath newly inserted CUE tracks!
    const bool is_actively_playing =
        (!has_bare_cue && SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_ISPLAYING) == 1);
    if ((remove_dup_audio && !referenced_audio_files.empty()) || !superseded_bare_indices.empty()) {
        for (int i = total - 1; i >= 0; --i) {
            bool should_delete = (superseded_bare_indices.count(i) > 0);
            if (!should_delete && remove_dup_audio && !referenced_audio_files.empty()) {
                if (!has_bare_cue && is_actively_playing && i == orig_cur_pos) {
                    continue; // Never rip out a non-CUE track that the user explicitly started playing
                }
                const wchar_t* fn = reinterpret_cast<const wchar_t*>(
                    SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(i), IPC_GETPLAYLISTFILEW));
                if (fn && !IsAnyCueInput(fn) && referenced_audio_files.count(NormalizePathForCompare(fn)) > 0) {
                    should_delete = true;
                }
            }
            if (should_delete) {
                if (i == orig_cur_pos && superseded_bare_indices.count(i) == 0) {
                    removed_active_dup_audio = true;
                }
                SendMessageW(hwnd_pe, WM_WA_IPC, IPC_PE_DELETEINDEX, static_cast<LPARAM>(i));
                if (i < cur_pos) {
                    --cur_pos;
                } else if (i == cur_pos && cur_pos >= total - 1 && cur_pos > 0) {
                    --cur_pos;
                }
                --total;
                removed_dup_audio = true;
            }
        }
    }

    std::vector<std::wstring> expanded_cues;

    // Pass 3: Expand each surviving bare .cue entry into its virtual tracks.
    // If an older format (or prior copy) of the SAME album slot is already in this playlist,
    // remove those old-format tracks and insert the new format right in their place.
    if (has_bare_cue) {
        int idx = 0;
        while (idx < total) {
            const wchar_t* fn = reinterpret_cast<const wchar_t*>(
                SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(idx), IPC_GETPLAYLISTFILEW));
            if (!fn || !IsBareCueFile(fn)) {
                ++idx;
                continue;
            }

            std::wstring cue_path(fn);
            auto sheet = GetCachedCueSheet(cue_path);
            if (!sheet || sheet->tracks.empty()) {
                ++idx;
                continue;
            }
            expanded_cues.push_back(sheet->cue_path);

            const bool was_cur = (idx == cur_pos);
            const int n_tracks = static_cast<int>(sheet->tracks.size());

            // Delete the bare .cue entry at idx first
            SendMessageW(hwnd_pe, WM_WA_IPC, IPC_PE_DELETEINDEX, static_cast<LPARAM>(idx));
            if (idx < cur_pos) {
                --cur_pos;
            }
            --total;

            // Remove any existing virtual CUE tracks of the SAME album slot (e.g. older format in the same playlist)
            int first_replaced_idx = -1;
            int replaced_count = 0;
            bool cur_was_in_replaced = false;
            int replaced_cur_orig = -1;
            int replaced_before_cur = 0;
            std::unordered_map<std::wstring, bool> same_album_cache;
            for (int i = total - 1; i >= 0; --i) {
                const wchar_t* efn = reinterpret_cast<const wchar_t*>(
                    SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(i), IPC_GETPLAYLISTFILEW));
                if (!efn || !IsVirtualCueUri(efn)) {
                    continue;
                }
                std::wstring ecue;
                int etrk = 0;
                bool evirt = false;
                if (!ParseCueUri(efn, ecue, etrk, evirt) || ecue.empty()) {
                    continue;
                }
                std::wstring ecue_norm = NormalizePathForCompare(ecue);
                auto cit = same_album_cache.find(ecue_norm);
                bool matches_album = false;
                if (cit != same_album_cache.end()) {
                    matches_album = cit->second;
                } else {
                    auto old_sheet = GetCachedCueSheet(ecue);
                    matches_album = (old_sheet && AreCueSheetsSameAlbumSlot(*old_sheet, *sheet));
                    same_album_cache.emplace(ecue_norm, matches_album);
                }
                if (!matches_album) {
                    continue;
                }

                SendMessageW(hwnd_pe, WM_WA_IPC, IPC_PE_DELETEINDEX, static_cast<LPARAM>(i));
                first_replaced_idx = i;
                ++replaced_count;
                if (!was_cur) {
                    if (!cur_was_in_replaced) {
                        if (i == cur_pos) {
                            cur_was_in_replaced = true;
                            replaced_cur_orig = i;
                        } else if (i < cur_pos) {
                            --cur_pos;
                        }
                    } else if (i < replaced_cur_orig) {
                        ++replaced_before_cur;
                    }
                }
                if (i < idx) {
                    --idx;
                }
                --total;
            }
            if (replaced_count > 0) {
                DebugLog(L"ExpandCueEntriesInPlaylist: replaced %d existing tracks at index %d with %ls",
                         replaced_count, first_replaced_idx, sheet->cue_path.c_str());
            }

            const int insert_at = (first_replaced_idx >= 0) ? first_replaced_idx : idx;
            const bool is_at_end = (insert_at == total);

            // Insert expanded virtual tracks
            int inserted_in_place = 0;
            for (int t = 0; t < n_tracks; ++t) {
                const CueTrack& tr = sheet->tracks[static_cast<size_t>(t)];
                std::wstring uri = MakeCueTrackUri(sheet->cue_path, tr.number);
                std::wstring disp = FormatTrackDisplayTitle(*sheet, tr);
                int64_t ms = ComputeTrackDurationMs(*sheet, tr, stop_pregap);
                int sec = (ms > 0) ? static_cast<int>(ms / 1000) : -1;
                bool appended_at_end = false;
                InsertPlaylistEntryW(hwnd_pe, insert_at + inserted_in_place, is_at_end, uri, disp, sec, &appended_at_end);
                if (!appended_at_end) {
                    ++inserted_in_place;
                }
            }

            const int effective_inserted = is_at_end ? n_tracks : inserted_in_place;
            if (!is_at_end && inserted_in_place > 0) {
                inserted_in_middle = true;
            }
            const int new_album_start = (is_at_end || inserted_in_place > 0) ? insert_at : total;
            if (first_expanded_index < 0) {
                first_expanded_index = new_album_start;
            }

            total += n_tracks;
            if (was_cur) {
                cur_pos = new_album_start;
                expanded_cur = true;
            } else if (cur_was_in_replaced) {
                int target_off = (replaced_before_cur < n_tracks) ? replaced_before_cur : (n_tracks - 1);
                if (target_off < 0) target_off = 0;
                cur_pos = new_album_start + target_off;
                expanded_cur = true;
            } else if (insert_at <= cur_pos) {
                cur_pos += effective_inserted;
            }

            if (insert_at <= idx) {
                idx += effective_inserted;
            }
            expanded_any = true;
        }
    }

    if ((expanded_any || removed_dup_audio) && total > 0) {
        if (cur_pos < 0) cur_pos = 0;
        if (cur_pos >= total) cur_pos = total - 1;

        if (inserted_in_middle) {
            SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_REFRESHPLCACHE);
        }

        if (expanded_cur || cur_pos != orig_cur_pos) {
            SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(cur_pos), IPC_SETPLAYLISTPOS);
        }

        SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_UPDTITLE);

        if (expanded_any) {
            bool was_playing = (SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_ISPLAYING) == 1);
            bool should_play = force_autoplay || g_autoplay_requested.exchange(false) ||
                               (removed_active_dup_audio && was_playing);
            if (should_play) {
                int play_idx = expanded_cur ? cur_pos
                                            : ((first_expanded_index >= 0 && first_expanded_index < total)
                                                   ? first_expanded_index
                                                   : cur_pos);
                SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(play_idx), IPC_SETPLAYLISTPOS);
                // WINAMP_BUTTON2 starts playback at the current IPC_SETPLAYLISTPOS (unlike IPC_STARTPLAY which resets to 0)
                SendMessageW(hwnd_wa, WM_COMMAND, MAKEWPARAM(WINAMP_BUTTON2, 0), 0);
            }
        }
    } else {
        g_autoplay_requested.store(false);
    }

    g_expanding = false;

    if ((expanded_any || removed_dup_audio) && total > 0) {
        SchedulePlaylistUntitledHeal(hwnd_wa);
    }

    if (expanded_any && GetSettings().ml_auto_add_playlist) {
        for (const auto& cpath : expanded_cues) {
            QueueAutoImportCueToMediaLibrary(cpath);
        }
    }
}

LRESULT CALLBACK WinampSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                    UINT_PTR uIdSubclass, DWORD_PTR /*dwRefData*/) {
    if (msg == WM_NCDESTROY) {
        KillTimer(hwnd, kTimerPollMl);
        KillTimer(hwnd, kTimerHealUntitledPl);
        ResetPlaylistUntitledHealState();
        g_last_playing_filew_norm.clear();
        g_last_playing_filew_tick = 0;
        RemoveWindowSubclass(hwnd, WinampSubclassProc, uIdSubclass);
        g_winamp_subclassed = false;
        HWND expected = hwnd;
        g_hwnd_winamp.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_TIMER && wParam == kTimerPollMl) {
        PollMediaLibraryReady();
        if (++g_ml_poll_ticks >= 15 || GetMediaLibraryHwnd() != nullptr) {
            KillTimer(hwnd, kTimerPollMl);
        }
        return 0;
    }

    if (msg == WM_TIMER && wParam == kTimerHealUntitledPl) {
        HealStalledPlaylistTitles(hwnd);
        return 0;
    }

    if (msg == WM_APP_EXPAND_CUE) {
        g_expand_posted.store(false);
        ExpandCueEntriesInPlaylist(wParam != 0);
        return 0;
    }

    LRESULT ml_res = 0;
    if (HandleMediaLibraryWindowMessage(hwnd, msg, wParam, lParam, ml_res)) {
        return ml_res;
    }

    if (msg == WM_WA_IPC && lParam == IPC_HOOK_TITLESW) {
        auto* ht = reinterpret_cast<waHookTitleStructW*>(wParam);
        if (ht && ht->filename && IsAnyCueInput(ht->filename)) {
            std::wstring cue_path;
            int trk_num = 0;
            bool is_virt = false;
            if (ParseCueUri(ht->filename, cue_path, trk_num, is_virt)) {
                auto sheet = GetCachedCueSheet(cue_path);
                if (sheet && !sheet->tracks.empty()) {
                    const CueTrack* tr = (trk_num > 0) ? sheet->FindTrack(trk_num) : &sheet->tracks.front();
                    if (tr) {
                        std::wstring title = FormatTrackDisplayTitle(*sheet, *tr);
                        if (ht->title) {
                            lstrcpynW(ht->title, title.c_str(), 2048);
                        }
                        int64_t ms = ComputeTrackDurationMs(*sheet, *tr, GetSettings().stop_at_pregap);
                        if (ms >= 0) {
                            ht->length = static_cast<int>(ms / 1000);
                        }
                        ht->force_useformatting = 1;
                        return TRUE;
                    }
                }
            }
        }
    }

    LRESULT ret = DefSubclassProc(hwnd, msg, wParam, lParam);

    if (msg == WM_WA_IPC && lParam == IPC_PLAYLIST_MODIFIED) {
        if (!g_expanding) {
            if (GetSettings().auto_expand) {
                ScheduleCuePlaylistExpansion(false);
            }
            SchedulePlaylistUntitledHeal(hwnd);
        }
    } else if (msg == WM_DROPFILES) {
        if (!g_expanding) {
            if (GetSettings().auto_expand) {
                ScheduleCuePlaylistExpansion(false);
            }
            SchedulePlaylistUntitledHeal(hwnd);
        }
    } else if (msg == WM_COPYDATA && lParam) {
        const auto* cds = reinterpret_cast<const COPYDATASTRUCT*>(lParam);
        if (cds && (cds->dwData == IPC_ENQUEUEFILE || cds->dwData == IPC_ENQUEUEFILEW)) {
            if (!g_expanding) {
                if (GetSettings().auto_expand) {
                    ScheduleCuePlaylistExpansion(false);
                }
                SchedulePlaylistUntitledHeal(hwnd);
            }
        }
    } else if (msg == WM_WA_IPC && (lParam == IPC_ENQUEUEFILE || lParam == IPC_ENQUEUEFILEW)) {
        if (!g_expanding) {
            if (GetSettings().auto_expand) {
                ScheduleCuePlaylistExpansion(false);
            }
            SchedulePlaylistUntitledHeal(hwnd);
        }
    } else if (msg == WM_WA_IPC && lParam == IPC_PLAYING_FILEW && wParam) {
        const wchar_t* playing_fn = reinterpret_cast<const wchar_t*>(wParam);
        if (playing_fn && playing_fn[0]) {
            std::wstring canonical_fn = CanonicalizePathIfShortW(playing_fn);
            g_last_playing_filew_norm = NormalizePathForCompare(canonical_fn);
            g_last_playing_filew_tick = GetTickCount64();
            if (!IsAnyCueInput(canonical_fn.c_str())) {
                NotifyMediaLibraryFilePlayed(canonical_fn.c_str());
                if (!g_expanding && GetSettings().auto_expand) {
                    ScheduleCuePlaylistExpansion(false);
                }
            } else {
                NotifyMediaLibraryCuePlayed(canonical_fn.c_str());
            }
            if (!g_expanding) {
                SchedulePlaylistUntitledHeal(hwnd);
            }
        }
    } else if (msg == WM_WA_IPC && lParam == IPC_PLAYING_FILE && wParam) {
        const char* playing_a = reinterpret_cast<const char*>(wParam);
        if (playing_a && playing_a[0] && std::strchr(playing_a, '?') == nullptr) {
            size_t raw_len = std::strlen(playing_a);
            if (raw_len > 0 && raw_len <= static_cast<size_t>(INT_MAX)) {
                int slen = static_cast<int>(raw_len);
                int wlen = MultiByteToWideChar(CP_ACP, 0, playing_a, slen, nullptr, 0);
                if (wlen > 0) {
                    std::wstring playing_w(static_cast<size_t>(wlen), L'\0');
                    int written = MultiByteToWideChar(CP_ACP, 0, playing_a, slen, &playing_w[0], wlen);
                    if (written > 0) {
                        playing_w.resize(static_cast<size_t>(written));
                        playing_w = CanonicalizePathIfShortW(playing_w);
                        std::wstring norm_w = NormalizePathForCompare(playing_w);
                        const ULONGLONG now_tick = GetTickCount64();
                        const bool dup_of_wide = !norm_w.empty() &&
                                                 norm_w == g_last_playing_filew_norm &&
                                                 (now_tick - g_last_playing_filew_tick) < 500ULL;
                        if (!dup_of_wide) {
                            // If ANSI path still had an unexpanded 8.3 short component, prefer current Unicode playlist path.
                            if (playing_w.find(L'~') != std::wstring::npos) {
                                int pos = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETLISTPOS));
                                if (pos >= 0) {
                                    const wchar_t* pl_fn = reinterpret_cast<const wchar_t*>(
                                        SendMessageW(hwnd, WM_WA_IPC, static_cast<WPARAM>(pos), IPC_GETPLAYLISTFILEW));
                                    if (pl_fn && pl_fn[0] && NormalizePathForCompare(pl_fn) == norm_w) {
                                        playing_w = pl_fn;
                                    }
                                }
                            }
                            if (!IsAnyCueInput(playing_w.c_str())) {
                                NotifyMediaLibraryFilePlayed(playing_w.c_str());
                                if (!g_expanding && GetSettings().auto_expand) {
                                    ScheduleCuePlaylistExpansion(false);
                                }
                            } else {
                                NotifyMediaLibraryCuePlayed(playing_w.c_str());
                            }
                            if (!g_expanding) {
                                SchedulePlaylistUntitledHeal(hwnd);
                            }
                        }
                    }
                }
            }
        }
    }

    return ret;
}

} // namespace

void InstallPlaylistHook(HWND hwnd_winamp) {
    if (!hwnd_winamp || !IsWindow(hwnd_winamp) || g_winamp_subclassed) {
        return;
    }
    g_hwnd_winamp.store(hwnd_winamp, std::memory_order_release);
    g_ml_poll_ticks = 0;
    if (SetWindowSubclass(hwnd_winamp, WinampSubclassProc, kWinampSubclassId, 0)) {
        g_winamp_subclassed = true;
        SetTimer(hwnd_winamp, kTimerPollMl, 400, nullptr);
        SchedulePlaylistUntitledHeal(hwnd_winamp);
    } else {
        g_hwnd_winamp.store(nullptr, std::memory_order_release);
    }
}

void UninstallPlaylistHook() {
    HWND hwnd_wa = g_hwnd_winamp.exchange(nullptr, std::memory_order_acq_rel);
    if (hwnd_wa && IsWindow(hwnd_wa)) {
        KillTimer(hwnd_wa, kTimerPollMl);
        KillTimer(hwnd_wa, kTimerHealUntitledPl);
        if (g_winamp_subclassed) {
            RemoveWindowSubclass(hwnd_wa, WinampSubclassProc, kWinampSubclassId);
        }
    }
    ResetPlaylistUntitledHealState();
    g_last_playing_filew_norm.clear();
    g_last_playing_filew_tick = 0;
    g_winamp_subclassed = false;
    g_expand_posted.store(false);
    g_autoplay_requested.store(false);
}

void ScheduleCuePlaylistExpansion(bool auto_play) {
    if (auto_play) {
        g_autoplay_requested.store(true);
    }
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (!hwnd_wa || !IsWindow(hwnd_wa)) {
        return;
    }
    if (!g_expand_posted.exchange(true)) {
        if (!PostMessageW(hwnd_wa, WM_APP_EXPAND_CUE, auto_play ? 1 : 0, 0)) {
            g_expand_posted.store(false);
        }
    }
}

bool IsFileInWinampPlaylist(const wchar_t* path) {
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (!path || !path[0] || !hwnd_wa || !IsWindow(hwnd_wa)) {
        return false;
    }
    std::wstring target = NormalizePathForCompare(path);
    int total = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETLISTLENGTH));
    for (int i = 0; i < total; ++i) {
        const wchar_t* fn = reinterpret_cast<const wchar_t*>(
            SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(i), IPC_GETPLAYLISTFILEW));
        if (fn && NormalizePathForCompare(fn) == target) {
            return true;
        }
    }
    return false;
}

bool IsCueForAudioFileInPlaylist(const std::wstring& audio_path) {
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (audio_path.empty() || !hwnd_wa || !IsWindow(hwnd_wa)) {
        return false;
    }
    const std::wstring audio_norm = NormalizePathForCompare(audio_path);
    int total = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETLISTLENGTH));
    if (total <= 0) {
        return false;
    }

    std::unordered_set<std::wstring> checked_cues;
    bool comp_loaded = false;
    std::shared_ptr<const CueSheet> comp_sheet;
    for (int i = 0; i < total; ++i) {
        const wchar_t* fn = reinterpret_cast<const wchar_t*>(
            SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(i), IPC_GETPLAYLISTFILEW));
        if (!fn || !fn[0] || !IsAnyCueInput(fn)) {
            continue;
        }
        std::wstring cue_path;
        int trk = 0;
        bool is_virt = false;
        if (!ParseCueUri(fn, cue_path, trk, is_virt) || cue_path.empty()) {
            continue;
        }
        if (!checked_cues.insert(NormalizePathForCompare(cue_path)).second) {
            continue;
        }
        auto sheet = GetCachedCueSheet(cue_path);
        if (!sheet || sheet->tracks.empty()) {
            continue;
        }
        for (const auto& f : sheet->files) {
            if (NormalizePathForCompare(f) == audio_norm) {
                return true;
            }
        }
        if (!comp_loaded) {
            comp_loaded = true;
            comp_sheet = FindCompanionCueForAudioFile(audio_path);
        }
        if (comp_sheet && comp_sheet->files.size() == 1 && comp_sheet->tracks.size() > 1 &&
            AreCueSheetsSameAlbumSlot(*comp_sheet, *sheet)) {
            return true;
        }
    }
    return false;
}

void SyncPlaylistEditorWithAlbum(const std::vector<std::wstring>& removed_dup_norms,
                                 const std::wstring& playing_norm,
                                 const std::vector<AlbumSyncTrack>& album_tracks,
                                 bool allow_album_populate,
                                 bool removed_any_dup_in_ml) {
    HWND hwnd_wa = g_hwnd_winamp.load(std::memory_order_acquire);
    if (g_expanding || !hwnd_wa || !IsWindow(hwnd_wa)) {
        return;
    }
    HWND hwnd_pe = GetPlaylistEditorWnd();
    if (!hwnd_pe || !IsWindow(hwnd_pe)) {
        return;
    }
    int total = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETLISTLENGTH));
    if (total <= 0) {
        return;
    }

    struct ScopedExpandGuard {
        bool prev;
        ScopedExpandGuard() : prev(g_expanding) { g_expanding = true; }
        ~ScopedExpandGuard() { g_expanding = prev; }
    } guard;

    const int play_state = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_ISPLAYING));
    const bool is_active_playback = (play_state == 1 || play_state == 3);
    int cur_pos = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETLISTPOS));

    // Step 1: Remove superseded duplicate tracks from Playlist Editor (never deleting an actively playing/paused slot).
    std::unordered_set<std::wstring> removed_set(removed_dup_norms.begin(), removed_dup_norms.end());
    bool removed_any_in_pe = false;
    if (!removed_set.empty()) {
        for (int i = total - 1; i >= 0; --i) {
            const wchar_t* fn = reinterpret_cast<const wchar_t*>(
                SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(i), IPC_GETPLAYLISTFILEW));
            if (!fn || !fn[0]) continue;
            if (removed_set.count(NormalizePathForCompare(fn)) == 0) continue;
            if (is_active_playback && i == cur_pos) continue;

            SendMessageW(hwnd_pe, WM_WA_IPC, IPC_PE_DELETEINDEX, static_cast<LPARAM>(i));
            if (i < cur_pos) {
                --cur_pos;
            } else if (i == cur_pos && cur_pos >= total - 1 && cur_pos > 0) {
                --cur_pos;
            }
            --total;
            removed_any_in_pe = true;
        }
        if (removed_any_in_pe) {
            if (!is_active_playback && total > 0) {
                if (cur_pos < 0) cur_pos = 0;
                if (cur_pos >= total) cur_pos = total - 1;
                SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(cur_pos), IPC_SETPLAYLISTPOS);
            }
            DebugLog(L"SyncPlaylistEditorWithAlbum: removed stale duplicate entries from Playlist Editor (remaining=%d)",
                     total);
        }
    }

    // Step 2: Sync Playlist Editor with all tracks of the currently playing album from Media Library
    // without interrupting playback, and only when the playlist exclusively belongs to this album.
    if (!allow_album_populate || playing_norm.empty() || album_tracks.size() < 2 || total <= 0) {
        if (removed_any_in_pe) {
            SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_UPDTITLE);
        }
        return;
    }

    total = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETLISTLENGTH));
    cur_pos = static_cast<int>(SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_GETLISTPOS));
    if (total <= 0 || cur_pos < 0 || cur_pos >= total) {
        if (removed_any_in_pe) {
            SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_UPDTITLE);
        }
        return;
    }

    std::vector<std::wstring> cur_norms;
    cur_norms.reserve(static_cast<size_t>(total));
    std::unordered_set<std::wstring> seen_in_pe;
    bool has_exact_dup_in_pe = false;
    for (int i = 0; i < total; ++i) {
        const wchar_t* fn = reinterpret_cast<const wchar_t*>(
            SendMessageW(hwnd_wa, WM_WA_IPC, static_cast<WPARAM>(i), IPC_GETPLAYLISTFILEW));
        std::wstring norm = (fn && fn[0]) ? NormalizePathForCompare(fn) : L"";
        if (!norm.empty() && !seen_in_pe.insert(norm).second) {
            has_exact_dup_in_pe = true;
        }
        cur_norms.push_back(std::move(norm));
    }

    if (cur_norms[static_cast<size_t>(cur_pos)] != playing_norm) {
        if (removed_any_in_pe) {
            SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_UPDTITLE);
        }
        return;
    }

    int anchor_idx = -1;
    std::unordered_set<std::wstring> album_norm_set;
    album_norm_set.reserve(album_tracks.size() + removed_set.size());
    for (size_t i = 0; i < album_tracks.size(); ++i) {
        album_norm_set.insert(album_tracks[i].filename_norm);
        if (album_tracks[i].filename_norm == playing_norm) {
            anchor_idx = static_cast<int>(i);
        }
    }
    for (const auto& r : removed_set) {
        album_norm_set.insert(r);
    }
    if (anchor_idx < 0) {
        if (removed_any_in_pe) {
            SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_UPDTITLE);
        }
        return;
    }

    // Preserve multi-album / custom user playlists untouched.
    for (const auto& norm : cur_norms) {
        if (norm.empty() || album_norm_set.count(norm) == 0) {
            if (removed_any_in_pe) {
                SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_UPDTITLE);
            }
            return;
        }
    }

    bool already_exact_match = (cur_norms.size() == album_tracks.size());
    if (already_exact_match) {
        for (size_t i = 0; i < album_tracks.size(); ++i) {
            if (cur_norms[i] != album_tracks[i].filename_norm) {
                already_exact_match = false;
                break;
            }
        }
    }
    if (already_exact_match) {
        if (removed_any_in_pe) {
            SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_UPDTITLE);
        }
        return;
    }

    // Only rebuild Playlist Editor when stale cross-format or exact duplicates were actually removed/detected;
    // never hijack a single-track playlist (total == 1) back into the whole album from Media Library.
    const bool should_sync = removed_any_dup_in_ml || removed_any_in_pe || has_exact_dup_in_pe;
    if (!should_sync) {
        if (removed_any_in_pe) {
            SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_UPDTITLE);
        }
        return;
    }

    // Delete all entries except the currently playing index (cur_pos), keeping playback uninterrupted.
    for (int i = total - 1; i >= 0; --i) {
        if (i == cur_pos) continue;
        SendMessageW(hwnd_pe, WM_WA_IPC, IPC_PE_DELETEINDEX, static_cast<LPARAM>(i));
    }

    // Insert album tracks preceding the currently playing track at indices 0..anchor_idx-1.
    bool inserted_before = false;
    for (int k = 0; k < anchor_idx; ++k) {
        const auto& tr = album_tracks[static_cast<size_t>(k)];
        bool appended_at_end = false;
        InsertPlaylistEntryW(hwnd_pe, k, false, tr.filename, tr.display_title, tr.length_sec, &appended_at_end);
        if (appended_at_end) {
            // Long-path fallback without 8.3 short names: swap from (k + 1) into k.
            SendMessageW(hwnd_pe, WM_WA_IPC, IPC_PE_SWAPINDEX, MAKELPARAM(k + 1, k));
        } else {
            inserted_before = true;
        }
    }

    // Append album tracks following the currently playing track via IPC_ENQUEUEFILEW.
    for (size_t k = static_cast<size_t>(anchor_idx) + 1; k < album_tracks.size(); ++k) {
        const auto& tr = album_tracks[k];
        InsertPlaylistEntryW(hwnd_pe, static_cast<int>(k), true, tr.filename, tr.display_title, tr.length_sec, nullptr);
    }

    if (inserted_before) {
        SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_REFRESHPLCACHE);
    }
    SendMessageW(hwnd_wa, WM_WA_IPC, 0, IPC_UPDTITLE);
    SchedulePlaylistUntitledHeal(hwnd_wa);
    DebugLog(L"SyncPlaylistEditorWithAlbum: synced %zu album tracks around playing index %d",
             album_tracks.size(), anchor_idx);
}

} // namespace cuesheet
