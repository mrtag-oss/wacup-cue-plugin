#pragma once

#include <windows.h>
#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <string>

namespace cuesheet {

inline void DebugLog(const wchar_t* fmt, ...) {
    static std::once_flag s_init_flag;
    static std::wstring s_log_path;
    std::call_once(s_init_flag, []() {
        wchar_t buf[MAX_PATH] = {};
        DWORD n = GetEnvironmentVariableW(L"WACUP_CUE_LOG", buf, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            s_log_path.assign(buf, n);
        }
    });
    if (s_log_path.empty()) return;

    wchar_t buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(buf, 2047, fmt, ap);
    va_end(ap);
    buf[2047] = 0;

    HANDLE h = CreateFileW(s_log_path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE,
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
