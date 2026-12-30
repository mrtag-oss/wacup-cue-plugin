#pragma once

#include "guard_ops.h"
#include "version.h"

#include <windows.h>
#include <winhttp.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace wacup_setup {

constexpr wchar_t kUpdateRepoOwner[] = L"mrtag-oss";
constexpr wchar_t kUpdateRepoName[]  = L"wacup-cue-plugin";
constexpr wchar_t kUpdateAssetName[] = L"WACUP_Plugins_Setup.exe";

struct UpdateCancelToken {
    std::mutex mtx;
    std::atomic<bool> cancelled{false};
    std::vector<HINTERNET> active_reqs;

    void Cancel() {
        std::lock_guard<std::mutex> lock(mtx);
        cancelled.store(true, std::memory_order_release);
        for (HINTERNET h : active_reqs) {
            if (h) WinHttpCloseHandle(h);
        }
        active_reqs.clear();
    }

    bool AttachRequest(HINTERNET h) {
        std::lock_guard<std::mutex> lock(mtx);
        if (cancelled.load(std::memory_order_acquire)) {
            return false;
        }
        active_reqs.push_back(h);
        return true;
    }

    // Returns true if h was still attached (caller must close h); false if Cancel() already closed it.
    bool DetachRequest(HINTERNET h) {
        std::lock_guard<std::mutex> lock(mtx);
        auto it = std::find(active_reqs.begin(), active_reqs.end(), h);
        if (it == active_reqs.end()) {
            return false;
        }
        active_reqs.erase(it);
        return true;
    }
};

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
    const std::wstring repo_dl_prefix = std::wstring(L"https://github.com/") +
                                        kUpdateRepoOwner + L"/" + kUpdateRepoName +
                                        L"/releases/download/";
    return x64loader::StartsWithInsensitiveW(url, repo_dl_prefix.c_str()) ||
           x64loader::StartsWithInsensitiveW(url, L"https://objects.githubusercontent.com/") ||
           x64loader::StartsWithInsensitiveW(url, L"https://release-assets.githubusercontent.com/") ||
           x64loader::StartsWithInsensitiveW(url, L"https://github-releases.githubusercontent.com/");
}

// Finds the `[` opening an array value for a top-level (depth 1) JSON object key,
// skipping occurrences inside string literals or nested objects/arrays.
inline bool FindTopLevelJsonArray(const std::string& json, const char* key, size_t& out_arr_start) {
    int depth = 0;
    size_t p = 0;
    const size_t n = json.size();
    const size_t klen = std::strlen(key);
    while (p < n) {
        char c = json[p];
        if (c == '"') {
            size_t str_start = p + 1;
            ++p;
            while (p < n) {
                if (json[p] == '\\' && p + 1 < n) {
                    p += 2;
                    continue;
                }
                if (json[p] == '"') break;
                ++p;
            }
            if (p >= n) return false;
            size_t str_end = p;
            ++p;  // past closing quote
            if (depth == 1) {
                size_t q = p;
                while (q < n && (json[q] == ' ' || json[q] == '\t' || json[q] == '\r' || json[q] == '\n')) ++q;
                if (q < n && json[q] == ':') {
                    if (str_end - str_start == klen && json.compare(str_start, klen, key) == 0) {
                        ++q;
                        while (q < n && (json[q] == ' ' || json[q] == '\t' || json[q] == '\r' || json[q] == '\n')) ++q;
                        if (q < n && json[q] == '[') {
                            out_arr_start = q;
                            return true;
                        }
                    }
                }
            }
            continue;
        }
        if (c == '{' || c == '[') {
            ++depth;
        } else if (c == '}' || c == ']') {
            if (depth > 0) --depth;
        }
        ++p;
    }
    return false;
}

inline std::wstring CanonicalizePathW(const std::wstring& p) {
    if (p.empty()) return L"";
    wchar_t buf[4096] = {};
    DWORD n = GetFullPathNameW(p.c_str(), _countof(buf), buf, nullptr);
    if (n == 0 || n >= _countof(buf)) return L"";
    std::wstring out(buf, n);
    DWORD ln = GetLongPathNameW(out.c_str(), buf, _countof(buf));
    if (ln > 0 && ln < _countof(buf)) {
        out.assign(buf, ln);
    }
    for (wchar_t& ch : out) {
        if (ch == L'/') ch = L'\\';
    }
    return out;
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

    // Find the matching asset object inside top-level `"assets": [ ... ]` (depth 1, outside strings)
    size_t arr_start = std::string::npos;
    if (updater_detail::FindTopLevelJsonArray(json, "assets", arr_start)) {
        {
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
inline ReleaseUpdateInfo CheckGitHubLatestRelease(const std::wstring& current_tag = SETUP_VER_TAG_W,
                                                  UpdateCancelToken* cancel = nullptr) {
    ReleaseUpdateInfo info;
    info.current_tag = current_tag;

    if (cancel && cancel->cancelled.load(std::memory_order_acquire)) {
        info.error = L"Update check cancelled.";
        return info;
    }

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

    if (cancel && !cancel->AttachRequest(hReq)) {
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSession);
        info.error = L"Update check cancelled.";
        return info;
    }

    const wchar_t* hdrs = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
    BOOL ok = WinHttpSendRequest(hReq, hdrs, static_cast<DWORD>(-1),
                                 WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
              WinHttpReceiveResponse(hReq, nullptr);

    DWORD status = 0;
    DWORD status_sz = sizeof(status);
    uint64_t expected_cl = 0;
    if (ok) {
        WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_sz, WINHTTP_NO_HEADER_INDEX);
        wchar_t cl_buf[64] = {};
        DWORD cl_sz = sizeof(cl_buf);
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX,
                                cl_buf, &cl_sz, WINHTTP_NO_HEADER_INDEX) && cl_buf[0]) {
            expected_cl = _wcstoui64(cl_buf, nullptr, 10);
        }
    }

    std::string body;
    bool read_ok = false;
    if (ok && status == 200) {
        read_ok = true;
        char buf[8192];
        constexpr size_t kMaxJsonBytes = 512 * 1024;
        while (true) {
            if (cancel && cancel->cancelled.load(std::memory_order_acquire)) {
                read_ok = false;
                info.error = L"Update check cancelled.";
                break;
            }
            DWORD avail = 0;
            if (!WinHttpQueryDataAvailable(hReq, &avail)) {
                DWORD err = GetLastError();
                wchar_t eb[160];
                _snwprintf_s(eb, _countof(eb), _TRUNCATE,
                             L"Network read error from GitHub (WinHTTP %lu).", err);
                info.error = eb;
                read_ok = false;
                break;
            }
            if (avail == 0) break;
            if (body.size() >= kMaxJsonBytes) {
                info.error = L"GitHub release response exceeded maximum supported size.";
                read_ok = false;
                break;
            }
            DWORD max_left = static_cast<DWORD>(std::min<size_t>(sizeof(buf), kMaxJsonBytes - body.size()));
            DWORD to_read = std::min<DWORD>(avail, max_left);
            DWORD got = 0;
            if (!WinHttpReadData(hReq, buf, to_read, &got)) {
                DWORD err = GetLastError();
                wchar_t eb[160];
                _snwprintf_s(eb, _countof(eb), _TRUNCATE,
                             L"Truncated read from GitHub (WinHTTP %lu).", err);
                info.error = eb;
                read_ok = false;
                break;
            }
            if (got == 0) break;
            body.append(buf, got);
        }
        if (read_ok && expected_cl > 0 && static_cast<uint64_t>(body.size()) != expected_cl) {
            read_ok = false;
            info.error = L"Truncated response received from GitHub API.";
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

    bool close_req = cancel ? cancel->DetachRequest(hReq) : true;
    if (close_req) WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSession);

    if (read_ok && !body.empty()) {
        ParseGitHubReleaseJson(body, current_tag, info);
    } else if (read_ok && body.empty() && info.error.empty()) {
        info.error = L"Empty response received from GitHub API.";
    }
    return info;
}

// Downloads the new WACUP_Plugins_Setup.exe over HTTPS, verifies final redirect URL + size + PE header + SHA-256 digest.
inline bool DownloadAndVerifyUpdate(const ReleaseUpdateInfo& info, const std::wstring& dst_path,
                                    const LogCallback& log, const ProgressCallback& progress) {
    if (info.expected_sha256.size() != 64) {
        if (log) log(L"ERROR: Refused update without a verified SHA-256 digest from GitHub Releases.");
        return false;
    }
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

    // Re-validate final URL after any HTTP redirects before accepting response data
    if (ok) {
        DWORD final_url_bytes = 0;
        WinHttpQueryOption(hReq, WINHTTP_OPTION_URL, nullptr, &final_url_bytes);
        std::wstring final_url;
        if (final_url_bytes >= sizeof(wchar_t)) {
            final_url.resize(final_url_bytes / sizeof(wchar_t));
            if (WinHttpQueryOption(hReq, WINHTTP_OPTION_URL, &final_url[0], &final_url_bytes)) {
                while (!final_url.empty() && final_url.back() == L'\0') final_url.pop_back();
            } else {
                final_url.clear();
            }
        }
        if (final_url.empty() || !updater_detail::IsAllowedGitHubDownloadUrl(final_url)) {
            WinHttpCloseHandle(hReq);
            WinHttpCloseHandle(hConn);
            WinHttpCloseHandle(hSession);
            if (log) log(L"ERROR: Refused untrusted redirected download URL.");
            return false;
        }
    }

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

    auto slash = dst_path.find_last_of(L"\\/");
    if (slash != std::wstring::npos && slash > 2) {
        EnsureDirRecursiveW(dst_path.substr(0, slash));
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

    // Stream SHA-256 directly as bytes arrive while holding the exclusive write handle
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hhash = nullptr;
    std::vector<uint8_t> hash_obj;
    bool hash_ready = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0) {
        DWORD obj_len = 0, res_len = 0;
        if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&obj_len),
                              sizeof(obj_len), &res_len, 0) == 0 && obj_len > 0) {
            hash_obj.resize(obj_len);
            if (BCryptCreateHash(alg, &hhash, hash_obj.data(), obj_len, nullptr, 0, 0) == 0) {
                hash_ready = true;
            }
        }
    }
    if (!hash_ready) {
        if (hhash) BCryptDestroyHash(hhash);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
        CloseHandle(hf);
        DeleteFileW(dst_path.c_str());
        WinHttpCloseHandle(hReq);
        WinHttpCloseHandle(hConn);
        WinHttpCloseHandle(hSession);
        if (log) log(L"ERROR: Failed to initialize SHA-256 verifier.");
        return false;
    }

    uint64_t total_got = 0;
    bool io_ok = true;
    std::vector<uint8_t> pe_hdr;
    pe_hdr.reserve(0x100);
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
        if (BCryptHashData(hhash, buf.data(), got, 0) != 0) {
            io_ok = false;
            break;
        }
        if (pe_hdr.size() < 0x100) {
            size_t need = std::min<size_t>(0x100 - pe_hdr.size(), got);
            pe_hdr.insert(pe_hdr.end(), buf.data(), buf.data() + need);
        }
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

    uint8_t raw_hash[32] = {};
    bool hash_ok = io_ok && (BCryptFinishHash(hhash, raw_hash, 32, 0) == 0);
    BCryptDestroyHash(hhash);
    BCryptCloseAlgorithmProvider(alg, 0);
    FlushFileBuffers(hf);
    CloseHandle(hf);
    WinHttpCloseHandle(hReq);
    WinHttpCloseHandle(hConn);
    WinHttpCloseHandle(hSession);

    if (!io_ok || !hash_ok || total_got < 65536 || (info.asset_size > 0 && total_got != info.asset_size)) {
        DeleteFileW(dst_path.c_str());
        if (log) log(L"ERROR: Incomplete download (got " + std::to_wstring(total_got) + L" bytes).");
        return false;
    }

    if (pe_hdr.size() < 0x100 || pe_hdr[0] != 'M' || pe_hdr[1] != 'Z') {
        DeleteFileW(dst_path.c_str());
        if (log) log(L"ERROR: Downloaded file is not a valid Windows executable.");
        return false;
    }

    std::wstring actual_hex = PayloadBundle::BytesToHexUpper(raw_hash, 32);
    if (_wcsicmp(actual_hex.c_str(), info.expected_sha256.c_str()) != 0) {
        DeleteFileW(dst_path.c_str());
        if (log) log(L"ERROR: SHA-256 mismatch! Expected " + info.expected_sha256.substr(0, 16) +
                     L"... got " + actual_hex.substr(0, 16) + L"...");
        return false;
    }

    if (progress) progress(100);
    if (log) log(L"Verified download (" + std::to_wstring(total_got) + L" bytes, SHA256=" +
                 actual_hex.substr(0, 16) + L"... matched GitHub digest)");
    return true;
}

// Picks a safe temporary download path:
// When elevated, stages into `%ProgramData%\WACUP_PluginGuard\tmp\WACUP_Plugins_Setup_<tag>_<pid>.exe`
// to avoid user-writable TOCTOU; when non-admin (or fallback), stages next to `self_exe` or %TEMP%.
inline std::wstring ChooseUpdateTempPath(const std::wstring& self_exe, const std::wstring& remote_tag) {
    std::wstring safe_tag = remote_tag.empty() ? L"latest" : remote_tag;
    for (wchar_t& c : safe_tag) {
        if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'z') ||
              (c >= L'A' && c <= L'Z') || c == L'.' || c == L'-' || c == L'_')) {
            c = L'_';
        }
    }
    const std::wstring pid_str = std::to_wstring(GetCurrentProcessId());

    if (IsProcessElevated()) {
        std::wstring admin_tmp = JoinPathW(GetDefaultVaultRoot(), L"tmp");
        EnsureDirRecursiveW(admin_tmp);
        if (DirExistsW(admin_tmp)) {
            return JoinPathW(admin_tmp, L"WACUP_Plugins_Setup_" + safe_tag + L"_" + pid_str + L".exe");
        }
    }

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
    return JoinPathW(dir, L"WACUP_Plugins_Setup_" + safe_tag + L"_" + pid_str + L".exe");
}

// Atomically swaps running `self_exe` -> `self_exe.old`, moves `verified_new_exe` -> `self_exe`,
// and launches the updated executable with `--cleanup-old`. Zero .bat/.cmd scripts required!
inline bool SwapSelfAndRelaunch(const std::wstring& self_exe, const std::wstring& verified_new_exe,
                                const std::wstring& extra_args, bool launch_new,
                                const LogCallback& log) {
    std::wstring old_exe = self_exe + L".old";
    DeleteFileW(old_exe.c_str());

    if (!MoveFileExW(self_exe.c_str(), old_exe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        if (!launch_new) {
            if (log) log(L"ERROR: Failed to replace running installer executable.");
            return false;
        }
        if (log) log(L"Note: Cannot overwrite running location; launching updated installer directly.");
        HINSTANCE res = ShellExecuteW(nullptr, L"open", verified_new_exe.c_str(),
                                      extra_args.empty() ? nullptr : extra_args.c_str(),
                                      nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(res) <= 32) {
            if (log) log(L"ERROR: Failed to launch updated installer executable.");
            return false;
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
        HINSTANCE res = ShellExecuteW(nullptr, L"open", self_exe.c_str(), args.c_str(),
                                      nullptr, SW_SHOWNORMAL);
        if (reinterpret_cast<INT_PTR>(res) <= 32) {
            if (log) log(L"ERROR: Updated installer placed, but relaunch failed.");
            return false;
        }
    }
    return true;
}

// Removes a leftover `.old` executable left over from a self-update relaunch.
// Strictly restricted to the canonical path matching `self_exe + L".old"`.
inline void CleanupOldExecutable(const std::wstring& self_exe,
                                 const std::wstring& requested_old_path = L"") {
    if (self_exe.empty()) return;
    std::wstring expected = updater_detail::CanonicalizePathW(self_exe + L".old");
    if (expected.empty()) return;
    if (!requested_old_path.empty()) {
        std::wstring req = updater_detail::CanonicalizePathW(requested_old_path);
        if (req.empty() || _wcsicmp(req.c_str(), expected.c_str()) != 0) {
            return;
        }
    }
    DWORD attrs = GetFileAttributesW(expected.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 ||
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        return;
    }
    for (int i = 0; i < 50; ++i) {
        if (DeleteFileW(expected.c_str())) break;
        Sleep(100);
    }
}

}  // namespace wacup_setup
