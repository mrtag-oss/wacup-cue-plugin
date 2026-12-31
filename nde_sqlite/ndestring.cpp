#include "ndestring.h"
#include "nde_abi.h"

#include <windows.h>
#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <cwchar>
#include <mutex>

namespace nde_sqlite {

namespace {

typedef void* (__cdecl *WinampSafeCallocFn)(size_t);
typedef void  (__cdecl *WinampSafeFreeFn)(void*);
typedef void* (__cdecl *WinampMallocFn)(size_t);

struct WinampHeapApi {
    WinampSafeCallocFn safe_calloc = nullptr;
    WinampSafeFreeFn   safe_free   = nullptr;
    WinampMallocFn     raw_malloc  = nullptr;
};

std::once_flag g_heap_once;
WinampHeapApi g_heap_api;

void EnsureWinampHeapResolved() {
    std::call_once(g_heap_once, []() {
        HMODULE hWinamp = GetModuleHandleW(L"winamp.dll");
        if (!hWinamp) {
            hWinamp = GetModuleHandleW(L"Winamp.dll");
        }
        if (hWinamp) {
            auto fn_calloc = reinterpret_cast<WinampSafeCallocFn>(
                GetProcAddress(hWinamp, MAKEINTRESOURCEA(727)));
            auto fn_free = reinterpret_cast<WinampSafeFreeFn>(
                GetProcAddress(hWinamp, MAKEINTRESOURCEA(729)));
            auto fn_malloc = reinterpret_cast<WinampMallocFn>(
                GetProcAddress(hWinamp, MAKEINTRESOURCEA(1092)));
            if (fn_calloc && fn_free && fn_malloc) {
                g_heap_api.safe_calloc = fn_calloc;
                g_heap_api.safe_free = fn_free;
                g_heap_api.raw_malloc = fn_malloc;
            }
        }
    });
}

NdeStringHeader* AllocNdeStringRaw(size_t char_count) {
    // Matches WACUP nde.dll 0x10004ce0: allocates (char_count * 2 + 10) bytes
    const size_t max_chars = std::min<size_t>(
        static_cast<size_t>(UINT32_MAX),
        (SIZE_MAX - sizeof(NdeStringHeader)) / sizeof(wchar_t) - 1);
    if (char_count > max_chars) {
        return nullptr;
    }
    const size_t total_bytes = sizeof(NdeStringHeader) + (char_count + 1) * sizeof(wchar_t);
    auto* hdr = static_cast<NdeStringHeader*>(WinampHeapMalloc(total_bytes));
    if (!hdr) return nullptr;
    hdr->refcount = 1;
    hdr->char_len = static_cast<uint32_t>(char_count);
    wchar_t* data = reinterpret_cast<wchar_t*>(hdr + 1);
    data[char_count] = L'\0';
    return hdr;
}

inline NdeStringHeader* HeaderFromString(const wchar_t* s) {
    if (!IsValidPointer(s)) return nullptr;
    return reinterpret_cast<NdeStringHeader*>(
        const_cast<wchar_t*>(s)) - 1;
}

// WACUP itemRecordW layout matching Ord 181 / 182 / 183 on x86 (128B) and x64 Build 25892+ (240B).
struct ExtendedInfoPair {
    const wchar_t* key;
    wchar_t* value;
};

#ifdef _WIN64
constexpr size_t kItemRecordWSize = kItemRecordWSizeX64; // 0xF0 (240 bytes) on x64 WACUP Build 25892+
constexpr size_t kItemRecordWExtInfoOff = 0xA0;          // extended_info offset on x64
constexpr size_t kItemRecordWCategoryOff = 0xA8;         // category offset on x64
constexpr size_t kItemRecordWPodcastChannelOff = 0xC8;   // podcastchannel offset on x64
constexpr size_t kItemRecordWDirectorOff = 0xD0;         // director offset on x64
constexpr size_t kItemRecordWProducerOff = 0xD8;         // producer offset on x64
constexpr size_t kItemRecordWArtworkTypeOff = 0xE0;      // artworktype offset on x64
constexpr size_t kExtInfoAllocBytes = 0x100;             // 16 pairs * 16 bytes
#else
constexpr size_t kItemRecordWSize = kItemRecordWSizeX86; // 0x80 (128 bytes) on x86 WACUP
constexpr size_t kItemRecordWExtInfoOff = 0x78;          // extended_info offset on x86
constexpr size_t kItemRecordWCategoryOff = 0x7C;         // category offset on x86
constexpr size_t kExtInfoAllocBytes = 0x80;              // 16 pairs * 8 bytes
#endif

constexpr size_t kMaxExtInfoPairs = 15; // 16th slot kept NULL-terminated

} // namespace

void* WinampHeapMalloc(size_t bytes) {
    EnsureWinampHeapResolved();
    if (g_heap_api.raw_malloc) {
        return g_heap_api.raw_malloc(bytes);
    }
    return std::malloc(bytes);
}

void* WinampHeapCalloc(size_t bytes) {
    EnsureWinampHeapResolved();
    if (g_heap_api.safe_calloc) {
        return g_heap_api.safe_calloc(bytes);
    }
    return std::calloc(bytes > 0 ? bytes : 1, 1);
}

void WinampHeapFree(void* ptr) {
    if (!ptr) return;
    EnsureWinampHeapResolved();
    if (g_heap_api.safe_free) {
        g_heap_api.safe_free(ptr);
        return;
    }
    std::free(ptr);
}

} // namespace nde_sqlite

using namespace nde_sqlite;

extern "C" {

// @1: ndestring_wcsndup
wchar_t* __cdecl NDE_String_WcsnDup(const wchar_t* src, size_t len) {
    if (!IsValidPointer(src) || len == 0 || src[0] == L'\0') {
        return nullptr;
    }
    size_t actual_len = wcsnlen(src, len);
    if (actual_len == 0) {
        return nullptr;
    }
    NdeStringHeader* hdr = AllocNdeStringRaw(actual_len);
    if (!hdr) return nullptr;
    wchar_t* dst = reinterpret_cast<wchar_t*>(hdr + 1);
    std::memcpy(dst, src, actual_len * sizeof(wchar_t));
    dst[actual_len] = L'\0';
    return dst;
}

// @2: ndestring_len_checked
uint32_t __cdecl NDE_String_LenChecked(const wchar_t* s) {
    if (!IsValidPointer(s)) {
        return 0;
    }
    const NdeStringHeader* hdr = HeaderFromString(s);
    if (!hdr) return 0xFFFFFFFFu;
    return hdr->char_len;
}

// @3: ndestring_malloc (takes wchar_t character count!)
wchar_t* __cdecl NDE_String_Malloc(size_t char_count) {
    NdeStringHeader* hdr = AllocNdeStringRaw(char_count);
    if (!hdr) return nullptr;
    wchar_t* dst = reinterpret_cast<wchar_t*>(hdr + 1);
    dst[0] = L'\0';
    return dst;
}

// @4: ndestring_release
void __cdecl NDE_String_Release(wchar_t* s) {
    NdeStringHeader* hdr = HeaderFromString(s);
    if (!hdr) return;
    if (InterlockedDecrement(&hdr->refcount) == 0) {
        wchar_t* data = reinterpret_cast<wchar_t*>(hdr + 1);
        if (hdr->char_len > 0) {
            data[hdr->char_len] = L'\0';
            data[0] = L'\0';
        }
        WinampHeapFree(hdr);
    }
}

// @5: ndestring_retain
wchar_t* __cdecl NDE_String_Retain(wchar_t* s) {
    NdeStringHeader* hdr = HeaderFromString(s);
    if (!hdr) return nullptr;
    InterlockedIncrement(&hdr->refcount);
    return s;
}

// @6: ndestring_wcsdup
wchar_t* __cdecl NDE_String_WcsDup(const wchar_t* src) {
    if (!IsValidPointer(src) || src[0] == L'\0') {
        return nullptr;
    }
    size_t len = std::wcslen(src);
    NdeStringHeader* hdr = AllocNdeStringRaw(len);
    if (!hdr) return nullptr;
    wchar_t* dst = reinterpret_cast<wchar_t*>(hdr + 1);
    std::memcpy(dst, src, len * sizeof(wchar_t));
    dst[len] = L'\0';
    return dst;
}

// @7: ndestring_set_len
void __cdecl NDE_String_SetLen(wchar_t* s, uint32_t new_len) {
    NdeStringHeader* hdr = HeaderFromString(s);
    if (!hdr) return;
    hdr->char_len = new_len;
}

// @9: ndestring_len
uint32_t __cdecl NDE_String_Len(const wchar_t* s) {
    const NdeStringHeader* hdr = HeaderFromString(s);
    if (!hdr) return 0;
    return hdr->char_len;
}

// @181: setRecordExtendedItem_fast (matches WACUP nde.dll x86 0x5870 / x64 0x5f00)
const wchar_t* __cdecl NDE_SetRecordExtendedItem(void* item_rec,
                                                 const wchar_t* name,
                                                 const wchar_t* value,
                                                 int len,
                                                 unsigned char release_src,
                                                 unsigned char retain_src) {
    const bool valid_val = IsValidPointer(value);
    wchar_t* stored = nullptr;
    bool released_value = false;

    if (IsValidPointer(item_rec) && IsValidPointer(name) && name[0] != L'\0') {
        auto** ext_slot = reinterpret_cast<ExtendedInfoPair**>(
            static_cast<uint8_t*>(item_rec) + kItemRecordWExtInfoOff);
        ExtendedInfoPair* arr = *ext_slot;

        size_t idx = 0;
        bool found = false;
        if (!arr) {
            arr = static_cast<ExtendedInfoPair*>(WinampHeapCalloc(kExtInfoAllocBytes));
            *ext_slot = arr;
        } else if (IsValidPointer(arr)) {
            while (arr[idx].key != nullptr) {
                if (arr[idx].key == name) {
                    found = true;
                    break;
                }
                ++idx;
                if (idx >= kMaxExtInfoPairs) break;
            }
        } else {
            arr = nullptr;
        }

        if (arr && idx < kMaxExtInfoPairs) {
            // Compute stored value BEFORE releasing old arr[idx].value to avoid UAF on self-update
            if (valid_val && value[0] != L'\0') {
                if (retain_src) {
                    stored = NDE_String_Retain(const_cast<wchar_t*>(value));
                } else if (len < 0) {
                    stored = NDE_String_WcsDup(value);
                } else if (len > 0) {
                    stored = NDE_String_WcsnDup(value, static_cast<size_t>(len));
                }
                // len == 0 -> stored remains nullptr (empty)
            }

            wchar_t* old_val = found ? arr[idx].value : nullptr;
            if (!found) {
                arr[idx].key = name;
            }
            arr[idx].value = stored;
            if (old_val) {
                if (old_val == value) {
                    released_value = true;
                }
                NDE_String_Release(old_val);
            }
        }
    }

    if (release_src) {
        if (valid_val) {
            NDE_String_Release(const_cast<wchar_t*>(value));
        }
        return stored;
    }
    if (released_value) {
        return stored;
    }
    return valid_val ? value : nullptr;
}

// @182: allocItemRecords
void* __cdecl NDE_AllocItemRecords(size_t count) {
    if (count == 0 || count > SIZE_MAX / kItemRecordWSize) {
        return nullptr;
    }
    return WinampHeapCalloc(count * kItemRecordWSize);
}

// @183: freeRecord (matches WACUP nde.dll x86 0x5950 / x64 0x6060)
void __cdecl NDE_FreeItemRecord(void* item_rec) {
    if (!IsValidPointer(item_rec)) return;

    auto** ptrs = static_cast<wchar_t**>(item_rec);
    // First 11 wchar_t* fields: filename, title, album, artist, comment, genre,
    // albumartist, replaygain_album_gain, replaygain_track_gain, publisher, composer
    for (int i = 0; i < 11; ++i) {
        NDE_String_Release(ptrs[i]);
    }

    auto** ext_slot = reinterpret_cast<ExtendedInfoPair**>(
        static_cast<uint8_t*>(item_rec) + kItemRecordWExtInfoOff);
    ExtendedInfoPair* arr = *ext_slot;
    if (IsValidPointer(arr)) {
        for (size_t i = 0; arr[i].key != nullptr; ++i) {
            if (arr[i].value) {
                NDE_String_Release(arr[i].value);
            }
        }
        WinampHeapFree(arr);
    }

    NDE_String_Release(*reinterpret_cast<wchar_t**>(
        static_cast<uint8_t*>(item_rec) + kItemRecordWCategoryOff));

#ifdef _WIN64
    NDE_String_Release(*reinterpret_cast<wchar_t**>(
        static_cast<uint8_t*>(item_rec) + kItemRecordWPodcastChannelOff));
    NDE_String_Release(*reinterpret_cast<wchar_t**>(
        static_cast<uint8_t*>(item_rec) + kItemRecordWDirectorOff));
    NDE_String_Release(*reinterpret_cast<wchar_t**>(
        static_cast<uint8_t*>(item_rec) + kItemRecordWProducerOff));
    NDE_String_Release(*reinterpret_cast<wchar_t**>(
        static_cast<uint8_t*>(item_rec) + kItemRecordWArtworkTypeOff));
#endif

    std::memset(item_rec, 0, kItemRecordWSize);
}

} // extern "C"
