#pragma once

#include <cstddef>
#include <cstdint>

namespace nde_sqlite {

// Allocates / frees memory on Winamp.dll's shared heap when running inside WACUP
// (ordinals 727 SafeCalloc, 729 SafeFree, 1092 malloc), falling back to CRT otherwise.
void* WinampHeapMalloc(size_t bytes);
void* WinampHeapCalloc(size_t bytes);
void  WinampHeapFree(void* ptr);

// Exact binary-compatible header preceding every ndestring wchar_t* pointer.
struct NdeStringHeader {
    volatile long refcount; // +0x00 (atomic refcount, starts at 1)
    uint32_t char_len;      // +0x04 (character count excluding null terminator)
    // wchar_t data[char_len + 1] immediately follows at +0x08
};

static_assert(sizeof(NdeStringHeader) == 8, "NdeStringHeader must be exactly 8 bytes");

inline bool IsValidPointer(const void* p) {
    return reinterpret_cast<uintptr_t>(p) > 0xFFFFu;
}

} // namespace nde_sqlite
