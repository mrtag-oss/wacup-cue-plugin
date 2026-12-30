#pragma once

#include <windows.h>

#include <algorithm>
#include <climits>
#include <cstdint>
#include <string>
#include <vector>

namespace wacup_text {

namespace detail {

inline bool IsAsciiLetter(wchar_t c) {
    return (c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z');
}

inline bool IsCyrillicUpper(wchar_t c) {
    return (c >= 0x0410 && c <= 0x042F) || c == 0x0401 || c == 0x0404 || c == 0x0406 || c == 0x0407 || c == 0x040E;
}

inline bool IsCyrillicLower(wchar_t c) {
    return (c >= 0x0430 && c <= 0x044F) || c == 0x0451 || c == 0x0454 || c == 0x0456 || c == 0x0457 || c == 0x045E;
}

inline bool IsCyrillicCommonVowel(wchar_t c) {
    // Russian/Ukrainian/Belarusian common vowels (both cases)
    switch (c) {
        case 0x0410: case 0x0430: // А а
        case 0x0415: case 0x0435: // Е е
        case 0x0401: case 0x0451: // Ё ё
        case 0x0418: case 0x0438: // И и
        case 0x0406: case 0x0456: // І і
        case 0x041E: case 0x043E: // О о
        case 0x0423: case 0x0443: // У у
        case 0x042B: case 0x044B: // Ы ы
        case 0x042D: case 0x044D: // Э э
        case 0x042E: case 0x044E: // Ю ю
        case 0x042F: case 0x044F: // Я я
            return true;
        default:
            return false;
    }
}

inline bool IsCyrillicRareLetter(wchar_t c) {
    // Non-East-Slavic Cyrillic letters rarely appearing in CP1251 Russian/Ukrainian text;
    // common artifacts when CP866/KOI8-R/Latin bytes are misdecoded as CP1251.
    return (c >= 0x0400 && c <= 0x045F) && !IsCyrillicUpper(c) && !IsCyrillicLower(c);
}

inline bool IsLatin1AccentedLetter(wchar_t c) {
    return (c >= 0x00C0 && c <= 0x00FF && c != 0x00D7 && c != 0x00F7) ||
           c == 0x0152 || c == 0x0153 || c == 0x0160 || c == 0x0161 || c == 0x0178 || c == 0x017D || c == 0x017E;
}

inline bool IsCommonPunctuation(wchar_t c) {
    switch (c) {
        case 0x2013: case 0x2014: // – —
        case 0x2018: case 0x2019: // ‘ ’
        case 0x201C: case 0x201D: // “ ”
        case 0x2026: case 0x00AB: case 0x00BB: // … « »
        case 0x00A0: case 0x00A9: case 0x00AE: case 0x00B0: // NBSP © ® °
        case 0x2116: case 0x2122: case 0x20AC: // № ™ €
            return true;
        default:
            return false;
    }
}

inline bool IsBoxDrawingOrControl(wchar_t c) {
    return (c >= 0x2500 && c <= 0x259F) || (c >= 0x0080 && c <= 0x009F) || c == 0xFFFD;
}

inline bool DecodeWithCodePage(UINT cp, DWORD flags, const char* data, int len, std::wstring& out) {
    out.clear();
    if (!data || len <= 0) return true;
    int wlen = MultiByteToWideChar(cp, flags, data, len, nullptr, 0);
    if (wlen <= 0) return false;
    out.resize(static_cast<size_t>(wlen));
    if (MultiByteToWideChar(cp, flags, data, len, &out[0], wlen) <= 0) {
        out.clear();
        return false;
    }
    return true;
}

struct PathScriptHint {
    bool has_cyrillic = false;
    bool has_kana = false;
    bool has_hangul = false;
    bool has_han = false;
};

inline PathScriptHint InspectPathScript(const std::wstring& hint_path) {
    PathScriptHint h;
    for (wchar_t c : hint_path) {
        if (c >= 0x0400 && c <= 0x04FF) h.has_cyrillic = true;
        else if (c >= 0x3040 && c <= 0x30FF) h.has_kana = true;
        else if (c >= 0xAC00 && c <= 0xD7AF) h.has_hangul = true;
        else if (c >= 0x4E00 && c <= 0x9FFF) h.has_han = true;
    }
    return h;
}

inline int ScoreCyrillicDecoded(const std::wstring& w, bool path_cyrillic) {
    int score = 0;
    int cyr_total = 0;
    int cyr_vowels = 0;
    int cyr_words = 0;
    size_t n = w.size();

    size_t i = 0;
    while (i < n) {
        wchar_t c = w[i];
        if (IsBoxDrawingOrControl(c)) {
            score -= 18;
            ++i;
            continue;
        }
        if (IsCyrillicRareLetter(c)) {
            score -= 10;
            ++i;
            continue;
        }
        if (IsCyrillicUpper(c) || IsCyrillicLower(c)) {
            // Check if glued to ASCII Latin letter on the left (e.g. "Bjцrk" from CP1252 "Björk")
            bool glued_left = (i > 0 && IsAsciiLetter(w[i - 1]));
            size_t start = i;
            int upper = 0, lower = 0, word_vowels = 0, bad_case_transitions = 0;
            while (i < n && (IsCyrillicUpper(w[i]) || IsCyrillicLower(w[i]))) {
                bool is_up = IsCyrillicUpper(w[i]);
                if (is_up) ++upper; else ++lower;
                if (IsCyrillicCommonVowel(w[i])) ++word_vowels;
                if (i > start) {
                    bool prev_up = IsCyrillicUpper(w[i - 1]);
                    // Lowercase followed by uppercase inside one word (classic KOI8-R <-> CP1251 inversion!)
                    if (!prev_up && is_up) ++bad_case_transitions;
                }
                ++i;
            }
            bool glued_right = (i < n && IsAsciiLetter(w[i]));
            int wlen = static_cast<int>(i - start);
            cyr_total += wlen;
            cyr_vowels += word_vowels;

            if (glued_left || glued_right) {
                score -= 14 * wlen;
            } else {
                ++cyr_words;
                // Natural capitalization patterns: all lower, Title Case (1st upper + rest lower), or ALL CAPS
                bool title_case = (wlen >= 2 && IsCyrillicUpper(w[start]) && upper == 1 && lower == wlen - 1);
                bool all_lower = (lower == wlen);
                bool all_upper = (upper == wlen);

                if (title_case || all_lower) {
                    score += 5 * wlen + 4;
                } else if (all_upper) {
                    score += 3 * wlen;
                } else {
                    // Mixed weird casing (e.g. "дЕНИС" when KOI8-R is decoded as CP1251)
                    score -= 8 * wlen;
                }
                score -= 16 * bad_case_transitions;

                // Words of length >= 3 in Russian almost always have at least 1 vowel
                if (wlen >= 3) {
                    if (word_vowels > 0) score += 4;
                    else score -= 6;
                }
            }
            continue;
        }
        if (IsCommonPunctuation(c)) {
            score += 2;
        } else if (c >= 0x0080) {
            // Unexpected high non-Cyrillic symbol in a Cyrillic decode
            score -= 3;
        }
        ++i;
    }

    if (cyr_total >= 4) {
        int vowel_pct = (cyr_vowels * 100) / cyr_total;
        if (vowel_pct >= 25 && vowel_pct <= 65) {
            score += std::min(cyr_total * 2, 60);
        } else if (vowel_pct < 12) {
            score -= cyr_total * 3;
        }
    }
    if (path_cyrillic && cyr_words >= 1 && score > 0) {
        score += 30;
    }
    return score;
}

inline int ScoreWestern1252Decoded(const std::wstring& w, bool is_system_acp) {
    int score = 0;
    size_t n = w.size();
    size_t i = 0;
    while (i < n) {
        wchar_t c = w[i];
        if (IsBoxDrawingOrControl(c)) {
            score -= 15;
            ++i;
            continue;
        }
        if (IsLatin1AccentedLetter(c)) {
            bool glued_left = (i > 0 && IsAsciiLetter(w[i - 1]));
            size_t start = i;
            while (i < n && IsLatin1AccentedLetter(w[i])) ++i;
            bool glued_right = (i < n && IsAsciiLetter(w[i]));
            int run = static_cast<int>(i - start);

            if (run == 1) {
                // Single accented letter inside/adjacent to ASCII word (Björk, Café, Édith, Señor)
                if (glued_left || glued_right) score += 8;
                else score += 2;
            } else if (run == 2) {
                // Rare valid 2-char run (e.g. Größe, créée) when attached to ASCII letters
                if (glued_left || glued_right) score += 2;
                else score -= 8;
            } else {
                // 3+ consecutive Latin-1 accented letters (e.g. "Äåíèñ", "Àðåíäîâàííûé") is virtually always CP1251 mojibake!
                score -= 9 * run;
            }
            continue;
        }
        if (IsCommonPunctuation(c)) {
            score += 3;
        } else if (c >= 0x0080) {
            // Currency/misc Latin-1 symbols (¢ £ ¤ ¥ ¦ § ¨ ...) appearing in bursts indicate wrong CP
            score -= 4;
        }
        ++i;
    }
    if (is_system_acp) score += 1;  // Gentle tie-breaker when no non-ASCII letters exist
    return score;
}

inline int ScoreCjkDecoded(UINT cp, const std::wstring& w, const PathScriptHint& hint) {
    int score = 0;
    int kana = 0, hangul = 0, han = 0, weird = 0;
    for (wchar_t c : w) {
        if (IsBoxDrawingOrControl(c)) {
            score -= 20;
            ++weird;
        } else if (c >= 0x3040 && c <= 0x30FF) {
            ++kana;
            score += 6;
        } else if (c >= 0xAC00 && c <= 0xD7AF) {
            ++hangul;
            score += 6;
        } else if (c >= 0x4E00 && c <= 0x9FFF) {
            ++han;
            score += 3;
        } else if (c >= 0xFF01 && c <= 0xFF60) {
            score += 2;  // Fullwidth punctuation
        } else if (c >= 0x0080) {
            ++weird;
            score -= 6;
        }
    }
    if (cp == 932 && (hint.has_kana || (kana >= 2 && weird == 0))) score += 40;
    if (cp == 949 && (hint.has_hangul || (hangul >= 2 && weird == 0))) score += 40;
    if ((cp == 936 || cp == 950) && hint.has_han && !hint.has_kana && !hint.has_hangul && han >= 2) score += 30;
    // Without path hint or Kana/Hangul, CJK double-byte decodings can falsely consume arbitrary CP1251 pairs as rare Han;
    // penalize pure-Han matches when no path hint exists so Cyrillic wins cleanly on Russian text.
    if (cp == 932 && kana == 0 && !hint.has_kana) score -= 50;
    if (cp == 949 && hangul == 0 && !hint.has_hangul) score -= 50;
    if ((cp == 936 || cp == 950) && !hint.has_han) score -= 40;
    return score;
}

}  // namespace detail

// Detects the best Windows code page for a legacy non-UTF-8 byte buffer (such as CP1251, CP866,
// KOI8-R, CP1252, Shift-JIS, GBK, EUC-KR, Big5), optionally using a Unicode path hint (e.g. the
// .cue / .tak / .mid file path on disk).
inline UINT DetectLegacyCodePage(const char* data, int len, const std::wstring& hint_path = L"") {
    const UINT acp = GetACP();
    if (!data || len <= 0) return acp;

    // Quick check: if purely ASCII, CP_ACP / UTF-8 are identical
    bool has_high = false;
    for (int i = 0; i < len; ++i) {
        if (static_cast<unsigned char>(data[i]) >= 0x80u) {
            has_high = true;
            break;
        }
    }
    if (!has_high) return CP_UTF8;

    detail::PathScriptHint hint = detail::InspectPathScript(hint_path);

    UINT best_cp = (acp == CP_UTF8) ? 1252u : acp;
    int best_score = -1000000;

    auto eval_cp = [&](UINT cp, int score) {
        if (score > best_score) {
            best_score = score;
            best_cp = cp;
        }
    };

    // 1. Western European (Windows-1252)
    if (IsValidCodePage(1252)) {
        std::wstring w;
        if (detail::DecodeWithCodePage(1252, 0, data, len, w)) {
            eval_cp(1252, detail::ScoreWestern1252Decoded(w, acp == 1252));
        }
    }

    // 2. Cyrillic codepages: Windows-1251, KOI8-R (20866), DOS CP866 (866)
    const UINT cyr_cps[3] = {1251, 20866, 866};
    for (UINT cp : cyr_cps) {
        if (!IsValidCodePage(cp)) continue;
        std::wstring w;
        if (detail::DecodeWithCodePage(cp, 0, data, len, w)) {
            int s = detail::ScoreCyrillicDecoded(w, hint.has_cyrillic);
            if (cp == 1251) s += 2;  // Slight preference for CP1251 over KOI8-R/866 on exact tie
            if (cp == acp) s += 2;
            eval_cp(cp, s);
        }
    }

    // 3. CJK codepages (only when valid strict DBCS sequences)
    const UINT cjk_cps[4] = {932, 936, 949, 950};
    for (UINT cp : cjk_cps) {
        if (!IsValidCodePage(cp)) continue;
        std::wstring w;
        if (detail::DecodeWithCodePage(cp, MB_ERR_INVALID_CHARS, data, len, w)) {
            int s = detail::ScoreCjkDecoded(cp, w, hint);
            if (cp == acp) s += 5;
            eval_cp(cp, s);
        }
    }

    // 4. If system ACP is something else (e.g. 1250 Central European, 1253 Greek, 1254 Turkish, 1257 Baltic)
    // and no Cyrillic/CJK candidate scored strongly positive, respect system ACP.
    if (acp != 1252 && acp != 1251 && acp != 20866 && acp != 866 &&
        acp != 932 && acp != 936 && acp != 949 && acp != 950 && acp != CP_UTF8) {
        if (best_score < 20) {
            return acp;
        }
    }

    return best_cp;
}

// Decodes arbitrary text bytes (UTF-8 or legacy 8-bit) to UTF-16LE wide string.
// Tries strict UTF-8 first; if invalid, auto-detects legacy codepage (CP1251 / CP866 / KOI8-R /
// CP1252 / CJK / system ACP) unless `forced_cp` is non-zero.
inline std::wstring DecodeTextSmart(const char* data, size_t len,
                                    const std::wstring& hint_path = L"",
                                    UINT forced_cp = 0) {
    if (!data || len == 0 || len > static_cast<size_t>(INT_MAX)) return {};
    int ilen = static_cast<int>(len);
    std::wstring out;

    if (forced_cp == 0) {
        if (detail::DecodeWithCodePage(CP_UTF8, MB_ERR_INVALID_CHARS, data, ilen, out)) {
            return out;
        }
        UINT cp = DetectLegacyCodePage(data, ilen, hint_path);
        if (detail::DecodeWithCodePage(cp, 0, data, ilen, out)) {
            return out;
        }
    } else {
        if (detail::DecodeWithCodePage(forced_cp, 0, data, ilen, out)) {
            return out;
        }
    }

    detail::DecodeWithCodePage(CP_ACP, 0, data, ilen, out);
    return out;
}

}  // namespace wacup_text
