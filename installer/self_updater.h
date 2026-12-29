#pragma once

#include "guard_ops.h"
#include "version.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace wacup_setup {

constexpr wchar_t kUpdateRepoOwner[] = L"mrtag-oss";
constexpr wchar_t kUpdateRepoName[]  = L"wacup-cue-plugin";
constexpr wchar_t kUpdateAssetName[] = L"WACUP_Plugins_Setup.exe";

struct ReleaseUpdateInfo {
    bool checked = false;
    bool has_update = false;
    std::wstring current_tag = SETUP_VER_TAG_W;
    std::wstring remote_tag;
    std::wstring html_url;
    std::wstring download_url;
    std::wstring expected_sha256;  // Uppercase 64-char hex from GitHub asset digest (if provided)
    uint64_t asset_size = 0;
    std::wstring error;
};

namespace updater_detail {

inline bool ParseSemver(const std::wstring& tag, int& maj, int& min, int& pat) {
    maj = min = pat = 0;
    size_t i = 0;
    while (i < tag.size() && (tag[i] == L'v' || tag[i] == L'V' || tag[i] == L' ')) ++i;
    auto read_num = [&](int& out) -> bool {
        if (i >= tag.size() || tag[i] < L'0' || tag[i] > L'9') return false;
        int acc = 0;
        while (i < tag.size() && tag[i] >= L'0' && tag[i] <= L'9') {
            acc = acc * 10 + (tag[i] - L'0');
            if (acc > 999999) return false;
            ++i;
        }
        out = acc;
        return true;
    };
    if (!read_num(maj)) return false;
    if (i < tag.size() && tag[i] == L'.') {
        ++i;
        if (!read_num(min)) return false;
    }
    if (i < tag.size() && tag[i] == L'.') {
        ++i;
        if (!read_num(pat)) return false;
    }
    return true;
}

inline int CompareSemverTags(const std::wstring& a, const std::wstring& b) {
    int a1 = 0, a2 = 0, a3 = 0;
    int b1 = 0, b2 = 0, b3 = 0;
    if (!ParseSemver(a, a1, a2, a3) || !ParseSemver(b, b1, b2, b3)) return 0;
    if (a1 != b1) return (a1 < b1) ? -1 : 1;
    if (a2 != b2) return (a2 < b2) ? -1 : 1;
    if (a3 != b3) return (a3 < b3) ? -1 : 1;
    return 0;
}

inline std::wstring Utf8ToWideSimple(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return L"";
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), &w[0], n);
    return w;
}

// Extracts a JSON string value for `"key": "value"` starting at or after `from_pos` up to `end_pos`.
inline bool ExtractJsonString(const std::string& json, const char* key, size_t from_pos, size_t end_pos,
                              std::string& out, size_t* out_next_pos = nullptr) {
    out.clear();
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = from_pos;
    while (pos < end_pos) {
        size_t f = json.find(needle, pos);
        if (f == std::string::npos || f >= end_pos) return false;
        size_t p = f + needle.size();
        while (p < end_pos && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
        if (p >= end_pos || json[p] != ':') {
            pos = f + needle.size();
            continue;
        }
        ++p;
        while (p < end_pos && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
        if (p >= end_pos || json[p] != '"') {
            pos = p;
            continue;
        }
        ++p;
        std::string val;
        while (p < end_pos && json[p] != '"') {
            if (json[p] == '\\' && p + 1 < end_pos) {
                char esc = json[++p];
                switch (esc) {
                    case '"':  val.push_back('"'); break;
                    case '\\': val.push_back('\\'); break;
                    case '/':  val.push_back('/'); break;
                    case 'n':  val.push_back('\n'); break;
                    case 'r':  val.push_back('\r'); break;
                    case 't':  val.push_back('\t'); break;
                    default:   val.push_back(esc); break;
                }
            } else {
                val.push_back(json[p]);
            }
            ++p;
        }
        if (p < end_pos && json[p] == '"') {
            out = std::move(val);
            if (out_next_pos) *out_next_pos = p + 1;
            return true;
        }
        return false;
    }
    return false;
}

inline bool ExtractJsonUInt64(const std::string& json, const char* key, size_t from_pos, size_t end_pos,
                              uint64_t& out) {
    out = 0;
    std::string needle = std::string("\"") + key + "\"";
    size_t pos = from_pos;
    while (pos < end_pos) {
        size_t f = json.find(needle, pos);
        if (f == std::string::npos || f >= end_pos) return false;
        size_t p = f + needle.size();
        while (p < end_pos && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
        if (p >= end_pos || json[p] != ':') {
            pos = f + needle.size();
            continue;
        }
        ++p;
        while (p < end_pos && (json[p] == ' ' || json[p] == '\t' || json[p] == '\r' || json[p] == '\n')) ++p;
        if (p >= end_pos || json[p] < '0' || json[p] > '9') {
            pos = p;
            continue;
        }
        uint64_t acc = 0;
        while (p < end_pos && json[p] >= '0' && json[p] <= '9') {
            acc = acc * 10u + static_cast<uint64_t>(json[p] - '0');
            ++p;
        }
        out = acc;
        return true;
    }
    return false;
}

inline bool IsAllowedGitHubDownloadUrl(const std::wstring& url) {
    return x64loader::StartsWithInsensitiveW(url, L"https://github.com/") ||
           x64loader::StartsWithInsensitiveW(url, L"https://objects.githubusercontent.com/") ||
           x64loader::StartsWithInsensitiveW(url, L"https://release-assets.githubusercontent.com/");
}

inline HINTERNET OpenWinHttpSession() {
    std::wstring ua = std::wstring(L"WACUP-Plugins-Setup/") + SETUP_VER_STR_W;
    HINTERNET h = WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                              WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!h) {
        h = WinHttpOpen(ua.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (h) {
        WinHttpSetTimeouts(h, 5000, 6000, 8000, 15000);
        // Prefer TLS 1.2 + TLS 1.3; fall back cleanly to TLS 1.2 on older Windows builds
        DWORD protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2 | 0x00002000u /*TLS1_3*/;
        if (!WinHttpSetOption(h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos))) {
            protos = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
            WinHttpSetOption(h, WINHTTP_OPTION_SECURE_PROTOCOLS, &protos, sizeof(protos));
        }
    }
    return h;
}

struct ParsedUrl {
    std::wstring host;
    std::wstring path;
    INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
    bool is_https = true;
};

inline bool CrackUrlW(const std::wstring& url, ParsedUrl& out) {
    URL_COMPONENTS uc = {};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256] = {};
    wchar_t path[2048] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = _countof(host);
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = _countof(path);
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc)) {
        return false;
    }
    out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
    out.path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (out.path.empty()) out.path = L"/";
    out.port = uc.nPort;
    out.is_https = (uc.nScheme == INTERNET_SCHEME_HTTPS);
    return !out.host.empty();
}

}  // namespace updater_detail

// Parses GitHub `/releases/latest` JSON payload into ReleaseUpdateInfo.
inline bool ParseGitHubReleaseJson(const std::string& json, const std::wstring& current_tag,
                                   ReleaseUpdateInfo& out) {
    out = ReleaseUpdateInfo{};
    out.current_tag = current_tag;

    std::string tag, html_url;
    if (!updater_detail::ExtractJsonString(json, "tag_name", 0, json.size(), tag) || tag.empty()) {
        out.error = L"Invalid GitHub release response (missing tag_name).";
        return false;
    }
    updater_detail::ExtractJsonString(json, "html_url", 0, json.size(), html_url);

    out.remote_tag = updater_detail::Utf8ToWideSimple(tag);
    out.html_url = updater_detail::Utf8ToWideSimple(html_url);

    // Find the matching asset object inside "assets": [ ... ]
    size_t assets_pos = json.find("\"assets\"");
    if (assets_pos != std::string::npos) {
        size_t arr_start = json.find('[', assets_pos);
        if (arr_start != std::string::npos) {
            // Walk each `{ ... }` object at depth 1 inside assets array
            size_t p = arr_start + 1;
            int depth = 0;
            size_t obj_start = std::string::npos;
            bool in_str = false;
            while (p < json.size()) {
                char c = json[p];
                if (in_str) {
                    if (c == '\\' && p + 1 < json.size()) { ++p; }
                    else if (c == '"') { in_str = false; }
                } else {
                    if (c == '"') {
                        in_str = true;
                    } else if (c == '{') {
                        if (depth == 0) obj_start = p;
                        ++depth;
                    } else if (c == '}') {
                        --depth;
                        if (depth == 0 && obj_start != std::string::npos) {
                            size_t obj_end = p + 1;
                            std::string aname;
                            if (updater_detail::ExtractJsonString(json, "name", obj_start, obj_end, aname) &&
                                _wcsicmp(updater_detail::Utf8ToWideSimple(aname).c_str(), kUpdateAssetName) == 0) {
                                std::string dl, digest;
                                uint64_t sz = 0;
                                updater_detail::ExtractJsonString(json, "browser_download_url", obj_start, obj_end, dl);
                                updater_detail::ExtractJsonString(json, "digest", obj_start, obj_end, digest);
                                updater_detail::ExtractJsonUInt64(json, "size", obj_start, obj_end, sz);
                                out.download_url = updater_detail::Utf8ToWideSimple(dl);
                                out.asset_size = sz;
                                if (digest.size() > 7 && _strnicmp(digest.c_str(), "sha256:", 7) == 0) {
                                    std::wstring dh = updater_detail::Utf8ToWideSimple(digest.substr(7));
                                    for (wchar_t& ch : dh) {
                                        if (ch >= L'a' && ch <= L'f') ch = static_cast<wchar_t>(ch - L'a' + L'A');
                                    }
                                    if (dh.size() == 64) out.expected_sha256 = std::move(dh);
                                }
                                break;
                            }
                            obj_start = std::string::npos;
                        }
                    } else if (c == ']' && depth == 0) {
                        break;
                    }
                }
                ++p;
            }
        }
    }

    out.checked = true;
    out.has_update = (updater_detail::CompareSemverTags(current_tag, out.remote_tag) < 0) &&
                     !out.download_url.empty() &&
                     updater_detail::IsAllowedGitHubDownloadUrl(out.download_url);
    return true;
}

// Queries GitHub Releases API over HTTPS for the latest WACUP_Plugins_Setup.exe release.
inline ReleaseUpdateInfo CheckGitHubLatestRelease(const std::wstring& current_tag = SETUP_VER_TAG_W) {
    ReleaseUpdateInfo info;
    info.current_tag = current_tag;

    HINTERNET hSession = updater_detail::OpenWinHttpSession();
    if (!hSession) {
        info.error = L"WinHttpOpen failed.";
        return info;
    }

    std::wstring api_path = std::wstring(L"/repos/") + kUpdateRepoOwner + L"/" +
                            kUpdateRepoName + L"/releases/latest";
    HINTERNET hConn = WinHttpConnect(hSession, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET hReq = hConn ? WinHttpOpenRequest(hConn, L"GET", api_path.c_str(), nullptr,
                                                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                WINHTTP_FLAG_SECURE) : nullptr;
    if (!hReq) {
        if (hConn) WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSession);
        info.error = L"Failed to open HTTPS request to api.github.com.";
        return info;
    }

    const wchar_t* hdrs = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    BOOL ok = WinHttpSendRequest(hReq, hdrs, static_cast<DWORD>(-1),
                                 WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(hReq, nullptr);

    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    if (ok) {
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz, WINHTTP_NO_HEADER_INDEX);
    }

    std::string body;
    if (ok && status == 200) {
        char buf[8192];
        while (body.size() < 512 * 1024) {
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hReq, &avail) || avail == 0) break;
            DWORD to_read = std::min<DWORD>(avail, sizeof(buf));
            DWORD got = 0;
            if (!WinHttpReadData(hReq, buf, to_read, &got) || got == 0) break;
            body.append(buf, got);
        }
    } else {
        DWORD err = GetLastError();
        wchar_t eb[160];
        if (!ok) {
            _snwprintf_s(eb, _countof(eb), _TRUNCATE, L"Network error contacting GitHub (WinHTTP %lu).", err);
        } else {
            _snwprintf_s(eb, _countof(eb), _TRUNCATE, L"GitHub API returned HTTP %lu.", status);
        }
        info.error = eb;
    }

    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSession);

    if (!body.empty()) {
        ParseGitHubReleaseJson(body, current_tag, info);
    }
    return info;
}

// Downloads the new WACUP_Plugins_Setup.exe over HTTPS, verifies size + PE header + SHA-256 digest.
inline bool DownloadAndVerifyUpdate(const ReleaseUpdateInfo& info, const std::wstring& dst_path,
                                    const LogCallback& log, const ProgressCallback& progress) {
    if (!updater_detail::IsAllowedGitHubDownloadUrl(info.download_url)) {
        if (log) log(L"ERROR: Refused untrusted download URL.");
        return false;
    }

    updater_detail::ParsedUrl pu;
    if (!updater_detail::CrackUrlW(info.download_url, pu) || !pu.is_https) {
        if (log) log(L"ERROR: Invalid HTTPS download URL.");
        return false;
    }

    HINTERNET hSession = updater_detail::OpenWinHttpSession();
    if (!hSession) {
        if (log) log(L"ERROR: WinHttpOpen failed.");
        return false;
    }
    // Never allow HTTPS -> HTTP downgrade on redirects
    DWORD redir = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
    WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redir, sizeof(redir));
    WinHttpSetTimeouts(hSession, 8000, 10000, 15000, 60000);

    HINTERNET hConn = WinHttpConnect(hSession, pu.host.c_str(), pu.port, 0);
    HINTERNET hReq = hConn ? WinHttpOpenRequest(hConn, L"GET", pu.path.c_str(), nullptr,
                                                WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                                WINHTTP_FLAG_SECURE) : nullptr;
    if (!hReq) {
        if (hConn) WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSession);
        if (log) log(L"ERROR: Failed to connect to GitHub download server.");
        return false;
    }

    if (log) log(L"Downloading " + info.remote_tag + L" from GitHub Releases...");
    BOOL ok = WinHttpSendRequest(hReq, WINHTTP_NO_ADDITIONAL_HEADERS, 0,
                                 WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(hReq, nullptr);

    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    uint64_t content_len = info.asset_size;
    if (ok) {
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz, WINHTTP_NO_HEADER_INDEX);
        wchar_t cl_buf[64] = {};
        DWORD cl_sz = sizeof(cl_buf);
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                cl_buf, &cl_sz, WINHTTP_NO_HEADER_INDEX) && cl_buf[0]) {
            uint64_t parsed = _wcstoui64(cl_buf, nullptr, 10);
            if (parsed > 0) content_len = parsed;
        }
    }

    if (!ok || status != 200) {
        DWORD err = GetLastError();
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSession);
        if (log) {
            wchar_t eb[160];
            _snwprintf_s(eb, _countof(eb), _TRUNCATE, L"ERROR: Download failed (HTTP=%lu, WinHTTP=%lu).", status, err);
            log(eb);
        }
        return false;
    }

    HANDLE hf = CreateFileW(dst_path.c_str(), GENERIC_WRITE, 0, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) {
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSession);
        if (log) log(L"ERROR: Unable to create temp download file: " + dst_path);
        return false;
    }

    uint64_t total_got = 0;
    bool io_ok = true;
    std::vector<uint8_t> buf(65536);
    while (true) {
        DWORD avail = 0;
        if (!WinHttpQueryDataAvailable(hReq, &avail)) {
            io_ok = false;
            break;
        }
        if (avail == 0) break;
        DWORD to_read = std::min<DWORD>(avail, static_cast<DWORD>(buf.size()));
        DWORD got = 0;
        if (!WinHttpReadData(hReq, buf.data(), to_read, &got)) {
            io_ok = false;
            break;
        }
        if (got == 0) break;
        DWORD wr = 0;
        if (!WriteFile(hf, buf.data(), got, &wr, nullptr) || wr != got) {
            io_ok = false;
            break;
        }
        total_got += got;
        if (total_got > 100ULL * 1024ULL * 1024ULL) {
            io_ok = false;
            break;
        }
        if (progress && content_len > 0) {
            int pct = static_cast<int>(std::min<uint64_t>(95, (total_got * 95ULL) / content_len));
            progress(pct);
        }
    }

    CloseHandle(hf);
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSession);

    if (!io_ok || total_got < 65536 || (info.asset_size > 0 && total_got != info.asset_size)) {
        DeleteFileW(dst_path.c_str());
        if (log) log(L"ERROR: Incomplete download (got " + std::to_wstring(total_got) + L" bytes).");
        return false;
    }

    // Verify valid PE header (MZ)
    std::vector<uint8_t> hdr_check;
    if (!ReadWholeFileW(dst_path, hdr_check) || hdr_check.size() < 0x100 ||
        hdr_check[0] != 'M' || hdr_check[1] != 'Z') {
        DeleteFileW(dst_path.c_str());
        if (log) log(L"ERROR: Downloaded file is not a valid Windows executable.");
        return false;
    }

    // Verify SHA-256 against GitHub Release digest
    uint8_t raw_hash[32] = {};
    if (!ComputeSha256Bytes(hdr_check.data(), hdr_check.size(), raw_hash)) {
        DeleteFileW(dst_path.c_str());
        if (log) log(L"ERROR: Failed to compute SHA-256 of downloaded update.");
        return false;
    }
    std::wstring actual_hex = PayloadBundle::BytesToHexUpper(raw_hash, 32);
    if (!info.expected_sha256.empty() && _wcsicmp(actual_hex.c_str(), info.expected_sha256.c_str()) != 0) {
        DeleteFileW(dst_path.c_str());
        if (log) log(L"ERROR: SHA-256 mismatch! Expected " + info.expected_sha256.substr(0, 16) +
                     L"... got " + actual_hex.substr(0, 16) + L"...");
        return false;
    }

    if (progress) progress(100);
    if (log) log(L"Verified download (" + std::to_wstring(total_got) + L" bytes, SHA256=" +
                 actual_hex.substr(0, 16) +
                 (info.expected_sha256.empty() ? L"...)" : L"... matched GitHub digest)"));
    return true;
}

// Picks a writable temporary download path (prefers next to self_exe for same-volume atomic rename).
inline std::wstring ChooseUpdateTempPath(const std::wstring& self_exe, const std::wstring& remote_tag) {
    std::wstring next_to_self = self_exe + L".new";
    HANDLE h = CreateFileW(next_to_self.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
        DeleteFileW(next_to_self.c_str());
        return next_to_self;
    }
    wchar_t tmp_dir[MAX_PATH] = {};
    DWORD n = GetTempPathW(_countof(tmp_dir), tmp_dir);
    std::wstring dir = (n > 0 && n < _countof(tmp_dir)) ? std::wstring(tmp_dir) : L".\\";
    std::wstring safe_tag = remote_tag.empty() ? L"latest" : remote_tag;
    for (wchar_t& c : safe_tag) {
        if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') ||
              (c >= L'A' && c <= L'Z') || c == L'.' || c == L'-' || c == L'_')) {
            c = L'_';
        }
    }
    return JoinPathW(dir, L"WACUP_Plugins_Setup_" + safe_tag + L".exe");
}

// Atomically swaps running `self_exe` -> `self_exe.old`, moves `verified_new_exe` -> `self_exe`,
// and launches the updated executable with `--cleanup-old`. Zero .bat/.cmd scripts required!
inline bool SwapSelfAndRelaunch(const std::wstring& self_exe, const std::wstring& verified_new_exe,
                                const std::wstring& extra_args, bool launch_new,
                                const LogCallback& log) {
    std::wstring old_exe = self_exe + L".old";
    DeleteFileW(old_exe.c_str());

    if (!MoveFileExW(self_exe.c_str(), old_exe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        if (log) log(L"Note: Cannot overwrite running location; launching updated installer directly.");
        if (launch_new) {
            ShellExecuteW(nullptr, L"open", verified_new_exe.c_str(),
                          extra_args.empty() ? nullptr : extra_args.c_str(), nullptr, SW_SHOWNORMAL);
        }
        return true;
    }

    if (!MoveFileExW(verified_new_exe.c_str(), self_exe.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
        // Roll back immediately so user never loses their installer
        MoveFileExW(old_exe.c_str(), self_exe.c_str(), MOVEFILE_REPLACE_EXISTING);
        if (log) log(L"ERROR: Failed to place new installer executable (rolled back).");
        return false;
    }

    if (log) log(L"Replaced " + self_exe + L" cleanly.");
    if (launch_new) {
        std::wstring args = L"--cleanup-old \"" + old_exe + L"\"";
        if (!extra_args.empty()) args += L" " + extra_args;
        ShellExecuteW(nullptr, L"open", self_exe.c_str(), args.c_str(), nullptr, SW_SHOWNORMAL);
    }
    return true;
}

// Removes a leftover `.old` executable left over from a self-update relaunch.
inline void CleanupOldExecutable(const std::wstring& old_path) {
    if (old_path.empty() || !x64loader::EndsWithInsensitiveW(old_path, L".old") || !FileExistsW(old_path)) {
        return;
    }
    for (int i = 0; i < 50; ++i) {
        if (DeleteFileW(old_path.c_str())) break;
        Sleep(100);
    }
}

}  // namespace wacup_setup
