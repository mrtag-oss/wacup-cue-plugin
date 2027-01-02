#pragma once

#include <windows.h>

#include <cstdint>
#include <cwctype>
#include <string>

namespace wacupfix {

struct MlViewListSignature {
    HWND view = nullptr;
    int cnt[4] = {-1, -1, -1, -1}; // SysListView32 IDs: 1000, 1001, 1002, 1004
    bool valid = false;
};

inline bool DidMlViewAlreadyRefresh(const MlViewListSignature& before, const MlViewListSignature& after) {
    if (!before.valid || !after.valid) return false;
    if (before.view != after.view) return true; // View was switched/reloaded since playback started
    // Adding a newly played track can only increase a visible ListView's item count; ignore decreases
    // caused by an unrelated earlier dedup/removal refresh finishing after playback began.
    for (int i = 0; i < 4; ++i) {
        if (before.cnt[i] >= 0 && after.cnt[i] > before.cnt[i]) {
            return true;
        }
    }
    return false;
}

inline uint64_t HashWString64(const std::wstring& s) {
    uint64_t h = 14695981039346656037ULL;
    for (wchar_t ch : s) {
        h ^= static_cast<uint64_t>(ch);
        h *= 1099511628211ULL;
    }
    return h;
}

inline std::wstring ToLowerUnicodeW(const std::wstring& s) {
    if (s.empty()) return L"";
    int n = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                          s.data(), static_cast<int>(s.size()),
                          nullptr, 0, nullptr, nullptr, 0);
    if (n > 0) {
        std::wstring out(static_cast<size_t>(n), L'\0');
        int written = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                                    s.data(), static_cast<int>(s.size()),
                                    &out[0], n, nullptr, nullptr, 0);
        if (written > 0) {
            out.resize(static_cast<size_t>(written));
            return out;
        }
    }
    std::wstring out = s;
    for (wchar_t& ch : out) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return out;
}

inline std::wstring NormalizePathForCompare(const std::wstring& path) {
    std::wstring res = path;
    for (wchar_t& ch : res) {
        if (ch == L'/') ch = L'\\';
    }
    while (res.size() > 3 && res.back() == L'\\') {
        res.pop_back();
    }
    return ToLowerUnicodeW(res);
}

inline bool EndsWithInsensitiveW(const std::wstring& s, const wchar_t* suffix) {
    if (!suffix) return false;
    size_t slen = wcslen(suffix);
    if (s.size() < slen) return false;
    return _wcsicmp(s.c_str() + (s.size() - slen), suffix) == 0;
}

// Matches virtual CUE track URIs ("<path>.cue#NN.cue" or "cue://...") and bare ".cue" files.
inline bool IsVirtualCueUri(const wchar_t* path) {
    if (!path || !path[0]) return false;
    if (_wcsnicmp(path, L"cue://", 6) == 0) return true;
    const wchar_t* hash = wcsrchr(path, L'#');
    if (!hash || hash == path) return false;
    size_t prefix_len = static_cast<size_t>(hash - path);
    if (prefix_len < 4 || _wcsnicmp(hash - 4, L".cue", 4) != 0) return false;
    const wchar_t* p = hash + 1;
    if (*p < L'0' || *p > L'9') return false;
    while (*p >= L'0' && *p <= L'9') ++p;
    return (*p == L'\0' || _wcsicmp(p, L".cue") == 0);
}

inline bool IsBareCuePath(const wchar_t* path) {
    if (!path || !path[0]) return false;
    if (IsVirtualCueUri(path)) return false;
    size_t len = wcslen(path);
    return len >= 4 && _wcsicmp(path + (len - 4), L".cue") == 0;
}

inline bool IsCuePathOrUri(const wchar_t* path) {
    return IsVirtualCueUri(path) || IsBareCuePath(path);
}

inline std::wstring CanonicalizePathIfShortW(const std::wstring& path) {
    if (path.empty()) return path;
    if (path.find(L'~') == std::wstring::npos) return path;
    if (path.find(L"://") != std::wstring::npos || IsVirtualCueUri(path.c_str())) return path;
    wchar_t buf[4096];
    DWORD ln = GetLongPathNameW(path.c_str(), buf, 4096);
    if (ln > 0 && ln < 4096) {
        return std::wstring(buf, ln);
    }
    return path;
}

inline bool FileExistsW(const std::wstring& path) {
    if (path.empty()) return false;
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

} // namespace wacupfix
