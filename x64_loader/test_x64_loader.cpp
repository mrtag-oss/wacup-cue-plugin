#include "pe_inspector.h"

#include <windows.h>
#include <cstdio>
#include <cwchar>
#include <fstream>
#include <string>
#include <vector>

using namespace x64loader;

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                      \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::printf("  [FAIL] %s (line %d)\n", (msg), __LINE__);          \
            ++g_failures;                                                     \
        }                                                                     \
    } while (0)

bool FileExists(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

void TestFilenameClassification() {
    std::printf("[Test 1] Filename classification...\n");
    CHECK(ClassifyByFilename(L"in_cuesheet.dll") == PluginCategory::Input, "in_cuesheet.dll -> Input");
    CHECK(ClassifyByFilename(L"IN_FLAC.DLL") == PluginCategory::Input, "IN_FLAC.DLL -> Input (case-insensitive)");
    CHECK(ClassifyByFilename(L"gen_custom.dll") == PluginCategory::General, "gen_custom.dll -> General");
    CHECK(ClassifyByFilename(L"out_wasapi.dll") == PluginCategory::Output, "out_wasapi.dll -> Output");
    CHECK(ClassifyByFilename(L"ml_scrobble.dll") == PluginCategory::MediaLibrary, "ml_scrobble.dll -> MediaLibrary");
    CHECK(ClassifyByFilename(L"dsp_sps.dll") == PluginCategory::Unknown, "dsp_* skipped (already native)");
    CHECK(ClassifyByFilename(L"vis_milk2.dll") == PluginCategory::Unknown, "vis_* skipped (already native)");
    CHECK(ClassifyByFilename(L"tak_deco_lib.dll") == PluginCategory::Unknown, "helper DLL -> Unknown");
    CHECK(ClassifyByFilename(L"in_cuesheet.dll.bak") == PluginCategory::Unknown, ".bak -> Unknown");
}

void TestPeInspection() {
    std::printf("[Test 2] Read-only PE inspection (x64, x86, helper, invalid)...\n");

    const std::wstring x64_cue = L"build\\x64\\in_cuesheet.dll";
    if (FileExists(x64_cue)) {
        auto r = InspectPluginPeFile(x64_cue);
        CHECK(r.valid && r.is_dll, "x64 in_cuesheet.dll is valid DLL");
        CHECK(r.arch == PeArch::X64, "x64 in_cuesheet.dll arch == X64");
        CHECK(r.has_in_export, "x64 in_cuesheet.dll exports winampGetInModule2");
        CHECK(!r.has_gen_export && !r.has_out_export && !r.has_ml_export, "x64 in_cuesheet.dll has only input export");
        CHECK(HasExpectedExportForCategory(r, PluginCategory::Input), "Category export match for Input");
    } else {
        std::printf("  [WARN] Skipped missing %ls\n", x64_cue.c_str());
    }

    const std::wstring x86_cue = L"build\\x86\\in_cuesheet.dll";
    if (FileExists(x86_cue)) {
        auto r = InspectPluginPeFile(x86_cue);
        CHECK(r.valid && r.is_dll, "x86 in_cuesheet.dll is valid DLL");
        CHECK(r.arch == PeArch::X86, "x86 in_cuesheet.dll arch == X86 (safely distinguished)");
        CHECK(r.has_in_export, "x86 in_cuesheet.dll PE32 export directory parsed");
    } else {
        std::printf("  [WARN] Skipped missing %ls\n", x86_cue.c_str());
    }

    const std::wstring loader_dll = L"build\\x64\\gen_bigclock2.dll";
    CHECK(FileExists(loader_dll), "build\\x64\\gen_bigclock2.dll exists");
    if (FileExists(loader_dll)) {
        auto r = InspectPluginPeFile(loader_dll);
        CHECK(r.valid && r.is_dll && r.arch == PeArch::X64, "gen_bigclock2.dll is valid x64 DLL");
        CHECK(r.has_gen_export, "gen_bigclock2.dll exports winampGetGeneralPurposePlugin");
        CHECK(HasExpectedExportForCategory(r, PluginCategory::General), "Category export match for General");
    }

    const std::wstring nde_dll = L"build\\x64\\nde.dll";
    if (FileExists(nde_dll)) {
        auto r = InspectPluginPeFile(nde_dll);
        CHECK(r.valid && r.is_dll && r.arch == PeArch::X64, "nde.dll is valid x64 DLL");
        CHECK(!r.has_in_export && !r.has_gen_export && !r.has_out_export && !r.has_ml_export,
              "Helper DLL nde.dll has no Winamp plugin exports");
    }

    // Truncated/corrupt PE must fail cleanly without crashing
    wchar_t tmp_dir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tmp_dir);
    std::wstring bad_path = std::wstring(tmp_dir) + L"test_x64_loader_corrupt.dll";
    {
        HANDLE hf = CreateFileW(bad_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hf != INVALID_HANDLE_VALUE) {
            const char junk[] = "MZ\x90\x00not-a-real-pe";
            DWORD wr = 0;
            WriteFile(hf, junk, sizeof(junk), &wr, nullptr);
            CloseHandle(hf);
        }
    }
    auto bad_r = InspectPluginPeFile(bad_path);
    CHECK(!bad_r.valid, "Corrupt/truncated DLL rejected safely");
    DeleteFileW(bad_path.c_str());

    auto missing_r = InspectPluginPeFile(L"C:\\nonexistent_dir_12345\\missing.dll");
    CHECK(!missing_r.valid, "Missing file rejected safely");
}

void TestFileExtensionsNormalization() {
    std::printf("[Test 2b] Input plug-in FileExtensions ANSI -> UTF-16LE normalization...\n");

    // 1. Narrow ANSI single pair ("CUE\0CUE Sheet (*.CUE)\0")
    {
        const char ansi[] = "CUE\0CUE Sheet (*.CUE)\0";
        NormalizedExtList norm;
        CHECK(DetectAndConvertAnsiFileExtensions(ansi, norm), "Detects narrow ANSI CUE FileExtensions");
        CHECK(norm.converted, "Marks narrow ANSI as converted");
        CHECK(norm.summary == L"CUE", "Summary == CUE");
        const wchar_t* w = norm.wide_buf.data();
        CHECK(std::wcscmp(w, L"CUE") == 0, "Converted ext == L\"CUE\"");
        const wchar_t* desc = w + std::wcslen(w) + 1;
        CHECK(std::wcscmp(desc, L"CUE Sheet (*.CUE)") == 0, "Converted desc == L\"CUE Sheet (*.CUE)\"");
        CHECK(*(desc + std::wcslen(desc) + 1) == L'\0', "Double-NUL terminated");
    }

    // 2. Narrow ANSI single-character extension ("A\0Type A (*.A)\0")
    {
        const char ansi[] = "A\0Type A (*.A)\0";
        NormalizedExtList norm;
        CHECK(DetectAndConvertAnsiFileExtensions(ansi, norm), "Detects 1-char narrow ANSI ext");
        CHECK(norm.converted, "1-char narrow ANSI converted (not confused with UTF-16LE)");
        CHECK(norm.summary == L"A", "Summary == A");
        const wchar_t* w = norm.wide_buf.data();
        CHECK(std::wcscmp(w, L"A") == 0, "Converted 1-char ext == L\"A\"");
        const wchar_t* desc = w + 2;
        CHECK(std::wcscmp(desc, L"Type A (*.A)") == 0, "Converted 1-char desc matches");
    }

    // 3. Narrow ANSI multiple pairs & semicolon-separated extensions
    {
        const char ansi[] = "MP3;MP2\0MPEG Audio (*.MP3;*.MP2)\0TAK\0TAK Lossless (*.TAK)\0";
        NormalizedExtList norm;
        CHECK(DetectAndConvertAnsiFileExtensions(ansi, norm), "Detects multi-pair narrow ANSI");
        CHECK(norm.converted, "Multi-pair narrow ANSI converted");
        CHECK(norm.summary == L"MP3;MP2, TAK", "Summary includes all pairs");
        const wchar_t* p = norm.wide_buf.data();
        CHECK(std::wcscmp(p, L"MP3;MP2") == 0, "Pair 1 ext");
        p += std::wcslen(p) + 1;
        CHECK(std::wcscmp(p, L"MPEG Audio (*.MP3;*.MP2)") == 0, "Pair 1 desc");
        p += std::wcslen(p) + 1;
        CHECK(std::wcscmp(p, L"TAK") == 0, "Pair 2 ext");
        p += std::wcslen(p) + 1;
        CHECK(std::wcscmp(p, L"TAK Lossless (*.TAK)") == 0, "Pair 2 desc");
        p += std::wcslen(p) + 1;
        CHECK(*p == L'\0', "Multi-pair double-NUL terminated");
    }

    // 4. Already UTF-16LE (native WACUP x64 format) -> left untouched
    {
        const wchar_t wide[] = L"CUE\0CUE Sheet (*.CUE)\0";
        NormalizedExtList norm;
        CHECK(DetectAndConvertAnsiFileExtensions(wide, norm), "Recognizes native UTF-16LE");
        CHECK(!norm.converted, "Native UTF-16LE not re-converted");
        CHECK(norm.summary == L"CUE", "UTF-16LE summary == CUE");
    }

    // 5. Null / empty / invalid binary data -> safely rejected
    {
        NormalizedExtList norm;
        CHECK(!DetectAndConvertAnsiFileExtensions(nullptr, norm), "Null rejected");
        const wchar_t empty[] = L"";
        CHECK(!DetectAndConvertAnsiFileExtensions(empty, norm), "Empty rejected");
        const unsigned char garbage[] = { 0xFF, 0xFE, 0x01, 0x00, 0x00, 0x00 };
        CHECK(!DetectAndConvertAnsiFileExtensions(garbage, norm), "Invalid binary rejected");
    }
}

void TestWinampDllResolution(const std::wstring& winamp_dll_path) {
    std::printf("[Test 3] Dynamic Winamp.dll x64 loader resolution (zero hardcoded RVAs)...\n");
    if (!FileExists(winamp_dll_path)) {
        std::printf("  [FAIL] Winamp.dll not found at: %ls\n", winamp_dll_path.c_str());
        ++g_failures;
        return;
    }

    HMODULE hImg = LoadLibraryExW(winamp_dll_path.c_str(), nullptr,
                                  DONT_RESOLVE_DLL_REFERENCES | LOAD_IGNORE_CODE_AUTHZ_LEVEL);
    CHECK(hImg != nullptr, "Mapped Winamp.dll x64 image for inspection");
    if (!hImg) return;

    WinampLoaderFns fns;
    bool ok = ResolveWinampLoaders(hImg, fns);
    std::printf("  Resolved: IN=0x%X (matches=%d), GEN=0x%X (matches=%d), OUT=0x%X (matches=%d), ML=0x%X (matches=%d), IN_VEC=0x%X\n",
                fns.rva_in, fns.match_count_in,
                fns.rva_gen, fns.match_count_gen,
                fns.rva_out, fns.match_count_out,
                fns.rva_ml, fns.match_count_ml,
                fns.rva_in_vec);

    CHECK(ok, "ResolveWinampLoaders returned true");
    CHECK(fns.load_in != nullptr && fns.match_count_in == 1, "Resolved unique LoadSingleInputPlugin");
    CHECK(fns.load_gen != nullptr && fns.match_count_gen == 1, "Resolved unique LoadSingleGenPlugin");
    CHECK(fns.load_out != nullptr && fns.match_count_out == 1, "Resolved unique LoadSingleOutPlugin");
    CHECK(fns.load_ml != nullptr && fns.match_count_ml == 1, "Resolved unique LoadSingleMlPlugin");
    CHECK(fns.get_in_modules != nullptr && fns.rva_in_vec != 0, "Resolved unique GetInModulesVector");
    CHECK(fns.rva_in != fns.rva_gen && fns.rva_in != fns.rva_out && fns.rva_in != fns.rva_ml,
          "All 4 resolved loader RVAs are distinct");

    FreeLibrary(hImg);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    TestFilenameClassification();
    TestPeInspection();
    TestFileExtensionsNormalization();

    std::wstring winamp_dll;
    if (argc >= 2 && argv[1] && argv[1][0]) {
        winamp_dll = argv[1];
    } else if (FileExists(L"C:\\Program Files\\WACUP\\Winamp.dll")) {
        winamp_dll = L"C:\\Program Files\\WACUP\\Winamp.dll";
    }
    if (!winamp_dll.empty()) {
        TestWinampDllResolution(winamp_dll);
    } else {
        std::printf("[WARN] Winamp.dll x64 path not supplied; skipping live resolution test.\n");
    }

    if (g_failures == 0) {
        std::printf("\n=== X64 LOADER TESTS PASSED (0 failures) ===\n");
        return 0;
    }
    std::printf("\n=== X64 LOADER TESTS FAILED (%d failures) ===\n", g_failures);
    return 1;
}
