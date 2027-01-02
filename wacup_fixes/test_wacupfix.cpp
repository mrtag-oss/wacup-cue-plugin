#include "wacupfix_helpers.h"
#include "../sdk/Winamp/gen.h"
#include "../sdk/gen_ml/ml.h"

#include <windows.h>
#include <cstdio>
#include <cwchar>
#include <string>

using namespace wacupfix;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::printf("  [FAIL] %s (line %d)\n", (msg), __LINE__);          \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

void TestPathHelpers() {
    std::printf("[Test 1] Path normalization, Cyrillic case-folding & CUE detection...\n");
    CHECK(NormalizePathForCompare(L"C:/Music/1#Период Первый 1999\\09.MP3") ==
          NormalizePathForCompare(L"c:\\music\\1#период первый 1999\\09.mp3"),
          "Unicode Cyrillic & slash normalization matches");
    CHECK(NormalizePathForCompare(L"C:\\Folder\\") == L"c:\\folder",
          "Trailing slash stripped");
    CHECK(NormalizePathForCompare(L"C:\\") == L"c:\\",
          "Drive root slash preserved");

    CHECK(IsBareCuePath(L"C:\\Albums\\album.cue"), "Bare .cue detected");
    CHECK(IsBareCuePath(L"C:\\Albums\\ALBUM.CUE"), "Uppercase bare .CUE detected");
    CHECK(!IsBareCuePath(L"C:\\Albums\\album.cue#01.cue"), "Virtual URI is not bare .cue");
    CHECK(IsVirtualCueUri(L"C:\\Albums\\album.cue#01.cue"), "Virtual .cue#01.cue detected");
    CHECK(IsVirtualCueUri(L"cue://C:\\Albums\\album.cue#3"), "cue:// URI detected");
    CHECK(IsCuePathOrUri(L"C:\\Albums\\album.cue") && IsCuePathOrUri(L"C:\\Albums\\album.cue#09.cue"),
          "IsCuePathOrUri covers both forms");
    CHECK(!IsCuePathOrUri(L"C:\\Albums\\09 Поиграем_.mp3"), "MP3 is not CUE");
    CHECK(!IsCuePathOrUri(L"C:\\Albums\\track#01.mp3"), "MP3 with #01 is not CUE");

    // CanonicalizePathIfShortW: fast no-op on paths without '~' and on URLs
    CHECK(CanonicalizePathIfShortW(L"C:\\Music\\NoTilde.mp3") == L"C:\\Music\\NoTilde.mp3",
          "No-tilde path returned untouched");
    CHECK(CanonicalizePathIfShortW(L"http://example.com/~user/stream.mp3") == L"http://example.com/~user/stream.mp3",
          "URL with tilde returned untouched");

    // Real filesystem 8.3 short-path roundtrip test if short names are enabled on TEMP volume
    wchar_t tmp_dir[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tmp_dir) > 0) {
        std::wstring long_path = std::wstring(tmp_dir) + L"wacupfix_long_test_file_09_Poigraem.tmp";
        HANDLE hf = CreateFileW(long_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            CloseHandle(hf);
            wchar_t short_buf[MAX_PATH] = {};
            DWORD sn = GetShortPathNameW(long_path.c_str(), short_buf, MAX_PATH);
            if (sn > 0 && sn < MAX_PATH) {
                std::wstring canon = CanonicalizePathIfShortW(short_buf);
                CHECK(NormalizePathForCompare(canon) == NormalizePathForCompare(long_path),
                      "8.3 short path expands back to canonical long path");
            }
            DeleteFileW(long_path.c_str());
        }
    }
}

void TestViewSignatureAndHash() {
    std::printf("[Test 2] MlViewListSignature refresh detection & 64-bit hash...\n");
    HWND fake_view_a = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1001));
    HWND fake_view_b = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x2002));

    MlViewListSignature before;
    before.view = fake_view_a;
    before.cnt[0] = 2; // albums
    before.cnt[3] = 2; // tracks
    before.valid = true;

    MlViewListSignature same = before;
    CHECK(!DidMlViewAlreadyRefresh(before, same), "Unchanged counts -> not refreshed");

    // Decrease (e.g. startup dedup removed a duplicate track) must NOT be treated as refresh for a newly added track
    MlViewListSignature decreased = before;
    decreased.cnt[3] = 1;
    CHECK(!DidMlViewAlreadyRefresh(before, decreased), "Decreased track count -> still needs refresh");

    // Strictly increased count -> ml_ll already refreshed view
    MlViewListSignature increased = before;
    increased.cnt[0] = 3;
    CHECK(DidMlViewAlreadyRefresh(before, increased), "Increased album count -> already refreshed");

    MlViewListSignature switched = before;
    switched.view = fake_view_b;
    CHECK(DidMlViewAlreadyRefresh(before, switched), "Switched view HWND -> already refreshed");

    MlViewListSignature invalid;
    CHECK(!DidMlViewAlreadyRefresh(invalid, same), "Invalid pre-play signature -> safe false");

    CHECK(HashWString64(L"a") != HashWString64(L"b"), "Distinct strings produce distinct 64-bit hashes");
    CHECK(HashWString64(L"1#период первый 1999") == HashWString64(L"1#период первый 1999"),
          "HashWString64 is deterministic");
}

void TestDllExportsAndAbi(const std::wstring& dll_path) {
    std::printf("[Test 3] Loading %ls and verifying exports & ABI...\n", dll_path.c_str());
    CHECK(FileExistsW(dll_path), "gen_wacupfix.dll exists on disk");
    HMODULE hm = LoadLibraryW(dll_path.c_str());
    CHECK(hm != nullptr, "LoadLibraryW(gen_wacupfix.dll) succeeds");
    if (!hm) return;

    using GetGenFn = void* (__cdecl *)();
    using UninstallFn = int (__cdecl *)(HINSTANCE, HWND, int);
    auto fn_get = reinterpret_cast<GetGenFn>(GetProcAddress(hm, "winampGetGeneralPurposePlugin"));
    auto fn_uninst = reinterpret_cast<UninstallFn>(GetProcAddress(hm, "winampUninstallPlugin"));
    CHECK(fn_get != nullptr, "Exports winampGetGeneralPurposePlugin");
    CHECK(fn_uninst != nullptr, "Exports winampUninstallPlugin");
    if (fn_uninst) {
        CHECK(fn_uninst(hm, nullptr, 0) == GEN_PLUGIN_UNINSTALL_REBOOT,
              "winampUninstallPlugin returns GEN_PLUGIN_UNINSTALL_REBOOT");
    }

    if (fn_get) {
        void* raw = fn_get();
        CHECK(raw != nullptr, "winampGetGeneralPurposePlugin returns non-null");
#ifdef _WIN64
        struct GenX64View {
            int version;
            unsigned int pad0;
            wchar_t* description;
            int (__cdecl *init)();
            void (__cdecl *config)();
            void (__cdecl *quit)();
            HWND hwndParent;
            HINSTANCE hDllInstance;
        };
        const auto* p = reinterpret_cast<const GenX64View*>(raw);
        CHECK(p->version == 0x12, "x64 plugin version == GPPHDR_VER_WACUP (0x12)");
        CHECK(p->description != nullptr && wcsncmp(p->description, L"wacup(gen_wacupfix.dll)", 23) == 0,
              "x64 initial description matches wacup(gen_wacupfix.dll) validator");
        CHECK(p->init != nullptr && p->config != nullptr && p->quit != nullptr,
              "x64 init/config/quit callbacks populated");
        CHECK(sizeof(itemRecordW) == 0xF0, "x64 itemRecordW == 0xF0");
#else
        const auto* p = reinterpret_cast<const winampGeneralPurposePlugin*>(raw);
        CHECK(p->version == GPPHDR_VER_U, "x86 plugin version == GPPHDR_VER_U (0x11)");
        const wchar_t* desc = reinterpret_cast<const wchar_t*>(p->description);
        CHECK(desc != nullptr && desc[0] != L'\0', "x86 Unicode description non-empty");
        CHECK(p->init != nullptr && p->config != nullptr && p->quit != nullptr,
              "x86 init/config/quit callbacks populated");
        CHECK(sizeof(itemRecordW) == 0x80, "x86 itemRecordW == 0x80");
#endif
    }

    FreeLibrary(hm);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    TestPathHelpers();
    TestViewSignatureAndHash();

#ifdef _WIN64
    std::wstring dll_path = (argc >= 2 && argv[1] && argv[1][0]) ? argv[1] : L"build\\x64\\gen_wacupfix.dll";
#else
    std::wstring dll_path = (argc >= 2 && argv[1] && argv[1][0]) ? argv[1] : L"build\\x86\\gen_wacupfix.dll";
#endif
    TestDllExportsAndAbi(dll_path);

    if (g_failures == 0) {
        std::printf("\n=== WACUPFIX TESTS PASSED (0 failures) ===\n");
        return 0;
    }
    std::printf("\n=== WACUPFIX TESTS FAILED (%d failures) ===\n", g_failures);
    return 1;
}
