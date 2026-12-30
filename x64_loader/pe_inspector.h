#pragma once

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace x64loader {

enum class PluginCategory {
    Unknown = 0,
    Output,
    Input,
    MediaLibrary,
    General
};

enum class PeArch {
    Invalid = 0,
    X86,
    X64,
    Other
};

struct PeInspectionResult {
    bool valid = false;
    bool is_dll = false;
    PeArch arch = PeArch::Invalid;
    bool has_in_export = false;
    bool has_gen_export = false;
    bool has_out_export = false;
    bool has_ml_export = false;
    bool has_dsp_export = false;
    bool has_vis_export = false;
};

inline std::wstring ToLowerAsciiW(const std::wstring& s) {
    std::wstring out = s;
    for (wchar_t& ch : out) {
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch - L'A' + L'a');
        }
    }
    return out;
}

inline bool StartsWithInsensitiveW(const std::wstring& s, const wchar_t* prefix) {
    size_t plen = wcslen(prefix);
    if (s.size() < plen) return false;
    return _wcsnicmp(s.c_str(), prefix, plen) == 0;
}

inline bool EndsWithInsensitiveW(const std::wstring& s, const wchar_t* suffix) {
    size_t slen = wcslen(suffix);
    if (s.size() < slen) return false;
    return _wcsicmp(s.c_str() + (s.size() - slen), suffix) == 0;
}

inline PluginCategory ClassifyByFilename(const std::wstring& filename) {
    if (!EndsWithInsensitiveW(filename, L".dll")) {
        return PluginCategory::Unknown;
    }
    if (StartsWithInsensitiveW(filename, L"out_")) return PluginCategory::Output;
    if (StartsWithInsensitiveW(filename, L"in_")) return PluginCategory::Input;
    if (StartsWithInsensitiveW(filename, L"ml_")) return PluginCategory::MediaLibrary;
    if (StartsWithInsensitiveW(filename, L"gen_")) return PluginCategory::General;
    return PluginCategory::Unknown;
}

inline bool HasExpectedExportForCategory(const PeInspectionResult& info, PluginCategory cat) {
    switch (cat) {
        case PluginCategory::Input:        return info.has_in_export;
        case PluginCategory::General:      return info.has_gen_export;
        case PluginCategory::Output:       return info.has_out_export;
        case PluginCategory::MediaLibrary: return info.has_ml_export;
        default:                           return false;
    }
}

inline const wchar_t* CategoryDisplayName(PluginCategory cat) {
    switch (cat) {
        case PluginCategory::Output:       return L"Output";
        case PluginCategory::Input:        return L"Input";
        case PluginCategory::MediaLibrary: return L"Media Library";
        case PluginCategory::General:      return L"General";
        default:                           return L"Other";
    }
}

inline const wchar_t* ArchDisplayName(PeArch arch) {
    switch (arch) {
        case PeArch::X64:   return L"x64";
        case PeArch::X86:   return L"x86 (32-bit)";
        case PeArch::Other: return L"Other";
        default:            return L"Invalid";
    }
}

namespace detail {

inline bool RvaToFileOffset(uint32_t rva,
                            const IMAGE_SECTION_HEADER* sections,
                            uint16_t num_sections,
                            size_t file_size,
                            size_t& out_offset) {
    for (uint16_t i = 0; i < num_sections; ++i) {
        const auto& sec = sections[i];
        uint32_t span = sec.Misc.VirtualSize ? sec.Misc.VirtualSize : sec.SizeOfRawData;
        if (rva >= sec.VirtualAddress && (rva - sec.VirtualAddress) < span) {
            uint32_t delta = rva - sec.VirtualAddress;
            if (delta >= sec.SizeOfRawData) {
                return false;
            }
            uint64_t off64 = static_cast<uint64_t>(sec.PointerToRawData) + static_cast<uint64_t>(delta);
            if (off64 >= static_cast<uint64_t>(file_size)) {
                return false;
            }
            out_offset = static_cast<size_t>(off64);
            return true;
        }
    }
    return false;
}

inline bool ReadCStringBounded(const uint8_t* base, size_t total_size, size_t offset, std::string& out, size_t max_len = 128) {
    if (offset >= total_size) return false;
    size_t limit = std::min(total_size - offset, max_len);
    const char* p = reinterpret_cast<const char*>(base + offset);
    for (size_t i = 0; i < limit; ++i) {
        if (p[i] == '\0') {
            out.assign(p, i);
            return true;
        }
    }
    return false;
}

} // namespace detail

// Inspects a PE file on disk via read-only file mapping without calling LoadLibrary or executing DllMain.
inline PeInspectionResult InspectPluginPeFile(const std::wstring& full_path) {
    PeInspectionResult res;

    HANDLE hFile = CreateFileW(full_path.c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return res;
    }

    LARGE_INTEGER li_size = {};
    if (!GetFileSizeEx(hFile, &li_size) || li_size.QuadPart < static_cast<LONGLONG>(sizeof(IMAGE_DOS_HEADER))) {
        CloseHandle(hFile);
        return res;
    }
    const size_t file_size = static_cast<size_t>(li_size.QuadPart);

    HANDLE hMap = CreateFileMappingW(hFile, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (!hMap) {
        CloseHandle(hFile);
        return res;
    }

    const uint8_t* data = static_cast<const uint8_t*>(MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, 0));
    if (!data) {
        CloseHandle(hMap);
        CloseHandle(hFile);
        return res;
    }

    auto cleanup = [&]() {
        UnmapViewOfFile(data);
        CloseHandle(hMap);
        CloseHandle(hFile);
    };

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(data);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        cleanup();
        return res;
    }

    const size_t nt_off = static_cast<size_t>(dos->e_lfanew);
    constexpr size_t kNtPrefixBytes = sizeof(uint32_t) + sizeof(IMAGE_FILE_HEADER);
    if (file_size < kNtPrefixBytes || nt_off > file_size - kNtPrefixBytes) {
        cleanup();
        return res;
    }

    uint32_t pe_sig = 0;
    std::memcpy(&pe_sig, data + nt_off, sizeof(pe_sig));
    if (pe_sig != IMAGE_NT_SIGNATURE) {
        cleanup();
        return res;
    }

    const auto* file_hdr = reinterpret_cast<const IMAGE_FILE_HEADER*>(data + nt_off + sizeof(uint32_t));
    res.valid = true;
    res.is_dll = (file_hdr->Characteristics & IMAGE_FILE_DLL) != 0;

    if (file_hdr->Machine == IMAGE_FILE_MACHINE_AMD64) {
        res.arch = PeArch::X64;
    } else if (file_hdr->Machine == IMAGE_FILE_MACHINE_I386) {
        res.arch = PeArch::X86;
    } else {
        res.arch = PeArch::Other;
    }

    const size_t opt_off = nt_off + kNtPrefixBytes;
    if (file_hdr->SizeOfOptionalHeader > file_size - opt_off) {
        cleanup();
        return res;
    }

    const size_t sec_off = opt_off + file_hdr->SizeOfOptionalHeader;
    const size_t sec_bytes = static_cast<size_t>(file_hdr->NumberOfSections) * sizeof(IMAGE_SECTION_HEADER);
    if (sec_bytes > file_size - sec_off) {
        cleanup();
        return res;
    }
    const auto* sections = reinterpret_cast<const IMAGE_SECTION_HEADER*>(data + sec_off);

    uint32_t export_rva = 0;
    uint32_t export_size = 0;
    if (file_hdr->SizeOfOptionalHeader >= 2) {
        uint16_t magic = 0;
        std::memcpy(&magic, data + opt_off, sizeof(magic));
        if (magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
            file_hdr->SizeOfOptionalHeader >= sizeof(IMAGE_OPTIONAL_HEADER64)) {
            const auto* opt64 = reinterpret_cast<const IMAGE_OPTIONAL_HEADER64*>(data + opt_off);
            if (opt64->NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_EXPORT) {
                export_rva = opt64->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
                export_size = opt64->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size;
            }
        } else if (magic == IMAGE_NT_OPTIONAL_HDR32_MAGIC &&
                   file_hdr->SizeOfOptionalHeader >= sizeof(IMAGE_OPTIONAL_HEADER32)) {
            const auto* opt32 = reinterpret_cast<const IMAGE_OPTIONAL_HEADER32*>(data + opt_off);
            if (opt32->NumberOfRvaAndSizes > IMAGE_DIRECTORY_ENTRY_EXPORT) {
                export_rva = opt32->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress;
                export_size = opt32->DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size;
            }
        }
    }

    if (export_rva != 0 && export_size >= sizeof(IMAGE_EXPORT_DIRECTORY)) {
        size_t exp_off = 0;
        if (detail::RvaToFileOffset(export_rva, sections, file_hdr->NumberOfSections, file_size, exp_off) &&
            file_size - exp_off >= sizeof(IMAGE_EXPORT_DIRECTORY)) {
            const auto* exp_dir = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(data + exp_off);
            size_t names_off = 0;
            if (exp_dir->NumberOfNames > 0 && exp_dir->NumberOfNames < 65536 &&
                detail::RvaToFileOffset(exp_dir->AddressOfNames, sections, file_hdr->NumberOfSections, file_size, names_off)) {
                size_t names_bytes = static_cast<size_t>(exp_dir->NumberOfNames) * sizeof(uint32_t);
                if (names_bytes <= file_size - names_off) {
                    const auto* name_rvas = reinterpret_cast<const uint32_t*>(data + names_off);
                    std::string sym;
                    for (uint32_t i = 0; i < exp_dir->NumberOfNames; ++i) {
                        size_t sym_off = 0;
                        if (detail::RvaToFileOffset(name_rvas[i], sections, file_hdr->NumberOfSections, file_size, sym_off) &&
                            detail::ReadCStringBounded(data, file_size, sym_off, sym)) {
                            if (sym == "winampGetInModule2") {
                                res.has_in_export = true;
                            } else if (sym == "winampGetGeneralPurposePlugin") {
                                res.has_gen_export = true;
                            } else if (sym == "winampGetOutModule") {
                                res.has_out_export = true;
                            } else if (sym == "winampGetMediaLibraryPlugin") {
                                res.has_ml_export = true;
                            } else if (sym == "winampDSPGetHeader2") {
                                res.has_dsp_export = true;
                            } else if (sym == "winampVisGetHeader") {
                                res.has_vis_export = true;
                            }
                        }
                    }
                }
            }
        }
    }

    cleanup();
    return res;
}

struct WinampInModuleVecX64 {
    void** begin;
    void** end;
    void** cap;
};

// Signatures of WACUP x64 Winamp.dll single-plugin loaders (verified against Winamp.dll x64).
struct WinampLoaderFns {
    using LoadInFn  = bool(__fastcall*)(const wchar_t* filename, void* timer_or_null, uint8_t force_even_if_loaded, HMODULE* out_slot_or_null);
    using LoadGenFn = bool(__fastcall*)(const wchar_t* filename, void* timer_or_null, int force_even_if_loaded, HMODULE* out_slot_or_null);
    using LoadOutFn = bool(__fastcall*)(const wchar_t* filename, void* unused_rdx, HMODULE* out_slot_or_null);
    using LoadMlFn  = bool(__fastcall*)(const wchar_t* filename, int ml_mode, void* timer_or_null, HMODULE* out_slot_or_null);
    using GetInModulesFn = WinampInModuleVecX64*(__fastcall*)(int* out_count_or_null);

    LoadInFn  load_in  = nullptr;
    LoadGenFn load_gen = nullptr;
    LoadOutFn load_out = nullptr;
    LoadMlFn  load_ml  = nullptr;
    GetInModulesFn get_in_modules = nullptr;

    uint32_t rva_in  = 0;
    uint32_t rva_gen = 0;
    uint32_t rva_out = 0;
    uint32_t rva_ml  = 0;
    uint32_t rva_in_vec = 0;

    int match_count_in  = 0;
    int match_count_gen = 0;
    int match_count_out = 0;
    int match_count_ml  = 0;

    bool AnyResolved() const {
        return load_in || load_gen || load_out || load_ml;
    }
};

namespace detail {

#ifdef _WIN64
struct RuntimeFunctionEntry {
    uint32_t BeginAddress;
    uint32_t EndAddress;
    uint32_t UnwindData;
};

// Resolves the root function BeginAddress RVA for a code RVA using the in-memory PE .pdata directory.
inline uint32_t LookupFunctionBeginRvaFromPdata(const uint8_t* image_base,
                                                const IMAGE_NT_HEADERS64* nt,
                                                uint32_t image_size,
                                                uint32_t code_rva) {
    if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXCEPTION) {
        return 0;
    }
    const auto& exc = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (exc.VirtualAddress == 0 || exc.Size < sizeof(RuntimeFunctionEntry) ||
        exc.VirtualAddress > image_size || exc.Size > image_size - exc.VirtualAddress) {
        return 0;
    }

    const auto* entries = reinterpret_cast<const RuntimeFunctionEntry*>(image_base + exc.VirtualAddress);
    const size_t count = exc.Size / sizeof(RuntimeFunctionEntry);

    size_t lo = 0;
    size_t hi = count;
    const RuntimeFunctionEntry* found = nullptr;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (code_rva < entries[mid].BeginAddress) {
            hi = mid;
        } else if (code_rva >= entries[mid].EndAddress) {
            lo = mid + 1;
        } else {
            found = &entries[mid];
            break;
        }
    }
    if (!found) {
        return 0;
    }

    // Follow UNW_FLAG_CHAININFO if the MSVC compiler split this function into hot/cold regions.
    RuntimeFunctionEntry cur = *found;
    for (int depth = 0; depth < 8; ++depth) {
        uint32_t uw_rva = cur.UnwindData;
        if ((uw_rva & 1u) != 0) {
            // Indirection to another RUNTIME_FUNCTION
            uint32_t ref_rva = uw_rva & ~1u;
            if (ref_rva > image_size || sizeof(RuntimeFunctionEntry) > image_size - ref_rva) break;
            std::memcpy(&cur, image_base + ref_rva, sizeof(cur));
            continue;
        }
        if (uw_rva > image_size || 4u > image_size - uw_rva) break;
        const uint8_t* uw = image_base + uw_rva;
        uint8_t flags = static_cast<uint8_t>((uw[0] >> 3) & 0x1Fu);
        if ((flags & 0x04u) == 0) { // UNW_FLAG_CHAININFO == 0x4
            break;
        }
        uint8_t code_count = uw[2];
        size_t aligned_codes = (static_cast<size_t>(code_count) + 1u) & ~static_cast<size_t>(1u);
        size_t chain_rva = static_cast<size_t>(uw_rva) + 4u + aligned_codes * 2u;
        if (chain_rva > image_size || sizeof(RuntimeFunctionEntry) > image_size - chain_rva) break;
        std::memcpy(&cur, image_base + chain_rva, sizeof(cur));
    }

    return cur.BeginAddress;
}

inline bool LookupFunctionRangeFromPdata(const uint8_t* image_base,
                                         const IMAGE_NT_HEADERS64* nt,
                                         uint32_t image_size,
                                         uint32_t begin_rva,
                                         uint32_t& out_end_rva) {
    out_end_rva = 0;
    if (nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_EXCEPTION) return false;
    const auto& exc = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (exc.VirtualAddress == 0 || exc.Size < sizeof(RuntimeFunctionEntry) ||
        exc.VirtualAddress > image_size || exc.Size > image_size - exc.VirtualAddress) return false;
    const auto* entries = reinterpret_cast<const RuntimeFunctionEntry*>(image_base + exc.VirtualAddress);
    const size_t count = exc.Size / sizeof(RuntimeFunctionEntry);
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].BeginAddress == begin_rva && entries[i].EndAddress > begin_rva &&
            entries[i].EndAddress <= image_size) {
            out_end_rva = entries[i].EndAddress;
            return true;
        }
    }
    return false;
}

// Finds GetInModulesVector (std::vector<In_Module*>* (__fastcall*)(int*)) dynamically inside LoadSingleInputPlugin:
// looks for `xor ecx, ecx; call rel32` followed closely by reading [rax+0x08] and [rax+0x10] (std::vector::push_back).
inline uint32_t FindGetInModulesVectorRva(const uint8_t* image_base,
                                          const IMAGE_NT_HEADERS64* nt,
                                          uint32_t load_in_begin_rva) {
    const uint32_t image_size = nt->OptionalHeader.SizeOfImage;
    uint32_t end_rva = 0;
    if (!LookupFunctionRangeFromPdata(image_base, nt, image_size, load_in_begin_rva, end_rva)) {
        return 0;
    }

    std::set<uint32_t> candidates;
    for (uint32_t rva = load_in_begin_rva; end_rva > 24 && rva < end_rva - 24; ++rva) {
        // Match `33 C9 E8 <rel32>` (`xor ecx, ecx; call target`)
        if (image_base[rva] != 0x33 || image_base[rva + 1] != 0xC9 || image_base[rva + 2] != 0xE8) {
            continue;
        }
        int32_t rel = 0;
        std::memcpy(&rel, image_base + rva + 3, sizeof(rel));
        int64_t target = static_cast<int64_t>(rva) + 7 + static_cast<int64_t>(rel);
        if (target <= 0 || target >= static_cast<int64_t>(image_size)) continue;

        // Verify std::vector {begin, end(+8), cap(+16)} reads right after the call
        bool reads_off8 = false;
        bool reads_off10 = false;
        for (uint32_t k = rva + 7; k <= end_rva - 4 && (k - rva) < 28; ++k) {
            // `48/4C 8B <mod=01, rm=000 (rax)> <disp8>` => (modrm & 0xC7) == 0x40
            if ((image_base[k] == 0x48 || image_base[k] == 0x4C) &&
                image_base[k + 1] == 0x8B &&
                (image_base[k + 2] & 0xC7u) == 0x40u) {
                if (image_base[k + 3] == 0x08) reads_off8 = true;
                if (image_base[k + 3] == 0x10) reads_off10 = true;
            }
        }
        if (reads_off8 && reads_off10) {
            candidates.insert(static_cast<uint32_t>(target));
        }
    }

    return (candidates.size() == 1) ? *candidates.begin() : 0;
}

// Finds all exact NUL-terminated ASCII occurrences of `needle` inside readable non-executable sections,
// then scans executable sections for RIP-relative `LEA r64, [rip + disp32]` targeting those RVAs
// and returns the deduplicated enclosing function entry RVAs.
inline std::vector<uint32_t> FindFunctionBeginRvasReferencingString(const uint8_t* image_base,
                                                                    const IMAGE_NT_HEADERS64* nt,
                                                                    const char* needle) {
    std::vector<uint32_t> result;
    if (!image_base || !nt || !needle || !needle[0]) return result;

    const uint32_t image_size = nt->OptionalHeader.SizeOfImage;
    const size_t needle_len = std::strlen(needle);
    const auto* sections = IMAGE_FIRST_SECTION(nt);
    const uint16_t num_sections = nt->FileHeader.NumberOfSections;

    // 1. Collect all RVAs of exact NUL-terminated string `needle` in readable data sections.
    std::set<uint32_t> string_rvas;
    for (uint16_t i = 0; i < num_sections; ++i) {
        const auto& sec = sections[i];
        if ((sec.Characteristics & IMAGE_SCN_MEM_READ) == 0) continue;
        if ((sec.Characteristics & IMAGE_SCN_MEM_EXECUTE) != 0) continue;

        uint32_t vsize = sec.Misc.VirtualSize ? sec.Misc.VirtualSize : sec.SizeOfRawData;
        if (sec.VirtualAddress >= image_size) continue;
        uint32_t end_rva = static_cast<uint32_t>(std::min<uint64_t>(
            static_cast<uint64_t>(image_size),
            static_cast<uint64_t>(sec.VirtualAddress) + static_cast<uint64_t>(vsize)));
        const size_t sec_len = static_cast<size_t>(end_rva - sec.VirtualAddress);
        if (sec_len < needle_len + 1) continue;

        const uint8_t* sec_ptr = image_base + sec.VirtualAddress;
        for (size_t off = 0; off + needle_len < sec_len; ++off) {
            if (sec_ptr[off] == static_cast<uint8_t>(needle[0]) &&
                sec_ptr[off + needle_len] == 0 &&
                std::memcmp(sec_ptr + off, needle, needle_len) == 0) {
                // Ensure we didn't match a suffix of a longer identifier (previous byte must be 0 or start of section).
                if (off == 0 || sec_ptr[off - 1] == 0) {
                    string_rvas.insert(sec.VirtualAddress + static_cast<uint32_t>(off));
                }
            }
        }
    }

    if (string_rvas.empty()) {
        return result;
    }

    // 2. Scan executable sections for x64 RIP-relative LEA (48/4C 8D [mod=00, rm=101] disp32).
    std::set<uint32_t> func_begins;
    for (uint16_t i = 0; i < num_sections; ++i) {
        const auto& sec = sections[i];
        if ((sec.Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;

        uint32_t vsize = sec.Misc.VirtualSize ? sec.Misc.VirtualSize : sec.SizeOfRawData;
        if (sec.VirtualAddress >= image_size) continue;
        uint32_t end_rva = static_cast<uint32_t>(std::min<uint64_t>(
            static_cast<uint64_t>(image_size),
            static_cast<uint64_t>(sec.VirtualAddress) + static_cast<uint64_t>(vsize)));
        const size_t code_len = static_cast<size_t>(end_rva - sec.VirtualAddress);
        if (code_len < 7) continue;

        const uint8_t* code = image_base + sec.VirtualAddress;
        for (size_t off = 0; off + 7 <= code_len; ++off) {
            uint8_t b0 = code[off];
            if (b0 != 0x48 && b0 != 0x4C) continue;
            if (code[off + 1] != 0x8D) continue;
            uint8_t modrm = code[off + 2];
            if ((modrm & 0xC7u) != 0x05u) continue; // mod=00, rm=101 => [rip + disp32]

            int32_t disp = 0;
            std::memcpy(&disp, code + off + 3, sizeof(disp));
            int64_t next_rip_rva = static_cast<int64_t>(sec.VirtualAddress) + static_cast<int64_t>(off) + 7;
            int64_t target_rva = next_rip_rva + static_cast<int64_t>(disp);
            if (target_rva <= 0 || target_rva >= static_cast<int64_t>(image_size)) continue;

            if (string_rvas.count(static_cast<uint32_t>(target_rva)) != 0) {
                uint32_t site_rva = sec.VirtualAddress + static_cast<uint32_t>(off);
                uint32_t begin_rva = LookupFunctionBeginRvaFromPdata(image_base, nt, image_size, site_rva);
                if (begin_rva != 0 && begin_rva < image_size) {
                    func_begins.insert(begin_rva);
                }
            }
        }
    }

    result.assign(func_begins.begin(), func_begins.end());
    return result;
}
#endif

} // namespace detail

// Dynamically resolves WACUP x64 Winamp.dll's 4 single-plugin loader routines without any hardcoded RVAs.
// Works on both a live loaded HMODULE and an image mapped with DONT_RESOLVE_DLL_REFERENCES / LOAD_LIBRARY_AS_IMAGE_RESOURCE.
inline bool ResolveWinampLoaders(HMODULE hWinampDll, WinampLoaderFns& out) {
    out = WinampLoaderFns{};
#ifndef _WIN64
    (void)hWinampDll;
    return false;
#else
    if (!hWinampDll) {
        return false;
    }

    // Clear low flag bits in case hWinampDll came from LOAD_LIBRARY_AS_IMAGE_RESOURCE.
    const auto raw_addr = reinterpret_cast<uintptr_t>(hWinampDll) & ~static_cast<uintptr_t>(3);
    const auto* image_base = reinterpret_cast<const uint8_t*>(raw_addr);

    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image_base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image_base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        return false;
    }

    auto resolve_one = [&](const char* export_name, uint32_t& out_rva, int& out_count) -> uintptr_t {
        auto matches = detail::FindFunctionBeginRvasReferencingString(image_base, nt, export_name);
        out_count = static_cast<int>(matches.size());
        if (matches.size() == 1) {
            out_rva = matches[0];
            return raw_addr + static_cast<uintptr_t>(matches[0]);
        }
        return 0;
    };

    if (uintptr_t addr = resolve_one("winampGetInModule2", out.rva_in, out.match_count_in)) {
        out.load_in = reinterpret_cast<WinampLoaderFns::LoadInFn>(addr);
        uint32_t vec_rva = detail::FindGetInModulesVectorRva(image_base, nt, out.rva_in);
        if (vec_rva != 0) {
            out.rva_in_vec = vec_rva;
            out.get_in_modules = reinterpret_cast<WinampLoaderFns::GetInModulesFn>(
                raw_addr + static_cast<uintptr_t>(vec_rva));
        }
    }
    if (uintptr_t addr = resolve_one("winampGetGeneralPurposePlugin", out.rva_gen, out.match_count_gen)) {
        out.load_gen = reinterpret_cast<WinampLoaderFns::LoadGenFn>(addr);
    }
    if (uintptr_t addr = resolve_one("winampGetOutModule", out.rva_out, out.match_count_out)) {
        out.load_out = reinterpret_cast<WinampLoaderFns::LoadOutFn>(addr);
    }
    if (uintptr_t addr = resolve_one("winampGetMediaLibraryPlugin", out.rva_ml, out.match_count_ml)) {
        out.load_ml = reinterpret_cast<WinampLoaderFns::LoadMlFn>(addr);
    }

    return out.AnyResolved();
#endif
}

struct NormalizedExtList {
    bool converted = false;
    std::vector<wchar_t> wide_buf;
    std::wstring summary;
};

namespace detail {

inline bool IsValidExtCharW(wchar_t ch) {
    if ((ch >= L'A' && ch <= L'Z') || (ch >= L'a' && ch <= L'z') || (ch >= L'0' && ch <= L'9')) {
        return true;
    }
    return ch == L';' || ch == L'_' || ch == L'-' || ch == L'.' ||
           ch == L'+' || ch == L'*' || ch == L'#' || ch == L' ';
}

inline bool IsValidExtCharA(unsigned char ch) {
    return ch < 0x80 && IsValidExtCharW(static_cast<wchar_t>(ch));
}

inline bool ParseUtf16DoubleNullExtList(const uint8_t* raw, size_t max_wchars, std::wstring& out_summary) {
    out_summary.clear();
    const auto* w = reinterpret_cast<const wchar_t*>(raw);
    if (!w || w[0] == 0) return false;

    size_t pos = 0;
    int pairs = 0;
    while (pos < max_wchars && w[pos] != 0 && pairs < 256) {
        size_t ext_start = pos;
        while (pos < max_wchars && w[pos] != 0) {
            if (!IsValidExtCharW(w[pos])) {
                return false;
            }
            ++pos;
        }
        if (pos == ext_start || pos >= max_wchars) return false;
        std::wstring ext(w + ext_start, pos - ext_start);
        ++pos; // skip NUL after ext

        size_t desc_start = pos;
        while (pos < max_wchars && w[pos] != 0) {
            // Reject control characters that indicate misread narrow text
            if (w[pos] < 0x20) return false;
            ++pos;
        }
        if (pos == desc_start || pos >= max_wchars) return false;
        ++pos; // skip NUL after desc

        if (!out_summary.empty()) out_summary += L", ";
        out_summary += ext;
        ++pairs;
    }

    return pairs > 0 && pos < max_wchars && w[pos] == 0;
}

inline bool ParseAnsiDoubleNullExtList(const uint8_t* raw,
                                       size_t max_bytes,
                                       std::vector<wchar_t>& out_wide,
                                       std::wstring& out_summary) {
    out_wide.clear();
    out_summary.clear();
    const auto* s = reinterpret_cast<const char*>(raw);
    if (!s || s[0] == '\0') return false;

    size_t pos = 0;
    int pairs = 0;
    while (pos < max_bytes && s[pos] != '\0' && pairs < 256) {
        size_t ext_start = pos;
        while (pos < max_bytes && s[pos] != '\0') {
            if (!IsValidExtCharA(static_cast<unsigned char>(s[pos]))) {
                return false;
            }
            ++pos;
        }
        if (pos == ext_start || pos >= max_bytes) return false;
        size_t ext_len = pos - ext_start;
        ++pos; // skip NUL after ext

        size_t desc_start = pos;
        while (pos < max_bytes && s[pos] != '\0') {
            if (static_cast<unsigned char>(s[pos]) < 0x20) return false;
            ++pos;
        }
        if (pos == desc_start || pos >= max_bytes) return false;
        size_t desc_len = pos - desc_start;
        ++pos; // skip NUL after desc

        auto append_wide = [&](const char* src, size_t len, std::wstring* copy_out) -> bool {
            int wlen = MultiByteToWideChar(CP_ACP, 0, src, static_cast<int>(len), nullptr, 0);
            if (wlen <= 0) return false;
            size_t base = out_wide.size();
            out_wide.resize(base + static_cast<size_t>(wlen) + 1u, L'\0');
            if (MultiByteToWideChar(CP_ACP, 0, src, static_cast<int>(len),
                                    out_wide.data() + base, wlen) != wlen) {
                return false;
            }
            out_wide[base + static_cast<size_t>(wlen)] = L'\0';
            if (copy_out) {
                copy_out->assign(out_wide.data() + base, static_cast<size_t>(wlen));
            }
            return true;
        };

        std::wstring ext_w;
        if (!append_wide(s + ext_start, ext_len, &ext_w)) return false;
        if (!append_wide(s + desc_start, desc_len, nullptr)) return false;

        if (!out_summary.empty()) out_summary += L", ";
        out_summary += ext_w;
        ++pairs;
    }

    if (pairs == 0 || pos >= max_bytes || s[pos] != '\0') {
        out_wide.clear();
        out_summary.clear();
        return false;
    }

    out_wide.push_back(L'\0'); // double-NUL terminator
    return true;
}

} // namespace detail

// WACUP x64 unconditionally parses In_Module::FileExtensions as UTF-16LE (double-NUL pairs).
// Returns true if `raw_ptr` is a valid extension list:
//  - If already UTF-16LE: out.converted == false, out.summary populated.
//  - If narrow ANSI (classic Winamp in2.h): out.converted == true, out.wide_buf holds UTF-16LE copy.
inline bool DetectAndConvertAnsiFileExtensions(const void* raw_ptr, NormalizedExtList& out) {
    out = NormalizedExtList{};
    if (!raw_ptr) return false;

    const auto* bytes = static_cast<const uint8_t*>(raw_ptr);
    if (bytes[0] == 0) return false;

    // Fast check: UTF-16LE ASCII starts with printable byte followed by 0x00.
    // Note: narrow 1-char ext ("A\0Desc\0") also has bytes[1]==0, so ParseUtf16DoubleNullExtList
    // strictly validates the full ext+desc structure and rejects misread narrow descriptions.
    if (bytes[0] >= 0x20 && bytes[0] < 0x7F && bytes[1] == 0x00) {
        if (detail::ParseUtf16DoubleNullExtList(bytes, 16384, out.summary)) {
            out.converted = false;
            return true;
        }
    }

    if (detail::ParseAnsiDoubleNullExtList(bytes, 32768, out.wide_buf, out.summary)) {
        out.converted = true;
        return true;
    }

    return false;
}

} // namespace x64loader
