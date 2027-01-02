#pragma once

#include "payload_bundle.h"
#include "../nde_sqlite/nde_abi.h"
#include "../x64_loader/pe_inspector.h"

#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <functional>
#include <set>
#include <string>
#include <vector>

namespace wacup_setup {

using LogCallback = std::function<void(const std::wstring&)>;
using ProgressCallback = std::function<void(int)>;

constexpr DWORD kWacupLockDenyMask =
    FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | DELETE;

// ---- Filesystem & String Helpers ----

inline bool FileExistsW(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return (a != INVALID_FILE_ATTRIBUTES) && ((a & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

inline bool DirExistsW(const std::wstring& path) {
    DWORD a = GetFileAttributesW(path.c_str());
    return (a != INVALID_FILE_ATTRIBUTES) && ((a & FILE_ATTRIBUTE_DIRECTORY) != 0);
}

inline std::wstring JoinPathW(const std::wstring& a, const std::wstring& b) {
    if (a.empty()) return b;
    if (b.empty()) return a;
    if (a.back() == L'\\' || a.back() == L'/') return a + b;
    return a + L"\\" + b;
}

inline void EnsureDirRecursiveW(const std::wstring& dir) {
    if (dir.empty() || DirExistsW(dir)) return;
    auto pos = dir.find_last_of(L"\\/");
    if (pos != std::wstring::npos && pos > 2) {
        EnsureDirRecursiveW(dir.substr(0, pos));
    }
    CreateDirectoryW(dir.c_str(), nullptr);
}

inline std::wstring GetDefaultVaultRoot() {
    wchar_t buf[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_COMMON_APPDATA, nullptr, 0, buf)) && buf[0]) {
        return JoinPathW(buf, L"WACUP_PluginGuard");
    }
    return L"C:\\ProgramData\\WACUP_PluginGuard";
}

inline bool IsProcessElevated() {
    HANDLE tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok)) return false;
    TOKEN_ELEVATION elev = {};
    DWORD sz = sizeof(elev);
    bool ok = GetTokenInformation(tok, TokenElevation, &elev, sizeof(elev), &sz) && elev.TokenIsElevated;
    CloseHandle(tok);
    return ok;
}

inline bool ReadWholeFileW(const std::wstring& path, std::vector<uint8_t>& out) {
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsz = {};
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < 0 || fsz.QuadPart > 256LL * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    out.resize(static_cast<size_t>(fsz.QuadPart));
    size_t off = 0;
    while (off < out.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - off, 8u * 1024u * 1024u));
        DWORD got = 0;
        if (!ReadFile(h, out.data() + off, chunk, &got, nullptr) || got == 0) {
            CloseHandle(h);
            out.clear();
            return false;
        }
        off += got;
    }
    CloseHandle(h);
    return true;
}

inline bool WriteWholeFileW(const std::wstring& path, const uint8_t* data, size_t size, DWORD* out_err = nullptr) {
    auto pos = path.find_last_of(L"\\/");
    if (pos != std::wstring::npos && pos > 2) {
        EnsureDirRecursiveW(path.substr(0, pos));
    }
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (out_err) *out_err = GetLastError();
        return false;
    }
    size_t off = 0;
    while (off < size) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(size - off, 8u * 1024u * 1024u));
        DWORD wr = 0;
        if (!WriteFile(h, data + off, chunk, &wr, nullptr) || wr == 0) {
            if (out_err) *out_err = GetLastError();
            CloseHandle(h);
            return false;
        }
        off += wr;
    }
    CloseHandle(h);
    return true;
}

inline void AppendGuardLog(const std::wstring& vault_root, const std::wstring& msg) {
    EnsureDirRecursiveW(vault_root);
    std::wstring lp = JoinPathW(vault_root, L"guard.log");
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t prefix[64];
    _snwprintf_s(prefix, _countof(prefix), _TRUNCATE, L"[%04u-%02u-%02u %02u:%02u:%02u] ",
                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    std::wstring line = std::wstring(prefix) + msg + L"\r\n";

    int u8len = WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()),
                                    nullptr, 0, nullptr, nullptr);
    if (u8len <= 0) return;
    std::string u8(static_cast<size_t>(u8len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, line.c_str(), static_cast<int>(line.size()),
                        &u8[0], u8len, nullptr, nullptr);

    HANDLE h = CreateFileW(lp.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(h, u8.data(), static_cast<DWORD>(u8.size()), &wr, nullptr);
        CloseHandle(h);
    }
}

// ---- SHA-256 via Windows CNG (bcrypt.dll) ----

inline bool ComputeSha256Bytes(const uint8_t* data, size_t size, uint8_t out_hash[32]) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;

    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        DWORD obj_len = 0, res_len = 0;
        if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len),
                              sizeof(obj_len), &res_len, 0) == 0 && obj_len > 0) {
            std::vector<uint8_t> obj(obj_len);
            if (BCryptCreateHash(alg, &hash, obj.data(), obj_len, nullptr, 0, 0) == 0) {
                if (BCryptHashData(hash, const_cast<PUCHAR>(data), static_cast<ULONG>(size), 0) == 0 &&
                    BCryptFinishHash(hash, out_hash, 32, 0) == 0) {
                    ok = true;
                }
                BCryptDestroyHash(hash);
            }
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return ok;
}

inline bool ComputeSha256File(const std::wstring& path, uint8_t out_hash[32]) {
    std::vector<uint8_t> buf;
    if (!ReadWholeFileW(path, buf)) return false;
    return ComputeSha256Bytes(buf.data(), buf.size(), out_hash);
}

inline std::wstring ComputeSha256FileHex(const std::wstring& path) {
    uint8_t h[32] = {};
    if (!ComputeSha256File(path, h)) return L"";
    return PayloadBundle::BytesToHexUpper(h, 32);
}

// ---- Locale-Safe NTFS Overwrite Lock (Universal SID S-1-1-0) ----

inline bool GetWorldSid(std::vector<uint8_t>& sid_buf) {
    DWORD sz = SECURITY_MAX_SID_SIZE;
    sid_buf.resize(sz);
    if (!CreateWellKnownSid(WinWorldSid, nullptr, sid_buf.data(), &sz)) {
        sid_buf.clear();
        return false;
    }
    sid_buf.resize(sz);
    return true;
}

inline bool TestFileLocked(const std::wstring& path) {
    if (!FileExistsW(path)) return false;
    std::vector<uint8_t> world_sid;
    if (!GetWorldSid(world_sid)) return false;

    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    DWORD rc = GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                     nullptr, nullptr, &dacl, nullptr, &sd);
    if (rc != ERROR_SUCCESS || !dacl) {
        if (sd) LocalFree(sd);
        return false;
    }

    bool locked = false;
    ACL_SIZE_INFORMATION info = {};
    if (GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
        for (DWORD i = 0; i < info.AceCount; ++i) {
            void* raw_ace = nullptr;
            if (!GetAce(dacl, i, &raw_ace) || !raw_ace) continue;
            auto* hdr = static_cast<PACE_HEADER>(raw_ace);
            if ((hdr->AceFlags & INHERITED_ACE) != 0) continue;
            if (hdr->AceType != ACCESS_DENIED_ACE_TYPE) continue;
            auto* deny = static_cast<ACCESS_DENIED_ACE*>(raw_ace);
            if (EqualSid(&deny->SidStart, world_sid.data()) &&
                ((deny->Mask & FILE_WRITE_DATA) == FILE_WRITE_DATA)) {
                locked = true;
                break;
            }
        }
    }
    LocalFree(sd);
    return locked;
}

inline bool LockFileNtfs(const std::wstring& path, DWORD* out_err = nullptr) {
    if (!FileExistsW(path)) return false;
    std::vector<uint8_t> world_sid;
    if (!GetWorldSid(world_sid)) return false;

    PACL old_dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    DWORD rc = GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                     nullptr, nullptr, &old_dacl, nullptr, &sd);
    if (rc != ERROR_SUCCESS) {
        if (out_err) *out_err = rc;
        return false;
    }

    EXPLICIT_ACCESSW ea = {};
    ea.grfAccessPermissions = kWacupLockDenyMask;
    ea.grfAccessMode = DENY_ACCESS;
    ea.grfInheritance = NO_INHERITANCE;
    ea.Trustee.TrusteeForm = TRUSTEE_IS_SID;
    ea.Trustee.TrusteeType = TRUSTEE_IS_WELL_KNOWN_GROUP;
    ea.Trustee.ptstrName = reinterpret_cast<LPWSTR>(world_sid.data());

    PACL new_dacl = nullptr;
    rc = SetEntriesInAclW(1, &ea, old_dacl, &new_dacl);
    if (rc == ERROR_SUCCESS && new_dacl) {
        std::wstring mutable_path = path;
        rc = SetNamedSecurityInfoW(&mutable_path[0], SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                   nullptr, nullptr, new_dacl, nullptr);
        LocalFree(new_dacl);
    }
    if (sd) LocalFree(sd);
    if (rc != ERROR_SUCCESS) {
        if (out_err) *out_err = rc;
        return false;
    }
    return true;
}

inline bool UnlockFileNtfs(const std::wstring& path, DWORD* out_err = nullptr) {
    if (!FileExistsW(path)) return true;
    std::vector<uint8_t> world_sid;
    if (!GetWorldSid(world_sid)) return false;

    PACL dacl = nullptr;
    PSECURITY_DESCRIPTOR sd = nullptr;
    DWORD rc = GetNamedSecurityInfoW(path.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                     nullptr, nullptr, &dacl, nullptr, &sd);
    if (rc != ERROR_SUCCESS) {
        if (out_err) *out_err = rc;
        return false;
    }

    bool modified = false;
    if (dacl) {
        ACL_SIZE_INFORMATION info = {};
        if (GetAclInformation(dacl, &info, sizeof(info), AclSizeInformation)) {
            for (int i = static_cast<int>(info.AceCount) - 1; i >= 0; --i) {
                void* raw_ace = nullptr;
                if (!GetAce(dacl, static_cast<DWORD>(i), &raw_ace) || !raw_ace) continue;
                auto* hdr = static_cast<PACE_HEADER>(raw_ace);
                if ((hdr->AceFlags & INHERITED_ACE) != 0) continue;
                if (hdr->AceType != ACCESS_DENIED_ACE_TYPE) continue;
                auto* deny = static_cast<ACCESS_DENIED_ACE*>(raw_ace);
                if (EqualSid(&deny->SidStart, world_sid.data())) {
                    if (DeleteAce(dacl, static_cast<DWORD>(i))) {
                        modified = true;
                    }
                }
            }
        }
        if (modified) {
            std::wstring mutable_path = path;
            rc = SetNamedSecurityInfoW(&mutable_path[0], SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                       nullptr, nullptr, dacl, nullptr);
        }
    }
    if (sd) LocalFree(sd);

    // Clear ReadOnly attribute if set
    DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_READONLY)) {
        SetFileAttributesW(path.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
    }

    if (rc != ERROR_SUCCESS) {
        if (out_err) *out_err = rc;
        return false;
    }
    return true;
}

// ---- VersionInfo & Identity Inspection ----

inline std::wstring QueryVersionStringW(const std::wstring& path, const wchar_t* key) {
    DWORD dummy = 0;
    DWORD sz = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (sz == 0) return L"";
    std::vector<uint8_t> buf(sz);
    if (!GetFileVersionInfoW(path.c_str(), 0, sz, buf.data())) return L"";

    struct LangCodePage { WORD lang; WORD cp; };
    LangCodePage* trans = nullptr;
    UINT trans_len = 0;
    WORD lang = 0x0409, cp = 0x04B0;
    if (VerQueryValueW(buf.data(), L"\\VarFileInfo\\Translation",
                       reinterpret_cast<void**>(&trans), &trans_len) &&
        trans && trans_len >= sizeof(LangCodePage)) {
        lang = trans[0].lang;
        cp = trans[0].cp;
    }

    wchar_t sub[128];
    _snwprintf_s(sub, _countof(sub), _TRUNCATE, L"\\StringFileInfo\\%04x%04x\\%ls", lang, cp, key);
    wchar_t* val = nullptr;
    UINT val_len = 0;
    if (VerQueryValueW(buf.data(), sub, reinterpret_cast<void**>(&val), &val_len) && val && val_len > 0) {
        return std::wstring(val);
    }
    // Fallback to English/Unicode codepage
    _snwprintf_s(sub, _countof(sub), _TRUNCATE, L"\\StringFileInfo\\040904b0\\%ls", key);
    if (VerQueryValueW(buf.data(), sub, reinterpret_cast<void**>(&val), &val_len) && val && val_len > 0) {
        return std::wstring(val);
    }
    return L"";
}

inline std::wstring GetFileVersionNumberW(const std::wstring& path) {
    DWORD dummy = 0;
    DWORD sz = GetFileVersionInfoSizeW(path.c_str(), &dummy);
    if (sz == 0) return L"";
    std::vector<uint8_t> buf(sz);
    if (!GetFileVersionInfoW(path.c_str(), 0, sz, buf.data())) return L"";
    VS_FIXEDFILEINFO* ffi = nullptr;
    UINT len = 0;
    if (VerQueryValueW(buf.data(), L"\\", reinterpret_cast<void**>(&ffi), &len) &&
        ffi && len >= sizeof(VS_FIXEDFILEINFO)) {
        wchar_t out[64];
        _snwprintf_s(out, _countof(out), _TRUNCATE, L"%u.%u.%u.%u",
                     HIWORD(ffi->dwFileVersionMS), LOWORD(ffi->dwFileVersionMS),
                     HIWORD(ffi->dwFileVersionLS), LOWORD(ffi->dwFileVersionLS));
        return out;
    }
    return QueryVersionStringW(path, L"FileVersion");
}

inline bool IsOurSqliteNde(const std::wstring& path) {
    if (!FileExistsW(path)) return false;
    std::wstring desc = QueryVersionStringW(path, L"FileDescription");
    std::wstring low = x64loader::ToLowerAsciiW(desc);
    return low.find(L"sqlite") != std::wstring::npos;
}

inline bool IsOurX64Loader(const std::wstring& path) {
    if (!FileExistsW(path)) return false;
    std::wstring co = QueryVersionStringW(path, L"CompanyName");
    if (_wcsicmp(co.c_str(), L"WACUP") == 0) return false;
    return true;
}

// ---- PE Export Ordinal Check (for NDE ABI safety) ----

struct PeExportInfo {
    bool valid = false;
    bool is64 = false;
    uint32_t num_functions = 0;
    uint32_t num_names = 0;
    uint32_t ordinal_base = 0;
    uint32_t item_record_stride = 0; // Decoded itemRecordW stride from Ord 182 (allocItemRecords), or 0 if unknown
    std::set<uint32_t> active_ordinals;
};

inline uint32_t DecodeItemRecordStrideOrd182(const uint8_t* code, size_t max_len, bool is64) {
    if (!code || max_len < 3) return 0;
    auto valid_stride = [](uint32_t v) -> bool {
        return v >= 64u && v <= 4096u && (v % 8u == 0u);
    };
    size_t limit = std::min<size_t>(max_len, 48u);
    for (size_t i = 0; i < limit; ++i) {
        if (is64) {
            if (i + 7 <= limit && code[i] == 0x48 && code[i + 1] == 0x69 &&
                (code[i + 2] == 0xC9 || code[i + 2] == 0xC1)) {
                uint32_t v = PayloadBundle::ReadLE32(code + i + 3);
                if (valid_stride(v)) return v;
            }
            if (i + 4 <= limit && code[i] == 0x48 && code[i + 1] == 0x6B &&
                (code[i + 2] == 0xC9 || code[i + 2] == 0xC1)) {
                uint32_t v = code[i + 3];
                if (v < 128u && valid_stride(v)) return v;
            }
            if (i + 4 <= limit && code[i] == 0x48 && code[i + 1] == 0xC1 &&
                (code[i + 2] == 0xE1 || code[i + 2] == 0xE0)) {
                uint8_t sh = code[i + 3];
                if (sh >= 5u && sh <= 12u) {
                    uint32_t v = 1u << sh;
                    if (valid_stride(v)) return v;
                }
            }
        } else {
            if (i + 3 <= limit && code[i] == 0xC1 && code[i + 1] == 0xE0) {
                uint8_t sh = code[i + 2];
                if (sh >= 5u && sh <= 12u) {
                    uint32_t v = 1u << sh;
                    if (valid_stride(v)) return v;
                }
            }
            if (i + 6 <= limit && code[i] == 0x69 && code[i + 1] == 0xC0) {
                uint32_t v = PayloadBundle::ReadLE32(code + i + 2);
                if (valid_stride(v)) return v;
            }
            if (i + 8 <= limit && code[i] == 0x69 && code[i + 1] == 0x44 &&
                code[i + 2] == 0x24 && code[i + 3] == 0x04) {
                uint32_t v = PayloadBundle::ReadLE32(code + i + 4);
                if (valid_stride(v)) return v;
            }
            if (i + 3 <= limit && code[i] == 0x6B && code[i + 1] == 0xC0) {
                uint32_t v = code[i + 2];
                if (v < 128u && valid_stride(v)) return v;
            }
            if (i + 5 <= limit && code[i] == 0x6B && code[i + 1] == 0x44 &&
                code[i + 2] == 0x24 && code[i + 3] == 0x04) {
                uint32_t v = code[i + 4];
                if (v < 128u && valid_stride(v)) return v;
            }
        }
        // Stop at tail call/ret/int3 once past the multiplication instruction
        if (code[i] == 0xC3 || code[i] == 0xCC) break;
        if (i + 2 <= limit && code[i] == 0xFF && (code[i + 1] == 0x15 || code[i + 1] == 0x25)) break;
    }
    return 0;
}

inline PeExportInfo InspectPeExportsBytes(const uint8_t* bytes, size_t size) {
    PeExportInfo res;
    if (!bytes || size < 0x40) return res;
    if (bytes[0] != 'M' || bytes[1] != 'Z') return res;
    uint32_t pe_off = PayloadBundle::ReadLE32(bytes + 0x3C);
    if (static_cast<size_t>(pe_off) > size - 24u) return res;
    if (PayloadBundle::ReadLE32(bytes + pe_off) != 0x00004550u) return res;

    uint16_t num_sec = static_cast<uint16_t>(bytes[pe_off + 6] | (bytes[pe_off + 7] << 8));
    uint16_t opt_sz = static_cast<uint16_t>(bytes[pe_off + 20] | (bytes[pe_off + 21] << 8));
    size_t opt_off = static_cast<size_t>(pe_off) + 24u;
    if (opt_sz < 2u || static_cast<size_t>(opt_sz) > size - opt_off) return res;
    uint16_t magic = static_cast<uint16_t>(bytes[opt_off] | (bytes[opt_off + 1] << 8));
    if (magic != 0x10Bu && magic != 0x20Bu) return res;
    bool is64 = (magic == 0x20Bu);
    if (opt_sz < (is64 ? 120u : 104u)) return res;
    size_t dd_off = opt_off + (is64 ? 112u : 96u);

    uint32_t exp_rva = PayloadBundle::ReadLE32(bytes + dd_off);
    uint32_t exp_sz = PayloadBundle::ReadLE32(bytes + dd_off + 4);
    res.valid = true;
    res.is64 = is64;
    if (exp_rva == 0 || exp_sz == 0) return res;

    size_t sec_off = opt_off + opt_sz;
    if (static_cast<size_t>(num_sec) > (size - sec_off) / 40u) {
        res.valid = false;
        return res;
    }

    auto rva_to_off = [&](uint32_t rva) -> int64_t {
        for (uint16_t i = 0; i < num_sec; ++i) {
            const uint8_t* s = bytes + sec_off + static_cast<size_t>(i) * 40u;
            uint32_t vaddr = PayloadBundle::ReadLE32(s + 12);
            uint32_t rsz = PayloadBundle::ReadLE32(s + 16);
            uint32_t rptr = PayloadBundle::ReadLE32(s + 20);
            if (rva >= vaddr && (rva - vaddr) < rsz &&
                static_cast<size_t>(rptr) <= size &&
                static_cast<size_t>(rva - vaddr) <= size - static_cast<size_t>(rptr)) {
                return static_cast<int64_t>(static_cast<size_t>(rptr) + static_cast<size_t>(rva - vaddr));
            }
        }
        return -1;
    };

    int64_t eoff = rva_to_off(exp_rva);
    if (eoff < 0 || static_cast<size_t>(eoff) > size || size - static_cast<size_t>(eoff) < 40u) {
        res.valid = false;
        return res;
    }
    const uint8_t* ed = bytes + eoff;
    res.ordinal_base = PayloadBundle::ReadLE32(ed + 16);
    res.num_functions = PayloadBundle::ReadLE32(ed + 20);
    res.num_names = PayloadBundle::ReadLE32(ed + 24);
    uint32_t funcs_rva = PayloadBundle::ReadLE32(ed + 28);
    int64_t foff = rva_to_off(funcs_rva);
    if (foff >= 0 && static_cast<size_t>(foff) <= size) {
        size_t max_funcs = (size - static_cast<size_t>(foff)) / 4u;
        size_t nfuncs = std::min<size_t>(res.num_functions, max_funcs);
        for (size_t i = 0; i < nfuncs; ++i) {
            size_t pos = static_cast<size_t>(foff) + i * 4u;
            uint32_t fn_rva = PayloadBundle::ReadLE32(bytes + pos);
            if (fn_rva != 0) {
                uint32_t ord = res.ordinal_base + static_cast<uint32_t>(i);
                res.active_ordinals.insert(ord);
                if (ord == 182u) {
                    int64_t code_off = rva_to_off(fn_rva);
                    if (code_off >= 0 && static_cast<size_t>(code_off) < size) {
                        res.item_record_stride = DecodeItemRecordStrideOrd182(
                            bytes + static_cast<size_t>(code_off),
                            size - static_cast<size_t>(code_off),
                            is64);
                    }
                }
            }
        }
    }
    return res;
}

inline bool CheckNdeAbiCompatible(const std::wstring& stock_nde_path,
                                  const std::vector<uint8_t>& our_nde_bytes,
                                  std::wstring& out_detail) {
    std::vector<uint8_t> stock_bytes;
    if (!ReadWholeFileW(stock_nde_path, stock_bytes)) {
        out_detail = L"unable to read stock nde.dll";
        return false;
    }
    PeExportInfo sexp = InspectPeExportsBytes(stock_bytes.data(), stock_bytes.size());
    PeExportInfo oexp = InspectPeExportsBytes(our_nde_bytes.data(), our_nde_bytes.size());
    if (!sexp.valid || !oexp.valid) {
        out_detail = L"failed to parse PE export table";
        return false;
    }
    if (sexp.is64 != oexp.is64) {
        out_detail = L"INCOMPATIBLE NDE ABI (architecture mismatch between stock and bridge nde.dll)";
        return false;
    }

    std::wstring missing;
    for (uint32_t ord : sexp.active_ordinals) {
        if (oexp.active_ordinals.count(ord) == 0) {
            if (!missing.empty()) missing += L", ";
            missing += L"@" + std::to_wstring(ord);
        }
    }

    const uint32_t bridge_stride = static_cast<uint32_t>(
        oexp.is64 ? nde_sqlite::kItemRecordWSizeX64 : nde_sqlite::kItemRecordWSizeX86);

    wchar_t buf[256];
    if (!missing.empty() || sexp.num_names > oexp.num_names) {
        _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                     L"INCOMPATIBLE NDE ABI (stock=%zu active/%un vs bridge=%zu active/%un; missing: %ls)",
                     sexp.active_ordinals.size(), sexp.num_names,
                     oexp.active_ordinals.size(), oexp.num_names,
                     missing.empty() ? L"none" : missing.c_str());
        out_detail = buf;
        return false;
    }
    if (sexp.item_record_stride != 0 && sexp.item_record_stride != bridge_stride) {
        _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                     L"INCOMPATIBLE NDE ABI (itemRecordW stride mismatch: stock=0x%X vs bridge=0x%X)",
                     sexp.item_record_stride, bridge_stride);
        out_detail = buf;
        return false;
    }
    if (sexp.item_record_stride != 0) {
        _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                     L"ABI OK (stock=%zu active/%un, bridge=%zu active/%un, rec=0x%X)",
                     sexp.active_ordinals.size(), sexp.num_names,
                     oexp.active_ordinals.size(), oexp.num_names,
                     sexp.item_record_stride);
    } else {
        _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                     L"ABI OK (stock=%zu active/%un, bridge=%zu active/%un)",
                     sexp.active_ordinals.size(), sexp.num_names,
                     oexp.active_ordinals.size(), oexp.num_names);
    }
    out_detail = buf;
    return true;
}

// ---- x64 Winamp.dll Dynamic ABI Verification (uses x64_loader/pe_inspector.h directly!) ----

inline bool CheckX64LoaderAbi(const std::wstring& wacup_x64_dir, std::wstring& out_detail) {
    std::wstring wdll = JoinPathW(wacup_x64_dir, L"Winamp.dll");
    if (!FileExistsW(wdll)) {
        out_detail = L"Winamp.dll not found";
        return false;
    }
    HMODULE hm = LoadLibraryExW(wdll.c_str(), nullptr, LOAD_LIBRARY_AS_IMAGE_RESOURCE);
    if (!hm) {
        out_detail = L"LoadLibraryExW(Winamp.dll) failed";
        return false;
    }
    x64loader::WinampLoaderFns fns;
    bool ok = x64loader::ResolveWinampLoaders(hm, fns) &&
              fns.load_in && fns.load_gen && fns.load_out && fns.load_ml && fns.get_in_modules &&
              fns.match_count_in == 1 && fns.match_count_gen == 1 &&
              fns.match_count_out == 1 && fns.match_count_ml == 1;
    FreeLibrary(hm);

    wchar_t buf[256];
    _snwprintf_s(buf, _countof(buf), _TRUNCATE,
                 L"IN=0x%X(%d) GEN=0x%X(%d) OUT=0x%X(%d) ML=0x%X(%d) VEC=0x%X",
                 fns.rva_in, fns.match_count_in,
                 fns.rva_gen, fns.match_count_gen,
                 fns.rva_out, fns.match_count_out,
                 fns.rva_ml, fns.match_count_ml,
                 fns.rva_in_vec);
    out_detail = buf;
    return ok;
}

// ---- Process Detection & Graceful Close ----

inline std::vector<DWORD> FindRunningWacupPids() {
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    PROCESSENTRY32W pe = {};
    pe.dwSize = sizeof(pe);
    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, L"wacup.exe") == 0 ||
                _wcsicmp(pe.szExeFile, L"winamp.exe") == 0) {
                pids.push_back(pe.th32ProcessID);
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return pids;
}

inline bool CloseRunningWacupGracefully(DWORD timeout_ms = 4000) {
    auto pids = FindRunningWacupPids();
    if (pids.empty()) return true;

    struct CloseCtx { const std::vector<DWORD>* pids; };
    CloseCtx ctx{&pids};
    EnumWindows([](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<CloseCtx*>(lp);
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        for (DWORD p : *c->pids) {
            if (p == pid && IsWindowVisible(hwnd)) {
                PostMessageW(hwnd, WM_CLOSE, 0, 0);
            }
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(&ctx));

    DWORD start = GetTickCount();
    while (GetTickCount() - start < timeout_ms) {
        if (FindRunningWacupPids().empty()) return true;
        Sleep(150);
    }
    return FindRunningWacupPids().empty();
}

// ---- Auto-Detect WACUP Installations ----

inline std::wstring DetectWacupDir(TargetArch arch) {
    const wchar_t* def_path = (arch == TargetArch::X64)
                                  ? L"C:\\Program Files\\WACUP"
                                  : L"C:\\Program Files (x86)\\WACUP";
    if (DirExistsW(JoinPathW(def_path, L"Plugins"))) return def_path;

    // Registry fallback (HKLM / HKCU Uninstall key)
    const REGSAM view = (arch == TargetArch::X64) ? KEY_WOW64_64KEY : KEY_WOW64_32KEY;
    HKEY roots[2] = {HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER};
    for (HKEY root : roots) {
        HKEY hk = nullptr;
        if (RegOpenKeyExW(root, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\WACUP",
                          0, KEY_READ | view, &hk) == ERROR_SUCCESS) {
            wchar_t val[MAX_PATH * 2] = {};
            DWORD type = 0, cb = sizeof(val) - sizeof(wchar_t);
            if (RegQueryValueExW(hk, L"InstallLocation", nullptr, &type,
                                 reinterpret_cast<LPBYTE>(val), &cb) == ERROR_SUCCESS &&
                (type == REG_SZ || type == REG_EXPAND_SZ) && cb >= sizeof(wchar_t)) {
                val[cb / sizeof(wchar_t)] = L'\0';
                RegCloseKey(hk);
                if (val[0]) {
                    std::wstring p(val);
                    while (!p.empty() && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
                    if (DirExistsW(JoinPathW(p, L"Plugins"))) return p;
                }
            } else {
                RegCloseKey(hk);
            }
        }
    }
    return def_path;
}

// ---- Install / Uninstall / Restore / Lock / SafeUpdate Options & Engine ----

struct SetupOptions {
    bool target_x86 = true;
    bool target_x64 = true;
    std::wstring dir_x86;
    std::wstring dir_x64;
    std::wstring vault_root;

    bool comp_cue = true;
    bool comp_nde = true;
    bool comp_loader = true;
    bool comp_midi = true;
    bool comp_tak = true;
    bool comp_wma = true;
    bool comp_wacupfix = true;

    bool lock_after = true;
    bool disable_legacy_x86 = true;
    bool force_abi = false;
};

struct ArchStatusSummary {
    bool found = false;
    std::wstring version;
    bool abi_ok = true;
    std::wstring abi_detail;
    int installed_count = 0;
    int locked_count = 0;
    int outdated_count = 0;
    int stock_overwritten_count = 0;
    bool has_legacy_conflict = false;
};

inline bool IsComponentSelected(const SetupOptions& opt, ComponentId cid) {
    switch (cid) {
        case ComponentId::CueSheet:  return opt.comp_cue;
        case ComponentId::SqliteNde: return opt.comp_nde;
        case ComponentId::X64Loader: return opt.comp_loader;
        case ComponentId::MidiSynth: return opt.comp_midi;
        case ComponentId::TakDeco:   return opt.comp_tak;
        case ComponentId::WmaMf:     return opt.comp_wma;
        case ComponentId::TakHelper: return opt.comp_cue || opt.comp_tak;
        case ComponentId::WacupFix:  return opt.comp_wacupfix;
    }
    return false;
}

inline ArchStatusSummary InspectArchStatus(const PayloadBundle& bundle, TargetArch arch,
                                           const std::wstring& dir) {
    ArchStatusSummary s;
    if (dir.empty() || !DirExistsW(JoinPathW(dir, L"Plugins"))) return s;
    s.found = true;
    s.version = GetFileVersionNumberW(JoinPathW(dir, L"Winamp.dll"));
    if (arch == TargetArch::X64) {
        s.abi_ok = CheckX64LoaderAbi(dir, s.abi_detail);
    }

    for (const auto& e : bundle.entries) {
        if (e.arch != arch) continue;
        std::wstring dst = JoinPathW(dir, e.rel_dst);
        if (!FileExistsW(dst)) continue;
        if (TestFileLocked(dst)) ++s.locked_count;

        if (e.comp == ComponentId::SqliteNde && !IsOurSqliteNde(dst)) {
            ++s.stock_overwritten_count;
            continue;
        }
        if (e.comp == ComponentId::X64Loader && !IsOurX64Loader(dst)) {
            ++s.stock_overwritten_count;
            continue;
        }
        ++s.installed_count;
        std::wstring h = ComputeSha256FileHex(dst);
        if (!h.empty() && _wcsicmp(h.c_str(), e.sha256_hex.c_str()) != 0) {
            ++s.outdated_count;
        }
    }

    if (arch == TargetArch::X86) {
        std::wstring pdir = JoinPathW(dir, L"Plugins");
        if ((FileExistsW(JoinPathW(pdir, L"in_midisynth.dll")) && FileExistsW(JoinPathW(pdir, L"in_midi.dll"))) ||
            (FileExistsW(JoinPathW(pdir, L"in_takdeco.dll")) && FileExistsW(JoinPathW(pdir, L"in_tak.dll")))) {
            s.has_legacy_conflict = true;
        }
    }
    return s;
}

inline bool InstallSingleEntry(const PayloadBundle& bundle, const PayloadEntry& e,
                               const std::wstring& wacup_dir, const std::wstring& vault_root,
                               bool lock_after, bool force_abi, const LogCallback& log) {
    const wchar_t* tag = (e.arch == TargetArch::X64) ? L"x64" : L"x86";
    std::wstring dst = JoinPathW(wacup_dir, e.rel_dst);

    std::vector<uint8_t> bytes;
    if (!bundle.Extract(e, bytes)) {
        log(std::wstring(L"[") + tag + L"] ERROR: Failed to decompress embedded " + e.name);
        return false;
    }

    uint8_t calc_hash[32] = {};
    if (!ComputeSha256Bytes(bytes.data(), bytes.size(), calc_hash) ||
        std::memcmp(calc_hash, e.sha256, 32) != 0) {
        log(std::wstring(L"[") + tag + L"] ERROR: Embedded SHA-256 verification failed for " + e.name);
        return false;
    }

    // Safety checks before replacing critical core slots
    if (e.comp == ComponentId::SqliteNde) {
        std::wstring orig_bak = JoinPathW(wacup_dir, L"nde.orig.dll");
        if (FileExistsW(dst) && !IsOurSqliteNde(dst)) {
            std::wstring detail;
            if (!CheckNdeAbiCompatible(dst, bytes, detail) && !force_abi) {
                log(std::wstring(L"[") + tag + L"] WARNING: " + detail + L" — skipping nde.dll.");
                return false;
            }
            if (TestFileLocked(orig_bak)) UnlockFileNtfs(orig_bak);
            if (CopyFileW(dst.c_str(), orig_bak.c_str(), FALSE)) {
                log(std::wstring(L"[") + tag + L"] Backed up stock nde.dll -> nde.orig.dll (" + detail + L")");
            }
        } else if (FileExistsW(orig_bak) && !IsOurSqliteNde(orig_bak)) {
            std::wstring detail;
            if (!CheckNdeAbiCompatible(orig_bak, bytes, detail) && !force_abi) {
                log(std::wstring(L"[") + tag + L"] WARNING: " + detail + L" (vs nde.orig.dll) — skipping nde.dll.");
                return false;
            }
        }
    }
    if (e.comp == ComponentId::X64Loader) {
        std::wstring detail;
        if (!CheckX64LoaderAbi(wacup_dir, detail) && !force_abi) {
            log(L"[x64] WARNING: Winamp.dll ABI check failed (" + detail + L") — skipping gen_bigclock2.dll.");
            return false;
        }
        log(L"[x64] Winamp.dll ABI verified: " + detail);
    }

    bool was_locked = TestFileLocked(dst);
    if (was_locked) {
        if (!UnlockFileNtfs(dst)) {
            log(std::wstring(L"[") + tag + L"] ERROR: Unable to unlock " + e.rel_dst);
            return false;
        }
    }

    std::wstring tmp_dst = dst + L".tmp";
    if (TestFileLocked(tmp_dst)) UnlockFileNtfs(tmp_dst);
    DeleteFileW(tmp_dst.c_str());

    DWORD werr = 0;
    if (!WriteWholeFileW(tmp_dst, bytes.data(), bytes.size(), &werr)) {
        DeleteFileW(tmp_dst.c_str());
        if (was_locked) LockFileNtfs(dst);
        wchar_t eb[128];
        _snwprintf_s(eb, _countof(eb), _TRUNCATE, L" (Win32 error %lu — is WACUP running?)", werr);
        log(std::wstring(L"[") + tag + L"] ERROR: Failed to write " + e.rel_dst + eb);
        return false;
    }

    // Verify staged temp file SHA-256 before atomically replacing destination
    uint8_t dst_hash[32] = {};
    if (!ComputeSha256File(tmp_dst, dst_hash) || std::memcmp(dst_hash, e.sha256, 32) != 0) {
        DeleteFileW(tmp_dst.c_str());
        if (was_locked) LockFileNtfs(dst);
        log(std::wstring(L"[") + tag + L"] ERROR: Post-write SHA-256 mismatch for " + e.rel_dst);
        return false;
    }

    if (!MoveFileExW(tmp_dst.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        DWORD merr = GetLastError();
        DeleteFileW(tmp_dst.c_str());
        if (was_locked) LockFileNtfs(dst);
        wchar_t eb[128];
        _snwprintf_s(eb, _countof(eb), _TRUNCATE, L" (Win32 error %lu — is WACUP running?)", merr);
        log(std::wstring(L"[") + tag + L"] ERROR: Failed to replace " + e.rel_dst + eb);
        return false;
    }

    // Save Golden Vault copy (compatible with protect_wacup.ps1)
    if (!vault_root.empty()) {
        std::wstring vdir = JoinPathW(vault_root, tag);
        EnsureDirRecursiveW(vdir);
        WriteWholeFileW(JoinPathW(vdir, e.name), bytes.data(), bytes.size());
    }

    bool locked_now = false;
    if (lock_after || was_locked) {
        locked_now = LockFileNtfs(dst);
    }

    log(std::wstring(L"[") + tag + L"] Installed " + e.rel_dst +
        L" (SHA256=" + e.sha256_hex.substr(0, 12) + L"..." +
        (locked_now ? L", LOCKED)" : L")"));
    return true;
}

inline void DisableLegacyX86Plugins(const std::wstring& wacup_x86_dir, bool handle_midi,
                                    bool handle_tak, const LogCallback& log) {
    std::wstring pdir = JoinPathW(wacup_x86_dir, L"Plugins");
    struct Pair { bool enabled; const wchar_t* ours; const wchar_t* legacy; };
    Pair pairs[2] = {
        {handle_midi, L"in_midisynth.dll", L"in_midi.dll"},
        {handle_tak,  L"in_takdeco.dll",   L"in_tak.dll"},
    };
    for (const auto& p : pairs) {
        if (!p.enabled) continue;
        std::wstring ours_path = JoinPathW(pdir, p.ours);
        std::wstring leg_path = JoinPathW(pdir, p.legacy);
        std::wstring off_path = leg_path + L".off";
        if (FileExistsW(ours_path) && FileExistsW(leg_path)) {
            if (!FileExistsW(off_path)) {
                if (MoveFileExW(leg_path.c_str(), off_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                    log(std::wstring(L"[x86] Disabled legacy ") + p.legacy + L" -> " + p.legacy + L".off");
                }
            } else {
                if (DeleteFileW(leg_path.c_str())) {
                    log(std::wstring(L"[x86] Removed recreated legacy ") + p.legacy + L" (backup kept in .off)");
                }
            }
        }
    }
}

inline bool RunInstall(const PayloadBundle& bundle, const SetupOptions& opt,
                       const LogCallback& log, const ProgressCallback& progress) {
    struct Target { TargetArch arch; std::wstring dir; };
    std::vector<Target> targets;
    if (opt.target_x86 && DirExistsW(JoinPathW(opt.dir_x86, L"Plugins"))) {
        targets.push_back({TargetArch::X86, opt.dir_x86});
    }
    if (opt.target_x64 && DirExistsW(JoinPathW(opt.dir_x64, L"Plugins"))) {
        targets.push_back({TargetArch::X64, opt.dir_x64});
    }
    if (targets.empty()) {
        log(L"ERROR: No valid WACUP installation folder selected.");
        return false;
    }

    int total_work = 0;
    for (const auto& t : targets) {
        for (const auto& e : bundle.entries) {
            if (e.arch == t.arch && IsComponentSelected(opt, e.comp)) ++total_work;
        }
    }
    if (total_work == 0) {
        log(L"Nothing selected to install.");
        return false;
    }

    int done = 0;
    int failed = 0;
    for (const auto& t : targets) {
        const wchar_t* tag = (t.arch == TargetArch::X64) ? L"x64" : L"x86";
        log(std::wstring(L"=== Installing for WACUP [") + tag + L"] (" + t.dir + L") ===");
        for (const auto& e : bundle.entries) {
            if (e.arch != t.arch || !IsComponentSelected(opt, e.comp)) continue;
            if (!InstallSingleEntry(bundle, e, t.dir, opt.vault_root, opt.lock_after, opt.force_abi, log)) {
                ++failed;
            }
            ++done;
            if (progress) progress((done * 100) / total_work);
        }
        if (t.arch == TargetArch::X86 && opt.disable_legacy_x86) {
            DisableLegacyX86Plugins(t.dir, opt.comp_midi, opt.comp_tak, log);
        }
    }

    if (!opt.vault_root.empty()) {
        AppendGuardLog(opt.vault_root, L"WACUP_Plugins_Setup: Install finished (installed=" +
                       std::to_wstring(done - failed) + L", failed=" + std::to_wstring(failed) + L")");
    }
    log(L"=== Done: " + std::to_wstring(done - failed) + L" succeeded, " +
        std::to_wstring(failed) + L" failed ===");
    return failed == 0;
}

inline bool RunUninstall(const PayloadBundle& bundle, const SetupOptions& opt,
                         const LogCallback& log, const ProgressCallback& progress) {
    struct Target { TargetArch arch; std::wstring dir; };
    std::vector<Target> targets;
    if (opt.target_x86 && DirExistsW(JoinPathW(opt.dir_x86, L"Plugins"))) {
        targets.push_back({TargetArch::X86, opt.dir_x86});
    }
    if (opt.target_x64 && DirExistsW(JoinPathW(opt.dir_x64, L"Plugins"))) {
        targets.push_back({TargetArch::X64, opt.dir_x64});
    }
    if (targets.empty()) {
        log(L"ERROR: No valid WACUP installation folder selected.");
        return false;
    }

    int failed = 0;
    int step = 0;
    const int total = static_cast<int>(targets.size()) * 7;
    for (const auto& t : targets) {
        const wchar_t* tag = (t.arch == TargetArch::X64) ? L"x64" : L"x86";
        log(std::wstring(L"=== Uninstalling selected components from [") + tag + L"] (" + t.dir + L") ===");
        std::wstring pdir = JoinPathW(t.dir, L"Plugins");

        auto remove_one = [&](const std::wstring& rel) {
            std::wstring dst = JoinPathW(t.dir, rel);
            if (!FileExistsW(dst)) return;
            UnlockFileNtfs(dst);
            if (DeleteFileW(dst.c_str())) {
                log(std::wstring(L"[") + tag + L"] Removed " + rel);
            } else {
                log(std::wstring(L"[") + tag + L"] ERROR: Failed to remove " + rel);
                ++failed;
            }
        };

        if (opt.comp_cue) remove_one(L"Plugins\\in_cuesheet.dll");
        if (progress) progress((++step * 100) / total);

        if (opt.comp_midi) {
            remove_one(L"Plugins\\in_midisynth.dll");
            if (t.arch == TargetArch::X86) {
                std::wstring off = JoinPathW(pdir, L"in_midi.dll.off");
                std::wstring leg = JoinPathW(pdir, L"in_midi.dll");
                if (FileExistsW(off) && !FileExistsW(leg)) {
                    if (MoveFileW(off.c_str(), leg.c_str())) {
                        log(L"[x86] Restored legacy Plugins\\in_midi.dll");
                    }
                }
            }
        }
        if (progress) progress((++step * 100) / total);

        if (opt.comp_tak) {
            remove_one(L"Plugins\\in_takdeco.dll");
            if (t.arch == TargetArch::X86) {
                std::wstring off = JoinPathW(pdir, L"in_tak.dll.off");
                std::wstring leg = JoinPathW(pdir, L"in_tak.dll");
                if (FileExistsW(off) && !FileExistsW(leg)) {
                    if (MoveFileW(off.c_str(), leg.c_str())) {
                        log(L"[x86] Restored legacy Plugins\\in_tak.dll");
                    }
                }
            }
        }
        if (progress) progress((++step * 100) / total);

        // Only remove shared tak_deco_lib.dll if neither CUE nor TAK plugin remains
        if ((opt.comp_cue || opt.comp_tak) &&
            !FileExistsW(JoinPathW(pdir, L"in_cuesheet.dll")) &&
            !FileExistsW(JoinPathW(pdir, L"in_takdeco.dll"))) {
            remove_one(L"Plugins\\tak_deco_lib.dll");
        }

        if (opt.comp_wma) remove_one(L"Plugins\\in_mfwma.dll");
        if (progress) progress((++step * 100) / total);

        if (opt.comp_wacupfix) remove_one(L"Plugins\\gen_wacupfix.dll");
        if (progress) progress((++step * 100) / total);

        if (opt.comp_loader && t.arch == TargetArch::X64) {
            std::wstring loader = JoinPathW(pdir, L"gen_bigclock2.dll");
            if (FileExistsW(loader) && IsOurX64Loader(loader)) {
                remove_one(L"Plugins\\gen_bigclock2.dll");
            }
        }
        if (progress) progress((++step * 100) / total);

        if (opt.comp_nde) {
            std::wstring nde = JoinPathW(t.dir, L"nde.dll");
            std::wstring orig = JoinPathW(t.dir, L"nde.orig.dll");
            if (FileExistsW(orig)) {
                UnlockFileNtfs(nde);
                if (CopyFileW(orig.c_str(), nde.c_str(), FALSE)) {
                    log(std::wstring(L"[") + tag + L"] Restored stock nde.dll from nde.orig.dll");
                } else {
                    log(std::wstring(L"[") + tag + L"] ERROR: Failed to restore nde.orig.dll -> nde.dll");
                    ++failed;
                }
            } else {
                log(std::wstring(L"[") + tag + L"] Note: nde.orig.dll not found; left nde.dll untouched.");
            }
        }
        if (progress) progress((++step * 100) / total);
    }

    (void)bundle;
    log(failed == 0 ? L"=== Uninstall completed ===" : L"=== Uninstall completed with errors ===");
    return failed == 0;
}

inline bool RunLockOrUnlockAll(const PayloadBundle& bundle, const SetupOptions& opt, bool lock,
                               const LogCallback& log, const ProgressCallback& progress) {
    struct Target { TargetArch arch; std::wstring dir; };
    std::vector<Target> targets;
    if (opt.target_x86 && DirExistsW(JoinPathW(opt.dir_x86, L"Plugins"))) {
        targets.push_back({TargetArch::X86, opt.dir_x86});
    }
    if (opt.target_x64 && DirExistsW(JoinPathW(opt.dir_x64, L"Plugins"))) {
        targets.push_back({TargetArch::X64, opt.dir_x64});
    }

    int count = 0;
    int failed = 0;
    int total = 0;
    for (const auto& t : targets) {
        for (const auto& e : bundle.entries) {
            if (e.arch == t.arch) ++total;
        }
    }
    int cur = 0;

    for (const auto& t : targets) {
        const wchar_t* tag = (t.arch == TargetArch::X64) ? L"x64" : L"x86";
        for (const auto& e : bundle.entries) {
            if (e.arch != t.arch) continue;
            ++cur;
            if (progress && total > 0) progress((cur * 100) / total);
            std::wstring dst = JoinPathW(t.dir, e.rel_dst);
            if (!FileExistsW(dst)) continue;
            if (lock) {
                if (e.comp == ComponentId::SqliteNde && !IsOurSqliteNde(dst)) {
                    log(std::wstring(L"[") + tag + L"] Skip lock on stock nde.dll (run Restore/Install first)");
                    continue;
                }
                if (e.comp == ComponentId::X64Loader && !IsOurX64Loader(dst)) {
                    log(L"[x64] Skip lock on stock gen_bigclock2.dll (run Restore/Install first)");
                    continue;
                }
                if (LockFileNtfs(dst)) {
                    ++count;
                    log(std::wstring(L"[") + tag + L"] LOCKED: " + e.rel_dst);
                } else {
                    ++failed;
                    log(std::wstring(L"[") + tag + L"] ERROR locking: " + e.rel_dst);
                }
            } else {
                if (UnlockFileNtfs(dst)) {
                    ++count;
                    log(std::wstring(L"[") + tag + L"] UNLOCKED: " + e.rel_dst);
                } else {
                    ++failed;
                    log(std::wstring(L"[") + tag + L"] ERROR unlocking: " + e.rel_dst);
                }
            }
        }
    }
    log(std::wstring(lock ? L"=== Locked " : L"=== Unlocked ") + std::to_wstring(count) + L" files ===");
    return failed == 0;
}

inline bool RunRestoreAfterUpdate(const PayloadBundle& bundle, const SetupOptions& opt,
                                  const LogCallback& log, const ProgressCallback& progress) {
    struct Target { TargetArch arch; std::wstring dir; };
    std::vector<Target> targets;
    if (opt.target_x86 && DirExistsW(JoinPathW(opt.dir_x86, L"Plugins"))) {
        targets.push_back({TargetArch::X86, opt.dir_x86});
    }
    if (opt.target_x64 && DirExistsW(JoinPathW(opt.dir_x64, L"Plugins"))) {
        targets.push_back({TargetArch::X64, opt.dir_x64});
    }
    if (targets.empty()) {
        log(L"ERROR: No WACUP installations found.");
        return false;
    }

    int total = 0;
    for (const auto& t : targets) {
        for (const auto& e : bundle.entries) {
            if (e.arch == t.arch) ++total;
        }
    }
    int cur = 0;
    int repaired = 0;
    int failed = 0;

    for (const auto& t : targets) {
        const wchar_t* tag = (t.arch == TargetArch::X64) ? L"x64" : L"x86";
        log(std::wstring(L"=== Verifying & Restoring [") + tag + L"] (" + t.dir + L") ===");
        for (const auto& e : bundle.entries) {
            if (e.arch != t.arch) continue;
            ++cur;
            if (progress && total > 0) progress((cur * 100) / total);
            std::wstring dst = JoinPathW(t.dir, e.rel_dst);
            bool need = false;

            if (!FileExistsW(dst)) {
                // Only auto-restore missing plugins if selected or present in Vault
                std::wstring vcopy = JoinPathW(JoinPathW(opt.vault_root, tag), e.name);
                if (IsComponentSelected(opt, e.comp) || (!opt.vault_root.empty() && FileExistsW(vcopy))) {
                    need = true;
                } else {
                    continue;
                }
            } else if (e.comp == ComponentId::SqliteNde && !IsOurSqliteNde(dst)) {
                need = true;
            } else if (e.comp == ComponentId::X64Loader && !IsOurX64Loader(dst)) {
                need = true;
            } else {
                std::wstring cur_h = ComputeSha256FileHex(dst);
                if (_wcsicmp(cur_h.c_str(), e.sha256_hex.c_str()) != 0) {
                    need = true;
                }
            }

            if (need) {
                if (InstallSingleEntry(bundle, e, t.dir, opt.vault_root, opt.lock_after, opt.force_abi, log)) {
                    ++repaired;
                } else {
                    ++failed;
                }
            } else if (opt.lock_after && !TestFileLocked(dst)) {
                if (LockFileNtfs(dst)) {
                    log(std::wstring(L"[") + tag + L"] RE-LOCKED: " + e.rel_dst);
                }
            }
        }
        if (t.arch == TargetArch::X86 && opt.disable_legacy_x86) {
            DisableLegacyX86Plugins(t.dir, true, true, log);
        }
    }

    log(L"=== Restore complete: repaired=" + std::to_wstring(repaired) +
        L", errors=" + std::to_wstring(failed) + L" ===");
    return failed == 0;
}

inline bool RunSafeWacupUpdate(const PayloadBundle& bundle, const SetupOptions& opt,
                               const std::wstring& installer_exe,
                               const LogCallback& log, const ProgressCallback& progress) {
    if (!FileExistsW(installer_exe)) {
        log(L"ERROR: WACUP installer not found: " + installer_exe);
        return false;
    }

    log(L"=== SafeUpdate: " + installer_exe + L" ===");
    log(L"1/3 Unlocking protected files before WACUP update...");
    RunLockOrUnlockAll(bundle, opt, false, log, nullptr);
    if (progress) progress(15);

    log(L"2/3 Launching WACUP installer (uncheck 'Run WACUP' at the end)...");
    SHELLEXECUTEINFOW sei = {};
    sei.cbSize = sizeof(sei);
    sei.fMask = SEE_MASK_NOCLOSEPROCESS;
    sei.lpVerb = L"open";
    sei.lpFile = installer_exe.c_str();
    sei.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&sei) || !sei.hProcess) {
        log(L"ERROR: Failed to launch WACUP installer.");
        if (opt.lock_after) {
            log(L"Re-locking protected files after failed installer launch...");
            RunLockOrUnlockAll(bundle, opt, true, log, nullptr);
        }
        return false;
    }
    WaitForSingleObject(sei.hProcess, INFINITE);
    DWORD exit_code = 0;
    GetExitCodeProcess(sei.hProcess, &exit_code);
    CloseHandle(sei.hProcess);
    log(L"WACUP installer finished (exit code " + std::to_wstring(exit_code) + L").");
    if (progress) progress(55);

    if (!FindRunningWacupPids().empty()) {
        log(L"WACUP launched after installer; requesting clean close before restoring plugins...");
        CloseRunningWacupGracefully(5000);
    }

    log(L"3/3 Checking ABI, archiving new stock nde.dll, restoring plugins & re-locking...");
    bool ok = RunRestoreAfterUpdate(bundle, opt, log, [&](int p) {
        if (progress) progress(55 + (p * 45) / 100);
    });
    if (progress) progress(100);
    return ok;
}

}  // namespace wacup_setup
