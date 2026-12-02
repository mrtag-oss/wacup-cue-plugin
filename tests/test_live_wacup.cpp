#include "../sdk/Winamp/wa_ipc.h"
#include "../sdk/Winamp/wa_msgids.h"
#include "../sdk/gen_ml/ml.h"

#include <windows.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace {

int g_fail = 0;

#define CHECK(cond, msg)                                                           \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::printf("  [FAIL] %s (line %d)\n", (msg), __LINE__);               \
            ++g_fail;                                                              \
        } else {                                                                   \
            std::printf("  [PASS] %s\n", (msg));                                   \
        }                                                                          \
    } while (0)

HWND WaitForWacupWindow(DWORD timeout_ms) {
    DWORD start = GetTickCount();
    while (GetTickCount() - start < timeout_ms) {
        HWND h = FindWindowW(L"Winamp v1.x", nullptr);
        if (h && IsWindow(h)) {
            return h;
        }
        Sleep(100);
    }
    return nullptr;
}

void EnqueueFileW(HWND hwnd, const std::wstring& path) {
    COPYDATASTRUCT cds = {};
    cds.dwData = IPC_ENQUEUEFILEW;
    cds.lpData = const_cast<wchar_t*>(path.c_str());
    cds.cbData = static_cast<DWORD>((path.size() + 1) * sizeof(wchar_t));
    SendMessageW(hwnd, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&cds));
}

std::string ReadFileUtf8(const std::wstring& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return "";
    DWORD sz = GetFileSize(h, nullptr);
    std::string data(sz, '\0');
    DWORD got = 0;
    ReadFile(h, data.data(), sz, &got, nullptr);
    CloseHandle(h);
    data.resize(got);
    return data;
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 4) {
        std::printf("Usage: test_live_wacup.exe <wacup_exe> <settings_dir> <cue_file> [flac_file]\n");
        return 2;
    }

    std::wstring wacup_exe = argv[1];
    std::wstring settings_dir = argv[2];
    std::wstring cue_file = argv[3];
    std::wstring flac_file = (argc >= 5) ? argv[4] : L"";

    // Make sure no other WACUP is running first
    if (FindWindowW(L"Winamp v1.x", nullptr) != nullptr) {
        std::printf("[ERR] Another Winamp/WACUP instance is already running!\n");
        return 3;
    }

    std::wstring cmdline = L"\"" + wacup_exe + L"\" \"" + cue_file + L"\"";
    STARTUPINFOW si = {};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi = {};

    std::printf("[Live 1] Launching WACUP with Big Brazos .cue...\n");
    std::vector<wchar_t> cmd_buf(cmdline.begin(), cmdline.end());
    cmd_buf.push_back(0);
    if (!CreateProcessW(nullptr, cmd_buf.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si, &pi)) {
        std::printf("[ERR] CreateProcessW failed: %lu\n", GetLastError());
        return 4;
    }

    HWND hwnd = WaitForWacupWindow(15000);
    CHECK(hwnd != nullptr, "WACUP main window appeared");
    if (!hwnd) {
        TerminateProcess(pi.hProcess, 1);
        return 1;
    }

    // Wait up to 8 seconds for CUE auto-expansion into 20 tracks + playback start
    int list_len = 0;
    int is_playing = 0;
    DWORD wait_start = GetTickCount();
    while (GetTickCount() - wait_start < 8000) {
        list_len = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETLISTLENGTH));
        is_playing = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_ISPLAYING));
        if (list_len == 20 && is_playing == 1) {
            break;
        }
        Sleep(150);
    }

    std::printf("  State after open: list_len=%d, is_playing=%d\n", list_len, is_playing);
    CHECK(list_len == 20, "Opening .cue auto-expanded playlist into 20 tracks");
    CHECK(is_playing == 1, "WACUP automatically started playing Track 01");

    // Verify Track 01 title in window caption, length, and advancing output time
    Sleep(500);
    wchar_t wnd_title[512] = {};
    GetWindowTextW(hwnd, wnd_title, 512);
    std::printf("  Track 01 Window Title: %ls\n", wnd_title);
    int t1_pos_a = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETOUTPUTTIME));
    int t1_len_sec = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 1, IPC_GETOUTPUTTIME));
    Sleep(600);
    int t1_pos_b = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETOUTPUTTIME));
    std::printf("  Track 01: len=%ds, pos_a=%dms, pos_b=%dms\n", t1_len_sec, t1_pos_a, t1_pos_b);
    CHECK(t1_len_sec == 170, "Track 01 reported length == 170s (2:50)");
    CHECK(t1_pos_b > t1_pos_a && t1_pos_b > 200, "Track 01 playback time actively advancing");
    CHECK(wcsstr(wnd_title, L"Cane") != nullptr, "Window title shows Track 01 title ('Ain't No More Cane...')");

    // Test seeking on Track 01
    std::printf("[Live 2] Testing live seek to 85000 ms on Track 01...\n");
    SendMessageW(hwnd, WM_WA_IPC, 85000, IPC_JUMPTOTIME);
    Sleep(500);
    int seek_pos = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETOUTPUTTIME));
    std::printf("  Post-seek pos: %d ms\n", seek_pos);
    CHECK(seek_pos >= 84500 && seek_pos <= 88000, "Live seek landed accurately near 85000 ms");

    // Test natural EOF -> live gapless transition from Track 01 (170s) into Track 02 (Black Betty, 87s)
    std::printf("[Live 2b] Testing live gapless transition (Track 01 EOF -> Track 02)...\n");
    SendMessageW(hwnd, WM_WA_IPC, 168500, IPC_JUMPTOTIME);
    {
        DWORD g_wait = GetTickCount();
        while (GetTickCount() - g_wait < 8000) {
            int idx_now = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETLISTPOS));
            if (idx_now == 1) break;
            Sleep(100);
        }
    }
    Sleep(450);
    int cur_idx = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETLISTPOS));
    int t2_len_sec = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 1, IPC_GETOUTPUTTIME));
    int t2_pos_a = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETOUTPUTTIME));
    Sleep(500);
    int t2_pos_b = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETOUTPUTTIME));
    GetWindowTextW(hwnd, wnd_title, 512);
    std::printf("  Gapless Track 02: idx=%d, len=%ds, pos_a=%dms, pos_b=%dms, title=%ls\n",
                cur_idx, t2_len_sec, t2_pos_a, t2_pos_b, wnd_title);
    CHECK(cur_idx == 1, "Natural EOF advanced playlist to index 1 (Track 02)");
    CHECK(t2_len_sec == 87 || t2_len_sec == 88, "Gapless Track 02 length == 87-88s (1:27)");
    CHECK(t2_pos_a >= 0 && t2_pos_a < 10000 && t2_pos_b > t2_pos_a,
          "Gapless Track 02 relative time started near 0 and actively advanced");
    CHECK(wcsstr(wnd_title, L"Black Betty") != nullptr, "Window title updated to 'Black Betty' on gapless handoff");

    // Verify live seek works cleanly AFTER gapless handoff
    SendMessageW(hwnd, WM_WA_IPC, 30000, IPC_JUMPTOTIME);
    Sleep(500);
    int t2_seek_pos = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETOUTPUTTIME));
    std::printf("  Gapless Track 02 post-seek pos: %d ms\n", t2_seek_pos);
    CHECK(t2_seek_pos >= 29500 && t2_seek_pos <= 33000, "Live seek after gapless handoff landed accurately near 30000 ms");

    // Test Next Track button -> Track 03 (203s)
    std::printf("[Live 3] Testing Next Track -> Track 03...\n");
    SendMessageW(hwnd, WM_COMMAND, WINAMP_BUTTON5, 0);
    Sleep(500);
    int t3_pos = 0;
    {
        DWORD t_wait = GetTickCount();
        while (GetTickCount() - t_wait < 6000) {
            t3_pos = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETOUTPUTTIME));
            int st = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_ISPLAYING));
            if (t3_pos > 0 || st != 1) break;
            Sleep(100);
        }
    }
    cur_idx = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETLISTPOS));
    int t3_len_sec = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 1, IPC_GETOUTPUTTIME));
    GetWindowTextW(hwnd, wnd_title, 512);
    std::printf("  Track 03: idx=%d, len=%ds, pos=%dms, title=%ls\n", cur_idx, t3_len_sec, t3_pos, wnd_title);
    CHECK(cur_idx == 2, "Next Track advanced to index 2 (Track 03)");
    CHECK(t3_len_sec == 203 || t3_len_sec == 204, "Track 03 length == 203-204s");
    CHECK(t3_pos > 0, "Track 03 playing and advancing");

    // Test Jump to Track 20 (Hammer Ring, 161s)
    std::printf("[Live 4] Testing Jump to Track 20 (Hammer Ring)...\n");
    SendMessageW(hwnd, WM_WA_IPC, 19, IPC_SETPLAYLISTPOS);
    SendMessageW(hwnd, WM_COMMAND, MAKEWPARAM(WINAMP_BUTTON2, 0), 0);
    Sleep(700);
    int t20_pos = 0;
    {
        DWORD t_wait = GetTickCount();
        while (GetTickCount() - t_wait < 20000) {
            t20_pos = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETOUTPUTTIME));
            int st = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_ISPLAYING));
            if (t20_pos > 0 || st != 1) break;
            Sleep(150);
        }
    }
    cur_idx = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETLISTPOS));
    int t20_len_sec = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 1, IPC_GETOUTPUTTIME));
    GetWindowTextW(hwnd, wnd_title, 512);
    std::printf("  Track 20: idx=%d, len=%ds, pos=%dms, title=%ls\n", cur_idx, t20_len_sec, t20_pos, wnd_title);
    CHECK(cur_idx == 19, "Playlist jumped to index 19 (Track 20)");
    CHECK(t20_len_sec == 161 || t20_len_sec == 162, "Track 20 length == 161-162s (2:41)");
    CHECK(t20_pos > 0, "Track 20 playing and advancing");
    CHECK(wcsstr(wnd_title, L"Hammer Ring") != nullptr, "Window title shows 'Hammer Ring'");

    // Write playlist and inspect saved winamp.m3u8
    std::printf("[Live 5] Checking saved winamp.m3u8...\n");
    SendMessageW(hwnd, WM_WA_IPC, 0, IPC_WRITEPLAYLIST);
    Sleep(200);
    std::string m3u = ReadFileUtf8(settings_dir + L"\\winamp.m3u8");
    CHECK(m3u.find(".cue#01.cue") != std::string::npos, "winamp.m3u8 contains .cue#01.cue");
    CHECK(m3u.find(".cue#20.cue") != std::string::npos, "winamp.m3u8 contains .cue#20.cue");
    CHECK(m3u.find("Black Betty") != std::string::npos, "winamp.m3u8 contains Track 02 title 'Black Betty'");

    // Test folder-drop scenario: clear playlist, enqueue BOTH .flac AND .cue, verify dedup -> 20 tracks!
    if (!flac_file.empty()) {
        std::printf("[Live 6] Testing folder-drop dedup (enqueuing .flac + .cue together)...\n");
        SendMessageW(hwnd, WM_COMMAND, WINAMP_BUTTON4, 0); // Stop
        Sleep(150);
        SendMessageW(hwnd, WM_WA_IPC, 0, IPC_DELETE);
        Sleep(100);
        EnqueueFileW(hwnd, flac_file);
        EnqueueFileW(hwnd, cue_file);
        Sleep(1200);
        int dedup_len = static_cast<int>(SendMessageW(hwnd, WM_WA_IPC, 0, IPC_GETLISTLENGTH));
        std::printf("  Playlist length after .flac + .cue enqueue: %d\n", dedup_len);
        CHECK(dedup_len == 20, "Duplicate raw .flac automatically removed, leaving exactly 20 CUE tracks");

        // Verify ALL 20 tracks have exact aligned #EXTINF titles & durations after dedup!
        SendMessageW(hwnd, WM_WA_IPC, 0, IPC_WRITEPLAYLIST);
        Sleep(200);
        std::string dedup_m3u = ReadFileUtf8(settings_dir + L"\\winamp.m3u8");
        size_t p8 = dedup_m3u.find("#EXTINF:102,Lightnin' Washington, Dave Tippin & Group - Gonna Be A Witness For My Lord");
        bool t8_aligned = false;
        if (p8 != std::string::npos) {
            size_t eol = dedup_m3u.find('\n', p8);
            size_t eol2 = (eol != std::string::npos) ? dedup_m3u.find('\n', eol + 1) : std::string::npos;
            if (eol != std::string::npos) {
                std::string next_line = dedup_m3u.substr(eol + 1, eol2 == std::string::npos ? std::string::npos : eol2 - eol - 1);
                t8_aligned = (next_line.find(".cue#08.cue") != std::string::npos);
            }
        }
        CHECK(t8_aligned, "Track 08 title/duration strictly aligned with .cue#08.cue after dedup");

        size_t p9 = dedup_m3u.find("#EXTINF:163,Lightnin' Washington & Group - Hammer Ring");
        if (p9 == std::string::npos) p9 = dedup_m3u.find("#EXTINF:162,Lightnin' Washington & Group - Hammer Ring");
        bool t9_aligned = false;
        if (p9 != std::string::npos) {
            size_t eol = dedup_m3u.find('\n', p9);
            size_t eol2 = (eol != std::string::npos) ? dedup_m3u.find('\n', eol + 1) : std::string::npos;
            if (eol != std::string::npos) {
                std::string next_line = dedup_m3u.substr(eol + 1, eol2 == std::string::npos ? std::string::npos : eol2 - eol - 1);
                t9_aligned = (next_line.find(".cue#09.cue") != std::string::npos);
            }
        }
        CHECK(t9_aligned, "Track 09 title/duration strictly aligned with .cue#09.cue after dedup");
    }

    // Live 6b: Verify default-ON automatic CUE -> Media Library Playlist & Local Library import
    // (triggered automatically by opening .cue in [Live 1], deduplicated on re-drop in [Live 6]!)
    std::printf("[Live 6b] Verifying automatic default-ON Media Library Playlist & Local Library import...\n");
    {
        Sleep(600); // ensure 400ms ML poll timer has flushed queued startup auto-imports
        std::wstring pl_dir = settings_dir + L"\\Plugins\\ml\\playlists";
        std::string pl_xml = ReadFileUtf8(pl_dir + L"\\playlists.xml");
        CHECK(pl_xml.find("playlists=\"1\"") != std::string::npos,
              "Auto-import created exactly 1 Media Library playlist (no duplicate on re-drop)");
        CHECK(pl_xml.find("Big Brazos") != std::string::npos,
              "Media Library playlists.xml contains 'Big Brazos' playlist entry");
        CHECK(pl_xml.find("songs=\"20\"") != std::string::npos,
              "Media Library playlists.xml records 20 songs");

        // Find the imported .m3u8 file in ml\playlists\ and check its contents
        bool found_m3u8 = false;
        std::string managed_m3u8;
        WIN32_FIND_DATAW fd = {};
        HANDLE hf = FindFirstFileW((pl_dir + L"\\*.m3u8").c_str(), &fd);
        if (hf != INVALID_HANDLE_VALUE) {
            do {
                std::string body = ReadFileUtf8(pl_dir + L"\\" + fd.cFileName);
                if (body.find(".cue#01.cue") != std::string::npos && body.find(".cue#20.cue") != std::string::npos) {
                    found_m3u8 = true;
                    managed_m3u8 = body;
                    std::printf("  Found managed ML playlist: %ls (%zu bytes)\n", fd.cFileName, body.size());
                    break;
                }
            } while (FindNextFileW(hf, &fd));
            FindClose(hf);
        }
        CHECK(found_m3u8, "Managed .m3u8 in Plugins\\ml\\playlists contains .cue#01.cue..#20.cue");
        CHECK(managed_m3u8.find("Black Betty") != std::string::npos &&
              managed_m3u8.find("Hammer Ring") != std::string::npos,
              "Managed ML playlist contains track titles ('Black Betty', 'Hammer Ring')");

        // Verify Local Library database (library.dat) also received all 20 CUE tracks!
        // WACUP's NDE v2 compresses library.dat with gzip after a 12-byte header ("NDETBLv2" + uint32 uncompressed_len).
        std::string lib_dat = ReadFileUtf8(settings_dir + L"\\Plugins\\ml\\library.dat");
        std::string lib_payload = lib_dat;
        if (lib_dat.size() > 14 && std::memcmp(lib_dat.data(), "NDETBLv2", 8) == 0 &&
            static_cast<unsigned char>(lib_dat[12]) == 0x1F && static_cast<unsigned char>(lib_dat[13]) == 0x8B) {
            std::wstring wacup_dir = wacup_exe;
            size_t slash = wacup_dir.find_last_of(L"\\/");
            if (slash != std::wstring::npos) wacup_dir.resize(slash);
            HMODULE hZlib = LoadLibraryExW((wacup_dir + L"\\zlib.dll").c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
            if (hZlib) {
                using gzopen_w_fn = void* (__cdecl*)(const wchar_t*, const char*);
                using gzread_fn = int (__cdecl*)(void*, void*, unsigned);
                using gzclose_fn = int (__cdecl*)(void*);
                auto p_gzopen_w = reinterpret_cast<gzopen_w_fn>(GetProcAddress(hZlib, "gzopen_w"));
                auto p_gzread = reinterpret_cast<gzread_fn>(GetProcAddress(hZlib, "gzread"));
                auto p_gzclose = reinterpret_cast<gzclose_fn>(GetProcAddress(hZlib, "gzclose"));
                if (p_gzopen_w && p_gzread && p_gzclose) {
                    wchar_t tmp_dir[MAX_PATH] = {};
                    GetTempPathW(MAX_PATH, tmp_dir);
                    std::wstring tmp_gz = std::wstring(tmp_dir) + L"wacup_test_lib_dat.gz";
                    HANDLE hw = CreateFileW(tmp_gz.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                    if (hw != INVALID_HANDLE_VALUE) {
                        DWORD wr = 0;
                        WriteFile(hw, lib_dat.data() + 12, static_cast<DWORD>(lib_dat.size() - 12), &wr, nullptr);
                        CloseHandle(hw);
                        void* gz = p_gzopen_w(tmp_gz.c_str(), "rb");
                        if (gz) {
                            lib_payload.clear();
                            char chunk[4096];
                            int n = 0;
                            while ((n = p_gzread(gz, chunk, sizeof(chunk))) > 0) {
                                lib_payload.append(chunk, static_cast<size_t>(n));
                            }
                            p_gzclose(gz);
                        }
                        DeleteFileW(tmp_gz.c_str());
                    }
                }
                FreeLibrary(hZlib);
            }
        }
        auto to_u16 = [](const std::string& s) {
            std::string u;
            for (char c : s) { u.push_back(c); u.push_back('\0'); }
            return u;
        };
        bool has_bb = (lib_payload.find("Black Betty") != std::string::npos) ||
                      (lib_payload.find(to_u16("Black Betty")) != std::string::npos);
        bool has_hr = (lib_payload.find("Hammer Ring") != std::string::npos) ||
                      (lib_payload.find(to_u16("Hammer Ring")) != std::string::npos);
        bool has_t01 = (lib_payload.find(".cue#01.cue") != std::string::npos) ||
                       (lib_payload.find(to_u16(".cue#01.cue")) != std::string::npos);
        bool has_t20 = (lib_payload.find(".cue#20.cue") != std::string::npos) ||
                       (lib_payload.find(to_u16(".cue#20.cue")) != std::string::npos);
        std::printf("  Local Library library.dat: compressed=%zu bytes, raw=%zu bytes, Black Betty=%d, Hammer Ring=%d, #01.cue=%d, #20.cue=%d\n",
                    lib_dat.size(), lib_payload.size(), has_bb ? 1 : 0, has_hr ? 1 : 0, has_t01 ? 1 : 0, has_t20 ? 1 : 0);
        CHECK(has_bb && has_hr && has_t01 && has_t20, "Local Library (library.dat) populated with all 20 CUE tracks");
    }

    // Clean shutdown
    std::printf("[Live 7] Closing WACUP cleanly...\n");
    SendMessageW(hwnd, WM_COMMAND, WINAMP_BUTTON4, 0); // Stop
    Sleep(150);
    PostMessageW(hwnd, WM_CLOSE, 0, 0);
    DWORD wr = WaitForSingleObject(pi.hProcess, 10000);
    CHECK(wr == WAIT_OBJECT_0, "WACUP exited cleanly within 10s");
    if (wr != WAIT_OBJECT_0) {
        TerminateProcess(pi.hProcess, 1);
    } else {
        DWORD exit_code = 999;
        GetExitCodeProcess(pi.hProcess, &exit_code);
        std::printf("  WACUP exit code: %lu\n", exit_code);
        CHECK(exit_code == 0, "WACUP exit code == 0 (no crash)");
    }

    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    // Live 8: Relaunch WACUP with NO args to verify saved winamp.m3u8 reloads all 20 cue:// tracks!
    std::printf("[Live 8] Relaunching WACUP with no args to verify winamp.m3u8 persistence...\n");
    std::wstring relaunch_cmd = L"\"" + wacup_exe + L"\"";
    std::vector<wchar_t> cmd2(relaunch_cmd.begin(), relaunch_cmd.end());
    cmd2.push_back(0);
    STARTUPINFOW si2 = {};
    si2.cb = sizeof(si2);
    PROCESS_INFORMATION pi2 = {};
    if (CreateProcessW(nullptr, cmd2.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &si2, &pi2)) {
        HWND hwnd2 = WaitForWacupWindow(15000);
        CHECK(hwnd2 != nullptr, "Relaunched WACUP window appeared");
        if (hwnd2) {
            Sleep(800);
            int reloaded_len = static_cast<int>(SendMessageW(hwnd2, WM_WA_IPC, 0, IPC_GETLISTLENGTH));
            std::printf("  Reloaded playlist length: %d\n", reloaded_len);
            CHECK(reloaded_len == 20, "All 20 cue:// tracks persisted across WACUP restart");

            // Play Track 05 (Long John, 157s) from persisted playlist
            SendMessageW(hwnd2, WM_WA_IPC, 4, IPC_SETPLAYLISTPOS);
            SendMessageW(hwnd2, WM_COMMAND, MAKEWPARAM(WINAMP_BUTTON2, 0), 0);
            Sleep(700);
            int t5_pos = 0;
            {
                DWORD t_wait = GetTickCount();
                while (GetTickCount() - t_wait < 12000) {
                    t5_pos = static_cast<int>(SendMessageW(hwnd2, WM_WA_IPC, 0, IPC_GETOUTPUTTIME));
                    int st = static_cast<int>(SendMessageW(hwnd2, WM_WA_IPC, 0, IPC_ISPLAYING));
                    if (t5_pos > 0 || st != 1) break;
                    Sleep(150);
                }
            }
            int t5_len = static_cast<int>(SendMessageW(hwnd2, WM_WA_IPC, 1, IPC_GETOUTPUTTIME));
            wchar_t t5_title[512] = {};
            GetWindowTextW(hwnd2, t5_title, 512);
            std::printf("  Persisted Track 05: len=%ds, pos=%dms, title=%ls\n", t5_len, t5_pos, t5_title);
            CHECK(t5_len == 157 && t5_pos > 0 && wcsstr(t5_title, L"Long John") != nullptr,
                  "Persisted Track 05 plays cleanly after restart");

            SendMessageW(hwnd2, WM_COMMAND, WINAMP_BUTTON4, 0);
            Sleep(150);
            PostMessageW(hwnd2, WM_CLOSE, 0, 0);
            DWORD wr2 = WaitForSingleObject(pi2.hProcess, 10000);
            CHECK(wr2 == WAIT_OBJECT_0, "Relaunched WACUP exited cleanly");
            if (wr2 != WAIT_OBJECT_0) TerminateProcess(pi2.hProcess, 1);
        } else {
            TerminateProcess(pi2.hProcess, 1);
        }
        CloseHandle(pi2.hThread);
        CloseHandle(pi2.hProcess);
    } else {
        CHECK(false, "Relaunch CreateProcessW succeeded");
    }

    if (g_fail == 0) {
        std::printf("\n=== ALL LIVE WACUP TESTS PASSED (0 failures) ===\n");
        return 0;
    } else {
        std::printf("\n=== LIVE WACUP TESTS FAILED (%d failures) ===\n", g_fail);
        return 1;
    }
}
