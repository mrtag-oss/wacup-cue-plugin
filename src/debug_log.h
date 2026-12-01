#pragma once

#include <windows.h>
#include <cstdarg>
#include <cstdio>

namespace cuesheet {

inline void DebugLog(const wchar_t* fmt, ...) {
    static wchar_t log_path[MAX_PATH] = {};
    static int checked = 0;
    if (!checked) {
        checked = 1;
        DWORD n = GetEnvironmentVariableW(L"WACUP_CUE_LOG", log_path, MAX_PATH);
        if (n == 0 || n >= MAX_PATH) {
            log_path[0] = 0;
        }
    }
    if (!log_path[0]) return;

    wchar_t buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(buf, 2047, fmt, ap);
    va_end(ap);
    buf[2047] = 0;

    HANDLE h = CreateFileW(log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        char utf8[4096];
        int len = WideCharToMultiByte(CP_UTF8, 0, buf, -1, utf8, sizeof(utf8) - 2, nullptr, nullptr);
        if (len > 1) {
            utf8[len - 1] = '\r';
            utf8[len] = '\n';
            DWORD written = 0;
            WriteFile(h, utf8, static_cast<DWORD>(len + 1), &written, nullptr);
        }
        CloseHandle(h);
    }
}

} // namespace cuesheet
