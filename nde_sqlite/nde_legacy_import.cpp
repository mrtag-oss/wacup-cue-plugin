#include "nde_legacy_import.h"
#include "nde_abi.h"
#include "nde_query.h"

#include "../third_party/sqlite/sqlite3.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace nde_sqlite {

namespace {

// Minimal standard zlib z_stream ABI matching WACUP's zlib.dll (x86 & x64)
struct ZStream {
    const unsigned char* next_in;
    unsigned int avail_in;
    unsigned long total_in;

    unsigned char* next_out;
    unsigned int avail_out;
    unsigned long total_out;

    const char* msg;
    void* state;

    void* (__cdecl *zalloc)(void*, unsigned int, unsigned int);
    void  (__cdecl *zfree)(void*, void*);
    void* opaque;

    int data_type;
    unsigned long adler;
    unsigned long reserved;
};

typedef int (__cdecl *InflateInit2Fn)(ZStream*, int, const char*, int);
typedef int (__cdecl *InflateFn)(ZStream*, int);
typedef int (__cdecl *InflateEndFn)(ZStream*);

struct ZlibApi {
    HMODULE hmod = nullptr;
    InflateInit2Fn init2 = nullptr;
    InflateFn inflate = nullptr;
    InflateEndFn end = nullptr;
};

std::once_flag g_zlib_once;
ZlibApi g_zlib;
std::atomic<uint64_t> g_mig_tmp_seq{0};

constexpr size_t kMaxInitialDecompressCap = 64u * 1024u * 1024u;
constexpr size_t kMaxDecompressedBytes    = 512u * 1024u * 1024u;

bool EnsureZlibLoaded() {
    std::call_once(g_zlib_once, []() {
        HMODULE h = GetModuleHandleW(L"zlib.dll");
        if (!h) {
            // Try same directory as this nde.dll
            HMODULE self = nullptr;
            if (GetModuleHandleExW(
                    GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                    reinterpret_cast<LPCWSTR>(&EnsureZlibLoaded), &self)) {
                wchar_t dll_path[MAX_PATH] = {};
                if (GetModuleFileNameW(self, dll_path, MAX_PATH) > 0) {
                    std::wstring dir(dll_path);
                    size_t slash = dir.find_last_of(L"\\/");
                    if (slash != std::wstring::npos) {
                        std::wstring zpath = dir.substr(0, slash + 1) + L"zlib.dll";
                        h = LoadLibraryExW(zpath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
                    }
                }
            }
        }
        if (!h) {
            h = LoadLibraryW(L"zlib.dll");
        }
        if (!h) return;

        g_zlib.hmod = h;
        g_zlib.init2 = reinterpret_cast<InflateInit2Fn>(GetProcAddress(h, "inflateInit2_"));
        g_zlib.inflate = reinterpret_cast<InflateFn>(GetProcAddress(h, "inflate"));
        g_zlib.end = reinterpret_cast<InflateEndFn>(GetProcAddress(h, "inflateEnd"));
    });
    return g_zlib.init2 && g_zlib.inflate && g_zlib.end;
}

bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& out) {
    out.clear();
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER fsz = {};
    if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart <= 0 || fsz.QuadPart > 512LL * 1024 * 1024) {
        CloseHandle(h);
        return false;
    }
    try {
        out.resize(static_cast<size_t>(fsz.QuadPart));
    } catch (const std::bad_alloc&) {
        CloseHandle(h);
        out.clear();
        return false;
    }
    size_t total = 0;
    while (total < out.size()) {
        DWORD chunk = static_cast<DWORD>(std::min<size_t>(out.size() - total, 16u * 1024u * 1024u));
        DWORD got = 0;
        if (!ReadFile(h, out.data() + total, chunk, &got, nullptr) || got == 0) {
            CloseHandle(h);
            return false;
        }
        total += got;
    }
    CloseHandle(h);
    return true;
}

uint16_t ReadLE16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t ReadLE32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

int64_t ReadLE64(const uint8_t* p) {
    uint64_t lo = ReadLE32(p);
    uint64_t hi = ReadLE32(p + 4);
    return static_cast<int64_t>(lo | (hi << 32));
}

bool DecompressGzip(const uint8_t* src, size_t src_len, size_t expected_out, std::vector<uint8_t>& out) {
    if (!EnsureZlibLoaded()) return false;
    if (!src || src_len == 0 || src_len > kMaxDecompressedBytes) return false;

    ZStream zs = {};
    zs.next_in = src;
    zs.avail_in = static_cast<unsigned int>(src_len);

    // 16 + 15 = gzip decoding, 32 + 15 = auto-detect zlib or gzip
    if (g_zlib.init2(&zs, 47, "1.2.11", static_cast<int>(sizeof(ZStream))) != 0) {
        return false;
    }

    out.clear();
    size_t cap = std::min<size_t>(std::max<size_t>(expected_out, 65536u), kMaxInitialDecompressCap);
    try {
        out.resize(cap);
    } catch (const std::bad_alloc&) {
        g_zlib.end(&zs);
        out.clear();
        return false;
    }

    size_t total_written = 0;
    int rc = 0;
    while (true) {
        if (total_written >= out.size()) {
            if (out.size() >= kMaxDecompressedBytes) {
                g_zlib.end(&zs);
                out.clear();
                return false;
            }
            size_t next_cap = (out.size() > kMaxDecompressedBytes / 2)
                                  ? kMaxDecompressedBytes
                                  : (out.size() * 2);
            try {
                out.resize(next_cap);
            } catch (const std::bad_alloc&) {
                g_zlib.end(&zs);
                out.clear();
                return false;
            }
        }
        size_t avail = out.size() - total_written;
        unsigned int chunk_out = static_cast<unsigned int>(
            std::min<size_t>(avail, kMaxInitialDecompressCap));
        zs.next_out = out.data() + total_written;
        zs.avail_out = chunk_out;
        rc = g_zlib.inflate(&zs, 0);
        size_t produced = static_cast<size_t>(chunk_out - zs.avail_out);
        total_written += produced;

        if (rc == 1) { // Z_STREAM_END
            break;
        }
        if (rc != 0) { // error
            g_zlib.end(&zs);
            out.clear();
            return false;
        }
        if (produced == 0 && zs.avail_in == 0) {
            // Truncated stream (exhausted input without Z_STREAM_END)
            g_zlib.end(&zs);
            out.clear();
            return false;
        }
        if (total_written > kMaxDecompressedBytes) {
            g_zlib.end(&zs);
            out.clear();
            return false;
        }
    }

    g_zlib.end(&zs);
    if (rc != 1) {
        out.clear();
        return false;
    }
    out.resize(total_written);
    return true;
}

bool LoadNdeBuffer(const std::wstring& path, std::vector<uint8_t>& payload, uint32_t& base_off, bool& is_v2) {
    std::vector<uint8_t> raw;
    if (!ReadWholeFile(path, raw) || raw.size() < 12) return false;

    if (std::memcmp(raw.data(), "NDETBLv2", 8) == 0 || std::memcmp(raw.data(), "NDEIDXv2", 8) == 0) {
        is_v2 = true;
        base_off = 12;
        uint32_t uncomp_total = ReadLE32(raw.data() + 8);
        size_t expected = (uncomp_total > 12) ? (uncomp_total - 12) : 65536;
        return DecompressGzip(raw.data() + 12, raw.size() - 12, expected, payload);
    }

    if (std::memcmp(raw.data(), "NDETABLE", 8) == 0 || std::memcmp(raw.data(), "NDEINDEX", 8) == 0) {
        is_v2 = false;
        base_off = 8;
        try {
            payload.assign(raw.begin() + 8, raw.end());
        } catch (const std::bad_alloc&) {
            payload.clear();
            return false;
        }
        return true;
    }

    return false;
}

std::wstring DecodeNdeStringPayload(const uint8_t* data, uint32_t sz, bool is_v2) {
    if (sz < 2) return L"";
    uint16_t blen = ReadLE16(data);
    const uint8_t* str = data + 2;
    uint32_t avail = sz - 2;
    if (blen > avail) blen = static_cast<uint16_t>(avail);
    if (blen == 0) return L"";

    // BOM-marked UTF-16LE (classic Winamp NDE v1)
    if (blen >= 2 && str[0] == 0xFF && str[1] == 0xFE) {
        size_t wchars = (blen - 2) / 2;
        std::wstring out(wchars, L'\0');
        if (wchars > 0) std::memcpy(&out[0], str + 2, wchars * 2);
        while (!out.empty() && out.back() == L'\0') out.pop_back();
        return out;
    }
    // BOM-marked UTF-16BE
    if (blen >= 2 && str[0] == 0xFE && str[1] == 0xFF) {
        size_t wchars = (blen - 2) / 2;
        std::wstring out(wchars, L'\0');
        for (size_t i = 0; i < wchars; ++i) {
            out[i] = static_cast<wchar_t>((static_cast<uint16_t>(str[2 + i * 2]) << 8) | str[2 + i * 2 + 1]);
        }
        while (!out.empty() && out.back() == L'\0') out.pop_back();
        return out;
    }
    // WACUP NDETBLv2 stores raw UTF-16LE without BOM
    if (is_v2 && (blen % 2) == 0) {
        size_t wchars = blen / 2;
        std::wstring out(wchars, L'\0');
        if (wchars > 0) std::memcpy(&out[0], str, wchars * 2);
        while (!out.empty() && out.back() == L'\0') out.pop_back();
        return out;
    }
    // Classic NDE v1 narrow string (UTF-8 or ANSI)
    int wlen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                   reinterpret_cast<const char*>(str), blen, nullptr, 0);
    UINT cp = CP_UTF8;
    if (wlen <= 0) {
        cp = CP_ACP;
        wlen = MultiByteToWideChar(CP_ACP, 0, reinterpret_cast<const char*>(str), blen, nullptr, 0);
    }
    if (wlen <= 0) return L"";
    std::wstring out(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(cp, 0, reinterpret_cast<const char*>(str), blen, &out[0], wlen);
    while (!out.empty() && out.back() == L'\0') out.pop_back();
    return out;
}

struct LegacyRecordField {
    uint8_t id = 0;
    uint8_t type = 0;
    std::string text_utf8;
    int64_t i64 = 0;
    bool is_text = false;
};

} // namespace

bool IsLegacyNdeTableFile(const std::wstring& dat_path) {
    HANDLE h = CreateFileW(dat_path.c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    char hdr[8] = {};
    DWORD got = 0;
    BOOL ok = ReadFile(h, hdr, 8, &got, nullptr);
    CloseHandle(h);
    if (!ok || got < 8) return false;
    return (std::memcmp(hdr, "NDETBLv2", 8) == 0 || std::memcmp(hdr, "NDETABLE", 8) == 0);
}

bool MigrateLegacyNdeToSqlite(const std::wstring& dat_path, const std::wstring& idx_path) {
    std::vector<uint8_t> dat_buf;
    uint32_t dat_base = 0;
    bool dat_v2 = false;
    if (!LoadNdeBuffer(dat_path, dat_buf, dat_base, dat_v2) || dat_buf.size() < 14) {
        NdeDebugLog(L"MigrateLegacyNdeToSqlite: failed to read/decompress %ls", dat_path.c_str());
        return false;
    }

    // Read record start positions from .idx if available
    std::vector<uint32_t> record_offsets;
    if (!idx_path.empty()) {
        std::vector<uint8_t> idx_buf;
        uint32_t idx_base = 0;
        bool idx_v2 = false;
        if (LoadNdeBuffer(idx_path, idx_buf, idx_base, idx_v2) && idx_buf.size() >= 8) {
            uint32_t num_entries = ReadLE32(idx_buf.data());
            uint32_t max_entries = static_cast<uint32_t>((idx_buf.size() - 8) / 8);
            if (num_entries > max_entries) num_entries = max_entries;
            record_offsets.reserve(num_entries);
            for (uint32_t i = 0; i < num_entries; ++i) {
                uint32_t pos = ReadLE32(idx_buf.data() + 8 + i * 8);
                record_offsets.push_back(pos);
            }
        }
    }

    // Abort migration if .idx is missing or corrupt rather than wiping dat_path with a 0-row DB
    if (record_offsets.size() < 2) {
        NdeDebugLog(L"MigrateLegacyNdeToSqlite: missing or corrupt .idx (%zu entries) for %ls; aborting",
                    record_offsets.size(), dat_path.c_str());
        return false;
    }

    auto read_record_fields = [&](uint32_t start_pos, auto&& cb) {
        uint32_t pos = start_pos;
        std::unordered_set<uint32_t> visited;
        int guard = 0;
        while (pos >= dat_base && guard++ < 512) {
            if (!visited.insert(pos).second) break;
            size_t off = static_cast<size_t>(pos - dat_base);
            if (off >= dat_buf.size() || dat_buf.size() - off < 14) break;
            uint8_t fid = dat_buf[off];
            uint8_t ftype = dat_buf[off + 1];
            uint32_t fsz = ReadLE32(dat_buf.data() + off + 2);
            uint32_t next_pos = ReadLE32(dat_buf.data() + off + 6);
            if (fsz > dat_buf.size() - off - 14) break;
            cb(fid, ftype, dat_buf.data() + off + 14, fsz);
            pos = next_pos;
        }
    };

    // 1. Parse columns from record 0
    std::vector<ColumnDef> cols;
    std::unordered_map<uint8_t, uint8_t> col_types;
    read_record_fields(record_offsets[0], [&](uint8_t fid, uint8_t ftype, const uint8_t* data, uint32_t sz) {
        if (ftype == FIELD_COLUMN && sz >= 3) {
            if (col_types.count(fid) != 0) return;
            uint8_t dtype = data[0];
            uint8_t nlen = data[2];
            if (3u + nlen <= sz) {
                std::string name_utf8(reinterpret_cast<const char*>(data + 3), nlen);
                ColumnDef cd;
                cd.id = fid;
                cd.type = dtype;
                cd.name_utf8 = name_utf8;
                cd.name = Utf8ToWide(name_utf8.c_str(), static_cast<int>(name_utf8.size()));
                cd.sql_col = "c_" + std::to_string(fid);
                cols.push_back(std::move(cd));
                col_types[fid] = dtype;
            }
        }
    });

    if (cols.empty()) {
        NdeDebugLog(L"MigrateLegacyNdeToSqlite: no columns found in %ls", dat_path.c_str());
        return false;
    }

    // 2. Parse indexes from record 1 (if present)
    std::vector<std::pair<uint8_t, std::string>> indexes;
    if (record_offsets.size() >= 2 && record_offsets[1] >= dat_base) {
        read_record_fields(record_offsets[1], [&](uint8_t fid, uint8_t ftype, const uint8_t* data, uint32_t sz) {
            if (ftype == FIELD_INDEX && sz >= 9) {
                uint8_t nlen = data[8];
                if (9u + nlen <= sz && fid != 0xFF) {
                    std::string iname(reinterpret_cast<const char*>(data + 9), nlen);
                    indexes.emplace_back(fid, iname);
                }
            }
        });
    }

    // 3. Create unique temporary SQLite database and populate everything inside one fast transaction
    const uint64_t tmp_seq = g_mig_tmp_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    std::wstring tmp_path = dat_path + L".sqlite_mig_" +
                            std::to_wstring(GetCurrentProcessId()) + L"_" +
                            std::to_wstring(GetCurrentThreadId()) + L"_" +
                            std::to_wstring(tmp_seq);
    DeleteFileW(tmp_path.c_str());
    DeleteFileW((tmp_path + L"-wal").c_str());
    DeleteFileW((tmp_path + L"-shm").c_str());

    sqlite3* db = nullptr;
    std::string tmp_utf8 = WideToUtf8(tmp_path);
    if (sqlite3_open_v2(tmp_utf8.c_str(), &db,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK) {
        if (db) sqlite3_close(db);
        DeleteFileW(tmp_path.c_str());
        return false;
    }

    RegisterNdeSqliteFunctions(db);
    sqlite3_exec(db, "PRAGMA journal_mode=OFF; PRAGMA synchronous=OFF; PRAGMA temp_store=MEMORY;", nullptr, nullptr, nullptr);

    bool ok = true;
    auto exec_ok = [&](const std::string& sql) -> bool {
        char* err = nullptr;
        int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &err);
        if (err) sqlite3_free(err);
        return rc == SQLITE_OK;
    };

    ok = ok && exec_ok("BEGIN IMMEDIATE;");
    ok = ok && exec_ok("CREATE TABLE nde_columns (id INTEGER PRIMARY KEY, name TEXT NOT NULL, type INTEGER NOT NULL);");
    ok = ok && exec_ok("CREATE TABLE nde_indexes (id INTEGER PRIMARY KEY, name TEXT NOT NULL);");

    std::string create_rec = "CREATE TABLE nde_records (_rid INTEGER PRIMARY KEY AUTOINCREMENT";
    for (const auto& c : cols) {
        bool is_txt = (c.type == FIELD_STRING || c.type == FIELD_FILENAME);
        create_rec += ", " + c.sql_col + (is_txt ? " TEXT" : " INTEGER");
    }
    create_rec += ");";
    ok = ok && exec_ok(create_rec);

    if (ok) {
        sqlite3_stmt* st_col = nullptr;
        if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO nde_columns (id, name, type) VALUES (?, ?, ?);", -1, &st_col, nullptr) == SQLITE_OK) {
            for (const auto& c : cols) {
                sqlite3_reset(st_col);
                sqlite3_bind_int(st_col, 1, c.id);
                sqlite3_bind_text(st_col, 2, c.name_utf8.c_str(), static_cast<int>(c.name_utf8.size()), SQLITE_TRANSIENT);
                sqlite3_bind_int(st_col, 3, c.type);
                if (sqlite3_step(st_col) != SQLITE_DONE) ok = false;
            }
            sqlite3_finalize(st_col);
        } else {
            ok = false;
        }
    }

    // Prepare single bulk INSERT statement covering all columns
    std::unordered_map<uint8_t, int> col_bind_idx;
    std::string ins_sql = "INSERT INTO nde_records (";
    std::string vals_sql = " VALUES (";
    for (size_t i = 0; i < cols.size(); ++i) {
        if (i > 0) { ins_sql += ", "; vals_sql += ", "; }
        ins_sql += cols[i].sql_col;
        vals_sql += "?";
        col_bind_idx[cols[i].id] = static_cast<int>(i + 1);
    }
    ins_sql += ")" + vals_sql + ");";

    sqlite3_stmt* st_ins = nullptr;
    if (ok && sqlite3_prepare_v2(db, ins_sql.c_str(), -1, &st_ins, nullptr) != SQLITE_OK) {
        ok = false;
    }

    size_t migrated_rows = 0;
    if (ok && record_offsets.size() > 2) {
        std::vector<LegacyRecordField> rec_fields;
        for (size_t ri = 2; ri < record_offsets.size(); ++ri) {
            uint32_t rpos = record_offsets[ri];
            if (rpos < dat_base) continue;

            rec_fields.clear();
            read_record_fields(rpos, [&](uint8_t fid, uint8_t ftype, const uint8_t* data, uint32_t sz) {
                if (col_bind_idx.find(fid) == col_bind_idx.end()) return;
                LegacyRecordField rf;
                rf.id = fid;
                rf.type = ftype;
                if (ftype == FIELD_STRING || ftype == FIELD_FILENAME) {
                    std::wstring ws = DecodeNdeStringPayload(data, sz, dat_v2);
                    rf.text_utf8 = WideToUtf8(ws);
                    rf.is_text = true;
                    rec_fields.push_back(std::move(rf));
                } else if (ftype == FIELD_INTEGER || ftype == FIELD_DATETIME ||
                           ftype == FIELD_LENGTH || ftype == FIELD_BOOLEAN) {
                    if (sz >= 4) {
                        rf.i64 = static_cast<int32_t>(ReadLE32(data));
                        rf.is_text = false;
                        rec_fields.push_back(std::move(rf));
                    }
                } else if (ftype == FIELD_INT64) {
                    if (sz >= 8) {
                        rf.i64 = ReadLE64(data);
                        rf.is_text = false;
                        rec_fields.push_back(std::move(rf));
                    }
                }
            });

            if (rec_fields.empty()) continue;

            sqlite3_reset(st_ins);
            sqlite3_clear_bindings(st_ins);
            for (const auto& rf : rec_fields) {
                int bidx = col_bind_idx[rf.id];
                if (rf.is_text) {
                    sqlite3_bind_text(st_ins, bidx, rf.text_utf8.c_str(),
                                      static_cast<int>(rf.text_utf8.size()), SQLITE_TRANSIENT);
                } else {
                    sqlite3_bind_int64(st_ins, bidx, rf.i64);
                }
            }
            if (sqlite3_step(st_ins) != SQLITE_DONE) {
                ok = false;
                break;
            }
            ++migrated_rows;
        }
    }
    if (st_ins) sqlite3_finalize(st_ins);

    // Create indexes after bulk insert (faster!)
    if (ok) {
        sqlite3_stmt* st_idx = nullptr;
        if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO nde_indexes (id, name) VALUES (?, ?);", -1, &st_idx, nullptr) == SQLITE_OK) {
            for (const auto& ix : indexes) {
                sqlite3_reset(st_idx);
                sqlite3_bind_int(st_idx, 1, ix.first);
                sqlite3_bind_text(st_idx, 2, ix.second.c_str(), static_cast<int>(ix.second.size()), SQLITE_TRANSIENT);
                sqlite3_step(st_idx);

                auto ct = col_types.find(ix.first);
                if (ct != col_types.end()) {
                    bool is_txt = (ct->second == FIELD_STRING || ct->second == FIELD_FILENAME);
                    std::string idx_sql = "CREATE INDEX IF NOT EXISTS idx_nde_c_" + std::to_string(ix.first) +
                                          " ON nde_records(c_" + std::to_string(ix.first) +
                                          (is_txt ? " COLLATE NOCASE);" : ");");
                    exec_ok(idx_sql);
                }
            }
            sqlite3_finalize(st_idx);
        }
    }

    ok = ok && exec_ok("COMMIT;");
    sqlite3_close(db);

    if (!ok) {
        DeleteFileW(tmp_path.c_str());
        NdeDebugLog(L"MigrateLegacyNdeToSqlite: SQLite write failed for %ls", dat_path.c_str());
        return false;
    }

    // Back up original NDE files once (never overwrite an existing .nde_bak!)
    std::wstring dat_bak = dat_path + L".nde_bak";
    if (!CopyFileW(dat_path.c_str(), dat_bak.c_str(), TRUE)) {
        DWORD err = GetLastError();
        if (err != ERROR_FILE_EXISTS) {
            DeleteFileW(tmp_path.c_str());
            NdeDebugLog(L"MigrateLegacyNdeToSqlite: backup CopyFileW failed for %ls (err=%lu); aborting",
                        dat_path.c_str(), err);
            return false;
        }
    }
    if (!idx_path.empty() && GetFileAttributesW(idx_path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        std::wstring idx_bak = idx_path + L".nde_bak";
        if (!CopyFileW(idx_path.c_str(), idx_bak.c_str(), TRUE)) {
            DWORD err = GetLastError();
            if (err != ERROR_FILE_EXISTS) {
                NdeDebugLog(L"MigrateLegacyNdeToSqlite: warning: idx backup CopyFileW failed for %ls (err=%lu)",
                            idx_path.c_str(), err);
            }
        }
    }

    if (!MoveFileExW(tmp_path.c_str(), dat_path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(tmp_path.c_str());
        NdeDebugLog(L"MigrateLegacyNdeToSqlite: MoveFileExW failed err=%lu", GetLastError());
        return false;
    }

    NdeDebugLog(L"MigrateLegacyNdeToSqlite: migrated %zu cols, %zu rows from %ls -> SQLite",
                cols.size(), migrated_rows, dat_path.c_str());
    return true;
}

} // namespace nde_sqlite
