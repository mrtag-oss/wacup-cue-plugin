#include "nde_query.h"
#include "ndestring.h"

#include "../third_party/sqlite/sqlite3.h"

#include <windows.h>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <cwctype>

namespace nde_sqlite {

std::string WideToUtf8(const wchar_t* s, size_t len) {
    if (!s || len == 0) return "";
    int needed = WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return "";
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s, static_cast<int>(len), &out[0], needed, nullptr, nullptr);
    return out;
}

std::string WideToUtf8(const std::wstring& s) {
    return WideToUtf8(s.data(), s.size());
}

std::wstring Utf8ToWide(const char* s, int len) {
    if (!s) return L"";
    if (len < 0) len = static_cast<int>(std::strlen(s));
    if (len == 0) return L"";
    int needed = MultiByteToWideChar(CP_UTF8, 0, s, len, nullptr, 0);
    if (needed <= 0) return L"";
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s, len, &out[0], needed);
    return out;
}

namespace {

std::wstring ToLowerW(const std::wstring& s) {
    if (s.empty()) return L"";
    int needed = LCMapStringW(LOCALE_INVARIANT, LCMAP_LOWERCASE,
                              s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (needed > 0) {
        std::wstring out(static_cast<size_t>(needed), L'\0');
        LCMapStringW(LOCALE_INVARIANT, LCMAP_LOWERCASE,
                     s.c_str(), static_cast<int>(s.size()), &out[0], needed);
        return out;
    }
    std::wstring out = s;
    CharLowerBuffW(&out[0], static_cast<DWORD>(out.size()));
    return out;
}

bool EqualsNoCaseW(const std::wstring& a, const wchar_t* b) {
    if (!b) return false;
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()), b, -1, TRUE) == CSTR_EQUAL;
}

bool EqualsNoCaseW(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()),
                                b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

// Fast ASCII-only check to avoid UTF-8 -> UTF-16 roundtrip when both strings are pure ASCII
bool IsAllAscii(const char* p, int len) {
    for (int i = 0; i < len; ++i) {
        if (static_cast<unsigned char>(p[i]) >= 0x80) return false;
    }
    return true;
}

int NdeNoCaseCollation(void*, int len1, const void* p1, int len2, const void* p2) {
    const char* s1 = static_cast<const char*>(p1);
    const char* s2 = static_cast<const char*>(p2);
    if (IsAllAscii(s1, len1) && IsAllAscii(s2, len2)) {
        int m = std::min(len1, len2);
        for (int i = 0; i < m; ++i) {
            unsigned char c1 = static_cast<unsigned char>(s1[i]);
            unsigned char c2 = static_cast<unsigned char>(s2[i]);
            // Fold ASCII to UPPERCASE to match Windows CompareStringOrdinal(..., TRUE) and preserve strict weak ordering
            if (c1 >= 'a' && c1 <= 'z') c1 = static_cast<unsigned char>(c1 - ('a' - 'A'));
            if (c2 >= 'a' && c2 <= 'z') c2 = static_cast<unsigned char>(c2 - ('a' - 'A'));
            if (c1 != c2) return (c1 < c2) ? -1 : 1;
        }
        return (len1 < len2) ? -1 : ((len1 > len2) ? 1 : 0);
    }
    std::wstring w1 = Utf8ToWide(s1, len1);
    std::wstring w2 = Utf8ToWide(s2, len2);
    int cmp = CompareStringOrdinal(w1.c_str(), static_cast<int>(w1.size()),
                                   w2.c_str(), static_cast<int>(w2.size()), TRUE);
    if (cmp == CSTR_LESS_THAN) return -1;
    if (cmp == CSTR_GREATER_THAN) return 1;
    return 0;
}

std::wstring NormalizeForLike(const std::wstring& src, bool is_filename) {
    std::wstring s = ToLowerW(src);
    if (is_filename) {
        for (wchar_t& ch : s) {
            if (ch == L'/') ch = L'\\';
        }
        return s;
    }
    // Trim leading whitespace
    size_t pos = 0;
    while (pos < s.size() && std::iswspace(s[pos])) ++pos;
    if (pos > 0) s.erase(0, pos);
    // Strip leading "the " (Winamp NDE LIKE/BEGINSLIKE semantics)
    if (s.size() >= 4 && s[0] == L't' && s[1] == L'h' && s[2] == L'e' && std::iswspace(s[3])) {
        s.erase(0, 4);
        pos = 0;
        while (pos < s.size() && std::iswspace(s[pos])) ++pos;
        if (pos > 0) s.erase(0, pos);
    }
    while (!s.empty() && std::iswspace(s.back())) s.pop_back();
    return s;
}

void SqlFuncNdeHas(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    if (argc != 2 || sqlite3_value_type(argv[0]) == SQLITE_NULL || sqlite3_value_type(argv[1]) == SQLITE_NULL) {
        sqlite3_result_int(ctx, 0);
        return;
    }
    const char* h = reinterpret_cast<const char*>(sqlite3_value_text(argv[0]));
    int hlen = sqlite3_value_bytes(argv[0]);
    const char* n = reinterpret_cast<const char*>(sqlite3_value_text(argv[1]));
    int nlen = sqlite3_value_bytes(argv[1]);
    if (!h || !n) {
        sqlite3_result_int(ctx, 0);
        return;
    }
    if (nlen == 0) {
        sqlite3_result_int(ctx, 1);
        return;
    }
    if (IsAllAscii(h, hlen) && IsAllAscii(n, nlen)) {
        if (nlen > hlen) {
            sqlite3_result_int(ctx, 0);
            return;
        }
        for (int i = 0; i <= hlen - nlen; ++i) {
            int j = 0;
            for (; j < nlen; ++j) {
                unsigned char a = static_cast<unsigned char>(h[i + j]);
                unsigned char b = static_cast<unsigned char>(n[j]);
                if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a + ('a' - 'A'));
                if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b + ('a' - 'A'));
                if (a != b) break;
            }
            if (j == nlen) {
                sqlite3_result_int(ctx, 1);
                return;
            }
        }
        sqlite3_result_int(ctx, 0);
        return;
    }
    std::wstring wh = ToLowerW(Utf8ToWide(h, hlen));
    std::wstring wn = ToLowerW(Utf8ToWide(n, nlen));
    sqlite3_result_int(ctx, wh.find(wn) != std::wstring::npos ? 1 : 0);
}

void SqlFuncNdeBegins(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    if (argc != 2 || sqlite3_value_type(argv[0]) == SQLITE_NULL || sqlite3_value_type(argv[1]) == SQLITE_NULL) {
        sqlite3_result_int(ctx, 0);
        return;
    }
    const char* h = reinterpret_cast<const char*>(sqlite3_value_text(argv[0]));
    int hlen = sqlite3_value_bytes(argv[0]);
    const char* n = reinterpret_cast<const char*>(sqlite3_value_text(argv[1]));
    int nlen = sqlite3_value_bytes(argv[1]);
    if (!h || !n) {
        sqlite3_result_int(ctx, 0);
        return;
    }
    if (nlen == 0) {
        sqlite3_result_int(ctx, 1);
        return;
    }
    if (IsAllAscii(h, hlen) && IsAllAscii(n, nlen)) {
        if (nlen > hlen) {
            sqlite3_result_int(ctx, 0);
            return;
        }
        for (int j = 0; j < nlen; ++j) {
            unsigned char a = static_cast<unsigned char>(h[j]);
            unsigned char b = static_cast<unsigned char>(n[j]);
            if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a + ('a' - 'A'));
            if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b + ('a' - 'A'));
            if (a != b) {
                sqlite3_result_int(ctx, 0);
                return;
            }
        }
        sqlite3_result_int(ctx, 1);
        return;
    }
    std::wstring wh = ToLowerW(Utf8ToWide(h, hlen));
    std::wstring wn = ToLowerW(Utf8ToWide(n, nlen));
    sqlite3_result_int(ctx, (wh.size() >= wn.size() && wh.compare(0, wn.size(), wn) == 0) ? 1 : 0);
}

void SqlFuncNdeEnds(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    if (argc != 2 || sqlite3_value_type(argv[0]) == SQLITE_NULL || sqlite3_value_type(argv[1]) == SQLITE_NULL) {
        sqlite3_result_int(ctx, 0);
        return;
    }
    const char* h = reinterpret_cast<const char*>(sqlite3_value_text(argv[0]));
    int hlen = sqlite3_value_bytes(argv[0]);
    const char* n = reinterpret_cast<const char*>(sqlite3_value_text(argv[1]));
    int nlen = sqlite3_value_bytes(argv[1]);
    if (!h || !n) {
        sqlite3_result_int(ctx, 0);
        return;
    }
    if (nlen == 0) {
        sqlite3_result_int(ctx, 1);
        return;
    }
    if (IsAllAscii(h, hlen) && IsAllAscii(n, nlen)) {
        if (nlen > hlen) {
            sqlite3_result_int(ctx, 0);
            return;
        }
        int off = hlen - nlen;
        for (int j = 0; j < nlen; ++j) {
            unsigned char a = static_cast<unsigned char>(h[off + j]);
            unsigned char b = static_cast<unsigned char>(n[j]);
            if (a >= 'A' && a <= 'Z') a = static_cast<unsigned char>(a + ('a' - 'A'));
            if (b >= 'A' && b <= 'Z') b = static_cast<unsigned char>(b + ('a' - 'A'));
            if (a != b) {
                sqlite3_result_int(ctx, 0);
                return;
            }
        }
        sqlite3_result_int(ctx, 1);
        return;
    }
    std::wstring wh = ToLowerW(Utf8ToWide(h, hlen));
    std::wstring wn = ToLowerW(Utf8ToWide(n, nlen));
    sqlite3_result_int(ctx, (wh.size() >= wn.size() &&
                             wh.compare(wh.size() - wn.size(), wn.size(), wn) == 0) ? 1 : 0);
}

void SqlFuncNdeLike(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    if (argc != 3 || sqlite3_value_type(argv[0]) == SQLITE_NULL || sqlite3_value_type(argv[1]) == SQLITE_NULL) {
        sqlite3_result_int(ctx, 0);
        return;
    }
    const char* h = reinterpret_cast<const char*>(sqlite3_value_text(argv[0]));
    int hlen = sqlite3_value_bytes(argv[0]);
    const char* n = reinterpret_cast<const char*>(sqlite3_value_text(argv[1]));
    int nlen = sqlite3_value_bytes(argv[1]);
    bool is_fn = sqlite3_value_int(argv[2]) != 0;
    std::wstring wh = NormalizeForLike(Utf8ToWide(h, hlen), is_fn);
    std::wstring wn = NormalizeForLike(Utf8ToWide(n, nlen), is_fn);
    sqlite3_result_int(ctx, (wh == wn) ? 1 : 0);
}

void SqlFuncNdeBeginsLike(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    if (argc != 3 || sqlite3_value_type(argv[0]) == SQLITE_NULL || sqlite3_value_type(argv[1]) == SQLITE_NULL) {
        sqlite3_result_int(ctx, 0);
        return;
    }
    const char* h = reinterpret_cast<const char*>(sqlite3_value_text(argv[0]));
    int hlen = sqlite3_value_bytes(argv[0]);
    const char* n = reinterpret_cast<const char*>(sqlite3_value_text(argv[1]));
    int nlen = sqlite3_value_bytes(argv[1]);
    bool is_fn = sqlite3_value_int(argv[2]) != 0;
    std::wstring wh = NormalizeForLike(Utf8ToWide(h, hlen), is_fn);
    std::wstring wn = NormalizeForLike(Utf8ToWide(n, nlen), is_fn);
    sqlite3_result_int(ctx, (wh.size() >= wn.size() && wh.compare(0, wn.size(), wn) == 0) ? 1 : 0);
}

void SqlFuncNdeExt(sqlite3_context* ctx, int argc, sqlite3_value** argv) {
    if (argc != 1 || sqlite3_value_type(argv[0]) == SQLITE_NULL) {
        sqlite3_result_text(ctx, "", 0, SQLITE_STATIC);
        return;
    }
    const char* fn = reinterpret_cast<const char*>(sqlite3_value_text(argv[0]));
    int len = sqlite3_value_bytes(argv[0]);
    if (!fn || len <= 0) {
        sqlite3_result_text(ctx, "", 0, SQLITE_STATIC);
        return;
    }
    int last_dot = -1;
    int last_sep = -1;
    for (int i = len - 1; i >= 0; --i) {
        if (fn[i] == '\\' || fn[i] == '/') {
            last_sep = i;
            break;
        }
        if (fn[i] == '.' && last_dot < 0) {
            last_dot = i;
        }
    }
    if (last_dot > last_sep && last_dot + 1 < len) {
        sqlite3_result_text(ctx, fn + last_dot + 1, len - last_dot - 1, SQLITE_TRANSIENT);
    } else {
        sqlite3_result_text(ctx, "", 0, SQLITE_STATIC);
    }
}

// --- NDE Relative & Absolute Date/Time Parser ---

int ParseMonthName(const std::wstring& tok) {
    static const wchar_t* kMonths[12] = {
        L"jan", L"feb", L"mar", L"apr", L"may", L"jun",
        L"jul", L"aug", L"sep", L"oct", L"nov", L"dec"
    };
    if (tok.size() < 3) return -1;
    std::wstring p = tok.substr(0, 3);
    for (int i = 0; i < 12; ++i) {
        if (p == kMonths[i]) return i; // 0..11
    }
    return -1;
}

int ParseWeekdayName(const std::wstring& tok) {
    static const wchar_t* kDays[7] = {
        L"sun", L"mon", L"tue", L"wed", L"thu", L"fri", L"sat"
    };
    if (tok.size() < 3) return -1;
    std::wstring p = tok.substr(0, 3);
    for (int i = 0; i < 7; ++i) {
        if (p == kDays[i]) return i; // 0=Sun..6=Sat
    }
    return -1;
}

bool TryParseInt64Strict(const std::wstring& s, int64_t& out) {
    if (s.empty()) return false;
    const wchar_t* p = s.c_str();
    while (*p && std::iswspace(*p)) ++p;
    if (!*p) return false;
    errno = 0;
    wchar_t* end = nullptr;
    long long v = std::wcstoll(p, &end, 10);
    if (end == p || errno == ERANGE) return false;
    while (*end && std::iswspace(*end)) ++end;
    if (*end != L'\0') return false;
    out = static_cast<int64_t>(v);
    return true;
}

bool TryParseLengthSeconds(const std::wstring& s, int64_t& out_sec) {
    int64_t plain = 0;
    if (TryParseInt64Strict(s, plain)) {
        out_sec = plain;
        return true;
    }
    // Parse MM:SS or HH:MM:SS
    std::vector<int64_t> parts;
    size_t pos = 0;
    while (pos < s.size()) {
        size_t col = s.find(L':', pos);
        std::wstring seg = (col == std::wstring::npos) ? s.substr(pos) : s.substr(pos, col - pos);
        int64_t v = 0;
        if (!TryParseInt64Strict(seg, v) || v < 0) return false;
        parts.push_back(v);
        if (col == std::wstring::npos) break;
        pos = col + 1;
    }
    if (parts.size() == 2) {
        if (parts[0] > INT64_MAX / 60 || parts[1] > INT64_MAX - parts[0] * 60) return false;
        out_sec = parts[0] * 60 + parts[1];
        return true;
    }
    if (parts.size() == 3) {
        if (parts[0] > INT64_MAX / 3600) return false;
        int64_t hsec = parts[0] * 3600;
        if (parts[1] > (INT64_MAX - hsec) / 60) return false;
        int64_t hmsec = hsec + parts[1] * 60;
        if (parts[2] > INT64_MAX - hmsec) return false;
        out_sec = hmsec + parts[2];
        return true;
    }
    return false;
}

// --- NDE Query Tokenizer & Recursive Descent Parser ---

enum class TokKind {
    End,
    LParen,
    RParen,
    Not,       // ! or NOT
    And,       // & or && or AND
    Or,        // | or || or OR
    Eq,        // = or == or IS
    Neq,       // != or <> or ISNOT
    Lt,        // <
    Le,        // <=
    Gt,        // >
    Ge,        // >=
    Has,       // HAS
    NotHas,    // NOTHAS
    Begins,    // BEGINS
    Ends,      // ENDS
    Like,      // LIKE
    BeginsLike,// BEGINSLIKE
    IsEmpty,   // ISEMPTY
    IsNotEmpty,// ISNOTEMPTY
    String,    // "..."
    Bracket,   // [...]
    Word       // bare identifier or value
};

struct Token {
    TokKind kind = TokKind::End;
    std::wstring text;
    bool quoted = false;
};

bool IsBinaryOp(TokKind k) {
    switch (k) {
    case TokKind::Eq:
    case TokKind::Neq:
    case TokKind::Lt:
    case TokKind::Le:
    case TokKind::Gt:
    case TokKind::Ge:
    case TokKind::Has:
    case TokKind::NotHas:
    case TokKind::Begins:
    case TokKind::Ends:
    case TokKind::Like:
    case TokKind::BeginsLike:
        return true;
    default:
        return false;
    }
}

bool IsUnaryFieldOp(TokKind k) {
    return k == TokKind::IsEmpty || k == TokKind::IsNotEmpty;
}

TokKind ClassifyKeyword(const std::wstring& w) {
    if (EqualsNoCaseW(w, L"AND")) return TokKind::And;
    if (EqualsNoCaseW(w, L"OR")) return TokKind::Or;
    if (EqualsNoCaseW(w, L"NOT")) return TokKind::Not;
    if (EqualsNoCaseW(w, L"IS")) return TokKind::Eq;
    if (EqualsNoCaseW(w, L"ISNOT")) return TokKind::Neq;
    if (EqualsNoCaseW(w, L"HAS")) return TokKind::Has;
    if (EqualsNoCaseW(w, L"NOTHAS")) return TokKind::NotHas;
    if (EqualsNoCaseW(w, L"BEGINS")) return TokKind::Begins;
    if (EqualsNoCaseW(w, L"ENDS")) return TokKind::Ends;
    if (EqualsNoCaseW(w, L"LIKE")) return TokKind::Like;
    if (EqualsNoCaseW(w, L"BEGINSLIKE")) return TokKind::BeginsLike;
    if (EqualsNoCaseW(w, L"ISEMPTY")) return TokKind::IsEmpty;
    if (EqualsNoCaseW(w, L"ISNOTEMPTY")) return TokKind::IsNotEmpty;
    return TokKind::Word;
}

int HexValW(wchar_t ch) {
    if (ch >= L'0' && ch <= L'9') return ch - L'0';
    if (ch >= L'a' && ch <= L'f') return 10 + (ch - L'a');
    if (ch >= L'A' && ch <= L'F') return 10 + (ch - L'A');
    return -1;
}

// Mirrors Winamp/WACUP NDE Query_Unescape:
// Decodes consecutive %XX UTF-8 hex escapes (e.g. %27 -> ', %22 -> ", %25 -> %, %5B -> [, %5D -> ],
// plus multi-byte UTF-8 sequences) and %% -> % inside NDE query tokens, while preserving lone
// literal % characters (e.g. "100% Pure") verbatim.
std::wstring UnescapeNdeQueryToken(const std::wstring& raw) {
    if (raw.find(L'%') == std::wstring::npos) {
        return raw;
    }
    std::wstring out;
    out.reserve(raw.size());
    size_t i = 0;
    const size_t n = raw.size();
    while (i < n) {
        if (raw[i] != L'%') {
            out.push_back(raw[i++]);
            continue;
        }
        std::string bytes;
        bool trailing_literal_percent = false;
        while (i < n && raw[i] == L'%') {
            if (i + 2 < n) {
                int hi = HexValW(raw[i + 1]);
                int lo = HexValW(raw[i + 2]);
                if (hi >= 0 && lo >= 0) {
                    bytes.push_back(static_cast<char>((hi << 4) | lo));
                    i += 3;
                    continue;
                }
            }
            if (i + 1 < n && raw[i + 1] == L'%') {
                bytes.push_back('%');
                i += 2;
                continue;
            }
            trailing_literal_percent = true;
            break;
        }
        if (!bytes.empty()) {
            out += Utf8ToWide(bytes.data(), static_cast<int>(bytes.size()));
        }
        if (trailing_literal_percent && i < n) {
            out.push_back(raw[i++]);
        }
    }
    return out;
}

bool TokenizeNdeQuery(const wchar_t* q, std::vector<Token>& out) {
    out.clear();
    if (!q) return true;

    const wchar_t* p = q;
    while (*p) {
        while (*p && std::iswspace(*p)) ++p;
        if (!*p) break;

        wchar_t ch = *p;
        if (ch == L'(') {
            out.push_back({TokKind::LParen, L"(", false});
            ++p;
            continue;
        }
        if (ch == L')') {
            out.push_back({TokKind::RParen, L")", false});
            ++p;
            continue;
        }
        if (ch == L'&') {
            ++p;
            if (*p == L'&') ++p;
            out.push_back({TokKind::And, L"&", false});
            continue;
        }
        if (ch == L'|') {
            ++p;
            if (*p == L'|') ++p;
            out.push_back({TokKind::Or, L"|", false});
            continue;
        }
        if (ch == L'!') {
            ++p;
            if (*p == L'=') {
                ++p;
                out.push_back({TokKind::Neq, L"!=", false});
            } else {
                out.push_back({TokKind::Not, L"!", false});
            }
            continue;
        }
        if (ch == L'=') {
            ++p;
            if (*p == L'=') ++p;
            out.push_back({TokKind::Eq, L"=", false});
            continue;
        }
        if (ch == L'<') {
            ++p;
            if (*p == L'=') {
                ++p;
                out.push_back({TokKind::Le, L"<=", false});
            } else if (*p == L'>') {
                ++p;
                out.push_back({TokKind::Neq, L"<>", false});
            } else {
                out.push_back({TokKind::Lt, L"<", false});
            }
            continue;
        }
        if (ch == L'>') {
            ++p;
            if (*p == L'=') {
                ++p;
                out.push_back({TokKind::Ge, L">=", false});
            } else {
                out.push_back({TokKind::Gt, L">", false});
            }
            continue;
        }
        if (ch == L'"') {
            ++p;
            const wchar_t* start = p;
            // Winamp/WACUP NDE strings do NOT use backslash escaping so Windows folder paths
            // like (filename BEGINSLIKE "C:\Music\") terminate cleanly at the closing quote.
            // Special characters are percent-encoded by ml_ll (e.g. %27, %22, %25, %5B, %5D).
            while (*p && *p != L'"') {
                ++p;
            }
            if (*p != L'"') return false; // unclosed double-quoted string literal
            std::wstring val(start, static_cast<size_t>(p - start));
            ++p;
            out.push_back({TokKind::String, UnescapeNdeQueryToken(val), true});
            continue;
        }
        if (ch == L'\'') {
            // Single quotes may wrap a literal ('Pink Floyd'), OR start a bare word ('93, '90s).
            // Only treat as a quoted string if a matching closing quote appears before any
            // unbalanced ')' and is followed by end-of-input, whitespace, or a query delimiter
            // (so `(album HAS '93) AND (artist HAS O'Connor)` does not merge across clauses).
            const wchar_t* scan = p + 1;
            int paren_depth = 0;
            const wchar_t* close_q = nullptr;
            while (*scan) {
                if (*scan == L'(') {
                    ++paren_depth;
                } else if (*scan == L')') {
                    if (paren_depth == 0) break;
                    --paren_depth;
                } else if (*scan == L'\'') {
                    wchar_t nxt = scan[1];
                    if (nxt == 0 || std::iswspace(nxt) || nxt == L')' || nxt == L'&' ||
                        nxt == L'|' || nxt == L'!' || nxt == L'=' || nxt == L'<' || nxt == L'>') {
                        close_q = scan;
                        break;
                    }
                }
                ++scan;
            }
            if (close_q) {
                std::wstring val(p + 1, static_cast<size_t>(close_q - (p + 1)));
                p = close_q + 1;
                out.push_back({TokKind::String, UnescapeNdeQueryToken(val), true});
                continue;
            }
            // Fall through to bare word for lone leading apostrophe (e.g. album HAS '93)
        }
        if (ch == L'[') {
            ++p;
            std::wstring val;
            while (*p && *p != L']') {
                val.push_back(*p++);
            }
            if (*p != L']') return false; // unclosed bracket
            ++p;
            out.push_back({TokKind::Bracket, val, false});
            continue;
        }

        // Bare word / value token (stops at whitespace or operator delimiters;
        // apostrophes are valid inside bare words like O'Connor, Ain't, '90s).
        std::wstring word;
        while (*p && !std::iswspace(*p) &&
               *p != L'(' && *p != L')' && *p != L'&' && *p != L'|' &&
               *p != L'!' && *p != L'=' && *p != L'<' && *p != L'>' &&
               *p != L'"' && *p != L'[' && *p != L']') {
            word.push_back(*p++);
        }
        if (word.empty()) return false;
        TokKind k = ClassifyKeyword(word);
        if (k == TokKind::Word) {
            word = UnescapeNdeQueryToken(word);
        }
        out.push_back({k, word, false});
    }

    out.push_back({TokKind::End, L"", false});
    return true;
}

class QueryCompiler {
public:
    QueryCompiler(const std::vector<Token>& toks,
                  const std::vector<ColumnDef>& cols,
                  CompiledQuery& out)
        : toks_(toks), cols_(cols), out_(out) {}

    bool ParseAll() {
        if (Peek().kind == TokKind::End) {
            out_.where_sql.clear();
            out_.valid = true;
            return true;
        }
        std::string expr;
        if (!ParseOr(expr)) {
            out_.valid = false;
            return false;
        }
        if (Peek().kind != TokKind::End) {
            out_.valid = false;
            return false;
        }
        out_.where_sql = expr;
        out_.valid = true;
        return true;
    }

private:
    static constexpr int kMaxParseDepth = 128;

    const std::vector<Token>& toks_;
    const std::vector<ColumnDef>& cols_;
    CompiledQuery& out_;
    size_t pos_ = 0;
    int depth_ = 0;

    const Token& Peek(size_t offset = 0) const {
        size_t idx = pos_ + offset;
        if (idx >= toks_.size()) return toks_.back();
        return toks_[idx];
    }

    const Token& Consume() {
        const Token& t = Peek();
        if (pos_ + 1 < toks_.size()) ++pos_;
        return t;
    }

    const ColumnDef* FindColumnByName(const std::wstring& name) const {
        for (const auto& c : cols_) {
            if (EqualsNoCaseW(c.name, name)) return &c;
        }
        return nullptr;
    }

    const ColumnDef* FindFilenameColumn() const {
        for (const auto& c : cols_) {
            if (EqualsNoCaseW(c.name, L"filename") || c.type == FIELD_FILENAME) return &c;
        }
        return nullptr;
    }

    void AddTextParam(const std::wstring& ws) {
        SqlBindParam p;
        p.kind = SqlBindParam::Kind::Text;
        p.text = WideToUtf8(ws);
        out_.params.push_back(std::move(p));
    }

    void AddIntParam(int64_t v) {
        SqlBindParam p;
        p.kind = SqlBindParam::Kind::Int64;
        p.i64 = v;
        out_.params.push_back(std::move(p));
    }

    bool ParseOr(std::string& sql) {
        if (!ParseAnd(sql)) return false;
        while (Peek().kind == TokKind::Or) {
            Consume();
            std::string rhs;
            if (!ParseAnd(rhs)) return false;
            sql = "(" + sql + " OR " + rhs + ")";
        }
        return true;
    }

    bool ParseAnd(std::string& sql) {
        if (!ParseNot(sql)) return false;
        while (Peek().kind == TokKind::And) {
            Consume();
            std::string rhs;
            if (!ParseNot(rhs)) return false;
            sql = "(" + sql + " AND " + rhs + ")";
        }
        return true;
    }

    bool ParseNot(std::string& sql) {
        if (Peek().kind == TokKind::Not) {
            if (depth_ >= kMaxParseDepth) {
                out_.valid = false;
                return false;
            }
            ++depth_;
            Consume();
            std::string inner;
            bool ok = ParseNot(inner);
            --depth_;
            if (!ok) return false;
            sql = "(NOT COALESCE((" + inner + "), 0))";
            return true;
        }
        return ParsePrimary(sql);
    }

    bool ParsePrimary(std::string& sql) {
        if (Peek().kind == TokKind::LParen) {
            if (depth_ >= kMaxParseDepth) {
                out_.valid = false;
                return false;
            }
            ++depth_;
            Consume();
            bool ok = ParseOr(sql);
            --depth_;
            if (!ok) return false;
            if (Peek().kind != TokKind::RParen) return false;
            Consume();
            sql = "(" + sql + ")";
            return true;
        }
        return ParseComparison(sql);
    }

    bool ParseComparison(std::string& sql) {
        // Expect field name (Word or even a keyword accidentally used as a column name if followed by an op)
        const Token& field_tok = Peek();
        if (field_tok.kind == TokKind::End || field_tok.kind == TokKind::LParen ||
            field_tok.kind == TokKind::RParen || field_tok.kind == TokKind::Bracket) {
            return false;
        }

        std::wstring col_name = field_tok.text;
        Consume();

        bool is_virtual_ext = false;
        const ColumnDef* col = FindColumnByName(col_name);
        if (!col && EqualsNoCaseW(col_name, L"extension")) {
            col = FindFilenameColumn();
            if (col) is_virtual_ext = true;
        }

        const Token& op_tok = Peek();
        if (!IsUnaryFieldOp(op_tok.kind) && !IsBinaryOp(op_tok.kind)) {
            return false;
        }
        Consume();

        std::wstring val_str;
        bool val_is_bracket = false;
        if (IsBinaryOp(op_tok.kind)) {
            const Token& vt = Peek();
            if (vt.kind == TokKind::End || vt.kind == TokKind::RParen || vt.kind == TokKind::LParen) {
                return false;
            }
            if (!vt.quoted && (IsBinaryOp(vt.kind) || IsUnaryFieldOp(vt.kind) ||
                               vt.kind == TokKind::Not || vt.kind == TokKind::And || vt.kind == TokKind::Or)) {
                // Allow bare English keyword words as RHS values (e.g. `title HAS not`, `artist HAS like`,
                // `title HAS is`, `title HAS and`) when followed by end/paren/combinator, while rejecting
                // symbolic operators or missing operands (`artist = =`, `artist = !`, `artist = & title = foo`).
                const bool is_word_kw = !vt.text.empty() && std::iswalpha(vt.text[0]) != 0;
                TokKind next_k = Peek(1).kind;
                if (!is_word_kw ||
                    (next_k != TokKind::End && next_k != TokKind::RParen &&
                     next_k != TokKind::And && next_k != TokKind::Or)) {
                    return false;
                }
            }
            val_str = vt.text;
            val_is_bracket = (vt.kind == TokKind::Bracket);
            Consume();

            // Support $year variable in NDE queries
            if (!vt.quoted && EqualsNoCaseW(val_str, L"$year")) {
                SYSTEMTIME st = {};
                GetLocalTime(&st);
                wchar_t ybuf[16];
                swprintf(ybuf, 16, L"%u", static_cast<unsigned>(st.wYear));
                val_str = ybuf;
            }
        }

        // Unknown column name: follow NDE behavior (returns 0 / false for match ops, true for ISEMPTY/NOTHAS/!=)
        if (!col) {
            if (op_tok.kind == TokKind::IsEmpty || op_tok.kind == TokKind::NotHas ||
                (op_tok.kind == TokKind::Neq && !val_str.empty()) ||
                (op_tok.kind == TokKind::Eq && val_str.empty())) {
                sql = "1";
            } else {
                sql = "0";
            }
            return true;
        }

        const std::string expr = is_virtual_ext ? ("nde_ext(" + col->sql_col + ")") : col->sql_col;
        const uint8_t ftype = is_virtual_ext ? FIELD_STRING : col->type;
        const bool is_string = (ftype == FIELD_STRING || ftype == FIELD_FILENAME);
        const bool is_filename = (ftype == FIELD_FILENAME);

        if (op_tok.kind == TokKind::IsEmpty) {
            if (is_string) {
                sql = "(" + expr + " IS NULL OR " + expr + " = '')";
            } else {
                sql = "(" + expr + " IS NULL)";
            }
            return true;
        }
        if (op_tok.kind == TokKind::IsNotEmpty) {
            if (is_string) {
                sql = "(" + expr + " IS NOT NULL AND " + expr + " != '')";
            } else {
                sql = "(" + expr + " IS NOT NULL)";
            }
            return true;
        }

        if (is_string) {
            switch (op_tok.kind) {
            case TokKind::Eq:
                if (val_str.empty()) {
                    sql = "(" + expr + " IS NULL OR " + expr + " = '')";
                } else {
                    bool ascii = true;
                    for (wchar_t ch : val_str) {
                        if (static_cast<uint16_t>(ch) >= 0x80) { ascii = false; break; }
                    }
                    sql = "(" + expr + " IS NOT NULL AND " + expr +
                          (ascii ? " = ? COLLATE NOCASE)" : " = ? COLLATE NDE_NOCASE)");
                    AddTextParam(val_str);
                }
                return true;
            case TokKind::Neq:
                if (val_str.empty()) {
                    sql = "(" + expr + " IS NOT NULL AND " + expr + " != '')";
                } else {
                    sql = "(" + expr + " IS NULL OR " + expr + " != ? COLLATE NDE_NOCASE)";
                    AddTextParam(val_str);
                }
                return true;
            case TokKind::Lt:
                sql = "(" + expr + " IS NOT NULL AND " + expr + " < ? COLLATE NDE_NOCASE)";
                AddTextParam(val_str);
                return true;
            case TokKind::Le:
                sql = "(" + expr + " IS NOT NULL AND " + expr + " <= ? COLLATE NDE_NOCASE)";
                AddTextParam(val_str);
                return true;
            case TokKind::Gt:
                sql = "(" + expr + " IS NOT NULL AND " + expr + " > ? COLLATE NDE_NOCASE)";
                AddTextParam(val_str);
                return true;
            case TokKind::Ge:
                sql = "(" + expr + " IS NOT NULL AND " + expr + " >= ? COLLATE NDE_NOCASE)";
                AddTextParam(val_str);
                return true;
            case TokKind::Has:
                sql = "(" + expr + " IS NOT NULL AND nde_has(" + expr + ", ?) = 1)";
                AddTextParam(val_str);
                return true;
            case TokKind::NotHas:
                sql = "(" + expr + " IS NULL OR nde_has(" + expr + ", ?) = 0)";
                AddTextParam(val_str);
                return true;
            case TokKind::Begins:
                sql = "(" + expr + " IS NOT NULL AND nde_begins(" + expr + ", ?) = 1)";
                AddTextParam(val_str);
                return true;
            case TokKind::Ends:
                sql = "(" + expr + " IS NOT NULL AND nde_ends(" + expr + ", ?) = 1)";
                AddTextParam(val_str);
                return true;
            case TokKind::Like:
                sql = "(" + expr + " IS NOT NULL AND nde_like(" + expr + ", ?, " +
                      (is_filename ? "1" : "0") + ") = 1)";
                AddTextParam(val_str);
                return true;
            case TokKind::BeginsLike:
                sql = "(" + expr + " IS NOT NULL AND nde_beginslike(" + expr + ", ?, " +
                      (is_filename ? "1" : "0") + ") = 1)";
                AddTextParam(val_str);
                return true;
            default:
                return false;
            }
        }

        // Numeric / DateTime / Length / Int64 columns
        if (op_tok.kind == TokKind::Has || op_tok.kind == TokKind::NotHas ||
            op_tok.kind == TokKind::Begins || op_tok.kind == TokKind::Ends ||
            op_tok.kind == TokKind::Like || op_tok.kind == TokKind::BeginsLike) {
            std::string cast_expr = "CAST(" + expr + " AS TEXT)";
            if (op_tok.kind == TokKind::Has) {
                sql = "(" + expr + " IS NOT NULL AND nde_has(" + cast_expr + ", ?) = 1)";
            } else if (op_tok.kind == TokKind::NotHas) {
                sql = "(" + expr + " IS NULL OR nde_has(" + cast_expr + ", ?) = 0)";
            } else if (op_tok.kind == TokKind::Begins || op_tok.kind == TokKind::BeginsLike) {
                sql = "(" + expr + " IS NOT NULL AND nde_begins(" + cast_expr + ", ?) = 1)";
            } else if (op_tok.kind == TokKind::Ends) {
                sql = "(" + expr + " IS NOT NULL AND nde_ends(" + cast_expr + ", ?) = 1)";
            } else {
                sql = "(" + expr + " IS NOT NULL AND nde_like(" + cast_expr + ", ?, 0) = 1)";
            }
            AddTextParam(val_str);
            return true;
        }

        int64_t num_val = 0;
        bool parsed_num = false;
        if (ftype == FIELD_DATETIME) {
            if (val_is_bracket) {
                num_val = ParseNdeDateTimeExpr(static_cast<int64_t>(_time64(nullptr)), val_str.c_str(), nullptr);
                parsed_num = true;
            } else if (TryParseInt64Strict(val_str, num_val)) {
                parsed_num = true;
            } else {
                num_val = ParseNdeDateTimeExpr(static_cast<int64_t>(_time64(nullptr)), val_str.c_str(), nullptr);
                parsed_num = (num_val != 0);
            }
        } else if (ftype == FIELD_LENGTH) {
            parsed_num = TryParseLengthSeconds(val_str, num_val);
        } else {
            parsed_num = TryParseInt64Strict(val_str, num_val);
        }

        if (!parsed_num) {
            num_val = 0;
        }

        switch (op_tok.kind) {
        case TokKind::Eq:
            if (num_val == 0 && ftype != FIELD_DATETIME) {
                sql = "(" + expr + " = 0 OR " + expr + " IS NULL)";
            } else {
                sql = "(" + expr + " IS NOT NULL AND " + expr + " = ?)";
                AddIntParam(num_val);
            }
            return true;
        case TokKind::Neq:
            if (num_val == 0 && ftype != FIELD_DATETIME) {
                sql = "(" + expr + " IS NOT NULL AND " + expr + " != 0)";
            } else {
                sql = "(" + expr + " IS NULL OR " + expr + " != ?)";
                AddIntParam(num_val);
            }
            return true;
        case TokKind::Lt:
            sql = "(" + expr + " IS NOT NULL AND " + expr + " < ?)";
            AddIntParam(num_val);
            return true;
        case TokKind::Le:
            sql = "(" + expr + " IS NOT NULL AND " + expr + " <= ?)";
            AddIntParam(num_val);
            return true;
        case TokKind::Gt:
            sql = "(" + expr + " IS NOT NULL AND " + expr + " > ?)";
            AddIntParam(num_val);
            return true;
        case TokKind::Ge:
            sql = "(" + expr + " IS NOT NULL AND " + expr + " >= ?)";
            AddIntParam(num_val);
            return true;
        default:
            return false;
        }
    }
};

} // namespace

void RegisterNdeSqliteFunctions(sqlite3* db) {
    if (!db) return;
    sqlite3_create_collation(db, "NDE_NOCASE", SQLITE_UTF8, nullptr, NdeNoCaseCollation);
    const int flags = SQLITE_UTF8 | SQLITE_DETERMINISTIC;
    sqlite3_create_function(db, "nde_has",        2, flags, nullptr, SqlFuncNdeHas,        nullptr, nullptr);
    sqlite3_create_function(db, "nde_begins",     2, flags, nullptr, SqlFuncNdeBegins,     nullptr, nullptr);
    sqlite3_create_function(db, "nde_ends",       2, flags, nullptr, SqlFuncNdeEnds,       nullptr, nullptr);
    sqlite3_create_function(db, "nde_like",       3, flags, nullptr, SqlFuncNdeLike,       nullptr, nullptr);
    sqlite3_create_function(db, "nde_beginslike", 3, flags, nullptr, SqlFuncNdeBeginsLike, nullptr, nullptr);
    sqlite3_create_function(db, "nde_ext",        1, flags, nullptr, SqlFuncNdeExt,        nullptr, nullptr);
}

int64_t ParseNdeDateTimeExpr(int64_t base_time, const wchar_t* expr, NdeTimeParseOut* out_tp) {
    if (IsValidPointer(out_tp)) {
        std::memset(out_tp, 0, sizeof(NdeTimeParseOut));
        out_tp->year = -1;
        out_tp->month = -1;
        out_tp->day = -1;
        out_tp->hour = -1;
        out_tp->minute = -1;
        out_tp->second = -1;
        out_tp->weekday = -1;
        out_tp->offset_value = -1;
        out_tp->offset_unit = -1;
    } else {
        out_tp = nullptr;
    }

    if (!IsValidPointer(expr) || !expr[0]) return 0;

    __time64_t now_t = (base_time > 0) ? static_cast<__time64_t>(base_time) : _time64(nullptr);
    struct tm tm_now = {};
    if (_localtime64_s(&tm_now, &now_t) != 0) {
        std::memset(&tm_now, 0, sizeof(tm_now));
    }

    std::wstring s = ToLowerW(expr);
    // Strip optional enclosing brackets
    while (!s.empty() && std::iswspace(s.front())) s.erase(0, 1);
    while (!s.empty() && std::iswspace(s.back())) s.pop_back();
    if (s.size() >= 2 && s.front() == L'[' && s.back() == L']') {
        s = s.substr(1, s.size() - 2);
    }

    // Direct integer Unix timestamp
    int64_t direct_ts = 0;
    if (TryParseInt64Strict(s, direct_ts) && direct_ts > 100000) {
        return direct_ts;
    }

    // ISO date YYYY-MM-DD [HH:MM[:SS]]
    int y = 0, mo = 0, d = 0, hh = 0, mm = 0, ss = 0;
    int scanned = swscanf(s.c_str(), L"%d-%d-%d %d:%d:%d", &y, &mo, &d, &hh, &mm, &ss);
    if (scanned >= 3 && y >= 1970 && mo >= 1 && mo <= 12 && d >= 1 && d <= 31) {
        struct tm t = {};
        t.tm_year = y - 1900;
        t.tm_mon = mo - 1;
        t.tm_mday = d;
        t.tm_hour = (scanned >= 4) ? hh : 0;
        t.tm_min = (scanned >= 5) ? mm : 0;
        t.tm_sec = (scanned >= 6) ? ss : 0;
        t.tm_isdst = -1;
        __time64_t res = _mktime64(&t);
        if (out_tp) {
            out_tp->year = y;
            out_tp->month = mo - 1;
            out_tp->day = d;
            out_tp->hour = t.tm_hour;
            out_tp->minute = t.tm_min;
            out_tp->second = t.tm_sec;
        }
        return (res > 0) ? static_cast<int64_t>(res) : 0;
    }

    // Split into lowercase words
    std::vector<std::wstring> words;
    size_t i = 0;
    while (i < s.size()) {
        while (i < s.size() && (std::iswspace(s[i]) || s[i] == L',')) ++i;
        if (i >= s.size()) break;
        size_t start = i;
        while (i < s.size() && !std::iswspace(s[i]) && s[i] != L',') ++i;
        words.push_back(s.substr(start, i - start));
    }
    if (words.empty()) return 0;

    bool has_ago = false;
    bool has_from_now = false;
    bool has_before = false;
    bool has_today = false;
    bool has_yesterday = false;
    bool has_tomorrow = false;
    bool has_now = false;
    bool has_midnight = false;
    bool has_noon = false;

    int64_t rel_delta_sec = 0;
    bool has_rel_unit = false;
    int64_t pending_num = 1;
    bool has_pending_num = false;

    int explicit_month = -1;
    int explicit_day = -1;
    int explicit_year = -1;
    int explicit_wday = -1;
    int explicit_hour = -1;
    int explicit_min = -1;
    int explicit_sec = -1;

    auto add_rel_unit = [&](int64_t unit_sec) {
        // Bound pending_num and rel_delta_sec (+/- 10,000 years) to prevent signed int64_t overflow
        constexpr int64_t kMaxRelSec = 10000LL * 365LL * 86400LL;
        int64_t max_count = kMaxRelSec / unit_sec;
        int64_t clamped = std::max<int64_t>(-max_count, std::min<int64_t>(pending_num, max_count));
        int64_t add_sec = clamped * unit_sec;
        if (add_sec > 0 && rel_delta_sec > kMaxRelSec - add_sec) {
            rel_delta_sec = kMaxRelSec;
        } else if (add_sec < 0 && rel_delta_sec < -kMaxRelSec - add_sec) {
            rel_delta_sec = -kMaxRelSec;
        } else {
            rel_delta_sec += add_sec;
        }
        has_rel_unit = true;
        has_pending_num = false;
        pending_num = 1;
    };

    for (size_t wi = 0; wi < words.size(); ++wi) {
        const std::wstring& w = words[wi];
        int64_t num = 0;
        if (TryParseInt64Strict(w, num)) {
            if (num >= 1970 && num <= 2100 && explicit_year < 0) {
                explicit_year = static_cast<int>(num);
            } else {
                pending_num = num;
                has_pending_num = true;
            }
            continue;
        }
        // Check HH:MM[:SS]
        int th = 0, tm_v = 0, ts = 0;
        int tc = swscanf(w.c_str(), L"%d:%d:%d", &th, &tm_v, &ts);
        if (tc >= 2 && w.find(L':') != std::wstring::npos) {
            explicit_hour = th;
            explicit_min = tm_v;
            explicit_sec = (tc >= 3) ? ts : 0;
            continue;
        }
        // Check relative units
        if (w == L"sec" || w == L"secs" || w == L"second" || w == L"seconds") {
            add_rel_unit(1LL);
            continue;
        }
        if (w == L"min" || w == L"mins" || w == L"minute" || w == L"minutes") {
            add_rel_unit(60LL);
            continue;
        }
        if (w == L"hr" || w == L"hrs" || w == L"hour" || w == L"hours") {
            add_rel_unit(3600LL);
            continue;
        }
        if (w == L"day" || w == L"days") {
            add_rel_unit(86400LL);
            continue;
        }
        if (w == L"week" || w == L"weeks") {
            add_rel_unit(7LL * 86400LL);
            continue;
        }
        if (w == L"month" || w == L"months") {
            add_rel_unit(30LL * 86400LL);
            continue;
        }
        if (w == L"year" || w == L"years") {
            add_rel_unit(365LL * 86400LL);
            continue;
        }

        if (w == L"ago" || w == L"past") { has_ago = true; continue; }
        if (w == L"before") { has_before = true; continue; }
        if (w == L"after" || w == L"from") { has_from_now = true; continue; }
        if (w == L"now") { has_now = true; continue; }
        if (w == L"today") { has_today = true; continue; }
        if (w == L"yesterday") { has_yesterday = true; continue; }
        if (w == L"tomorrow") { has_tomorrow = true; continue; }
        if (w == L"midnight") { has_midnight = true; continue; }
        if (w == L"noon") { has_noon = true; continue; }
        if (w == L"a" || w == L"an" || w == L"the" || w == L"this" || w == L"date" || w == L"time") {
            continue;
        }

        int m = ParseMonthName(w);
        if (m >= 0) {
            explicit_month = m;
            if (has_pending_num && pending_num >= 1 && pending_num <= 31 && explicit_day < 0) {
                explicit_day = static_cast<int>(pending_num);
                has_pending_num = false;
            }
            continue;
        }
        int wd = ParseWeekdayName(w);
        if (wd >= 0) {
            explicit_wday = wd;
            continue;
        }
    }

    if (has_pending_num && explicit_month >= 0 && explicit_day < 0 && pending_num >= 1 && pending_num <= 31) {
        explicit_day = static_cast<int>(pending_num);
    }

    if (has_rel_unit) {
        if (out_tp) {
            out_tp->is_relative = 1;
            out_tp->offset_used = 1;
        }
        int64_t anchor = static_cast<int64_t>(now_t);
        if (has_yesterday && anchor > INT64_MIN + 86400LL) anchor -= 86400LL;
        else if (has_tomorrow && anchor < INT64_MAX - 86400LL) anchor += 86400LL;

        if (has_ago || has_before || !has_from_now) {
            if (rel_delta_sec > 0 && anchor < INT64_MIN + rel_delta_sec) return INT64_MIN;
            if (rel_delta_sec < 0 && anchor > INT64_MAX + rel_delta_sec) return INT64_MAX;
            return anchor - rel_delta_sec;
        }
        if (rel_delta_sec > 0 && anchor > INT64_MAX - rel_delta_sec) return INT64_MAX;
        if (rel_delta_sec < 0 && anchor < INT64_MIN - rel_delta_sec) return INT64_MIN;
        return anchor + rel_delta_sec;
    }

    if (has_now) {
        if (out_tp) {
            out_tp->is_relative = 1;
        }
        return static_cast<int64_t>(now_t);
    }

    struct tm target = tm_now;
    bool matched_calendar = false;
    if (has_today || has_yesterday || has_tomorrow) {
        target.tm_hour = 0;
        target.tm_min = 0;
        target.tm_sec = 0;
        if (has_yesterday) target.tm_mday -= 1;
        else if (has_tomorrow) target.tm_mday += 1;
        matched_calendar = true;
    }
    if (explicit_year >= 0) {
        target.tm_year = explicit_year - 1900;
        if (explicit_month < 0) { target.tm_mon = 0; target.tm_mday = 1; target.tm_hour = 0; target.tm_min = 0; target.tm_sec = 0; }
        matched_calendar = true;
    }
    if (explicit_month >= 0) {
        target.tm_mon = explicit_month;
        target.tm_mday = (explicit_day > 0) ? explicit_day : 1;
        target.tm_hour = 0;
        target.tm_min = 0;
        target.tm_sec = 0;
        matched_calendar = true;
    }
    if (explicit_wday >= 0) {
        int diff = target.tm_wday - explicit_wday;
        if (diff < 0) diff += 7;
        target.tm_mday -= diff;
        target.tm_hour = 0;
        target.tm_min = 0;
        target.tm_sec = 0;
        matched_calendar = true;
    }
    if (has_midnight) {
        target.tm_hour = 0; target.tm_min = 0; target.tm_sec = 0;
        matched_calendar = true;
    }
    if (has_noon) {
        target.tm_hour = 12; target.tm_min = 0; target.tm_sec = 0;
        matched_calendar = true;
    }
    if (explicit_hour >= 0) {
        target.tm_hour = explicit_hour;
        target.tm_min = (explicit_min >= 0) ? explicit_min : 0;
        target.tm_sec = (explicit_sec >= 0) ? explicit_sec : 0;
        matched_calendar = true;
    }

    if (!matched_calendar) {
        return 0;
    }

    target.tm_isdst = -1;
    __time64_t res = _mktime64(&target);
    return (res > 0) ? static_cast<int64_t>(res) : 0;
}

bool CompileNdeQueryToSql(const wchar_t* query,
                          const std::vector<ColumnDef>& columns,
                          CompiledQuery& out_compiled) {
    out_compiled = CompiledQuery{};
    if (!query) {
        out_compiled.valid = true;
        return true;
    }
    if (!IsValidPointer(query)) {
        out_compiled.valid = false;
        return false;
    }
    if (!query[0]) {
        out_compiled.valid = true;
        return true;
    }

    std::vector<Token> toks;
    if (!TokenizeNdeQuery(query, toks)) {
        out_compiled.valid = false;
        return false;
    }

    QueryCompiler compiler(toks, columns, out_compiled);
    return compiler.ParseAll();
}

} // namespace nde_sqlite
