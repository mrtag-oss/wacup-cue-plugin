#include "nde_engine.h"
#include "nde_abi.h"
#include "nde_legacy_import.h"
#include "nde_query.h"
#include "ndestring.h"

#include "../third_party/sqlite/sqlite3.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace nde_sqlite {

struct NdeTable;

namespace {

enum class HandleKind : uint32_t {
    Database = 0x4E444231u,
    Table    = 0x4E544231u,
    Scanner  = 0x4E534331u,
    Field    = 0x4E464C31u,
    Column   = 0x4E434F31u
};

std::mutex g_log_mutex;
std::once_flag g_log_once;
std::wstring g_log_path;
std::atomic<bool> g_log_enabled{false};

void InitLogPath() {
    std::call_once(g_log_once, []() {
        wchar_t buf[MAX_PATH] = {};
        DWORD n = GetEnvironmentVariableW(L"WACUP_NDE_LOG", buf, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            g_log_path.assign(buf, n);
            g_log_enabled.store(true, std::memory_order_release);
        }
    });
}

inline bool IsNdeLogEnabled() {
    InitLogPath();
    return g_log_enabled.load(std::memory_order_acquire);
}

bool EqualsNoCaseW(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), static_cast<int>(a.size()),
                                b.c_str(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

bool IsTextFieldType(uint8_t t) {
    return t == FIELD_STRING || t == FIELD_FILENAME;
}

bool IsInt64FieldType(uint8_t t) {
    return t == FIELD_INT64;
}

bool IsSupportedFieldType(uint8_t t) {
    return t == FIELD_STRING || t == FIELD_FILENAME ||
           t == FIELD_INTEGER || t == FIELD_DATETIME ||
           t == FIELD_LENGTH || t == FIELD_INT64 || t == FIELD_BOOLEAN;
}

void EnsureParentDirectoryExists(const std::wstring& path) {
    size_t pos = path.find_last_of(L"\\/");
    if (pos == std::wstring::npos || pos == 0) return;
    std::wstring dir = path.substr(0, pos);
    for (size_t i = 0; i < dir.size(); ++i) {
        if ((dir[i] == L'\\' || dir[i] == L'/') && i > 2) {
            std::wstring sub = dir.substr(0, i);
            CreateDirectoryW(sub.c_str(), nullptr);
        }
    }
    CreateDirectoryW(dir.c_str(), nullptr);
}

void TouchSqliteIdxMarker(const std::wstring& idx_path) {
    if (idx_path.empty()) return;
    if (GetFileAttributesW(idx_path.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    EnsureParentDirectoryExists(idx_path);
    HANDLE h = CreateFileW(idx_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        static const char kMarker[] = "NDE_SQLITE_IDX\r\n";
        DWORD wr = 0;
        WriteFile(h, kMarker, static_cast<DWORD>(sizeof(kMarker) - 1), &wr, nullptr);
        CloseHandle(h);
    }
}

std::string QuoteSqlIdent(const std::string& ident) {
    std::string out = "\"";
    for (char ch : ident) {
        if (ch == '"') out += "\"\"";
        else out.push_back(ch);
    }
    out += "\"";
    return out;
}

void FoldCaseKeyW(const wchar_t* s, size_t len, std::wstring& out) {
    if (!s || len == 0) {
        out.clear();
        return;
    }
    out.resize(len);
    bool ascii = true;
    for (size_t i = 0; i < len; ++i) {
        wchar_t ch = s[i];
        if (static_cast<uint16_t>(ch) >= 0x80) {
            ascii = false;
            break;
        }
        if (ch >= L'a' && ch <= L'z') ch = static_cast<wchar_t>(ch - (L'a' - L'A'));
        out[i] = ch;
    }
    if (!ascii) {
        int needed = LCMapStringW(LOCALE_INVARIANT, LCMAP_UPPERCASE,
                                  s, static_cast<int>(len), nullptr, 0);
        if (needed > 0) {
            out.resize(static_cast<size_t>(needed));
            LCMapStringW(LOCALE_INVARIANT, LCMAP_UPPERCASE,
                         s, static_cast<int>(len), &out[0], needed);
        } else {
            out.assign(s, len);
            CharUpperBuffW(&out[0], static_cast<DWORD>(out.size()));
        }
    }
}

std::wstring CanonicalPathKey(const std::wstring& path) {
    wchar_t full[MAX_PATH * 4] = {};
    DWORD n = GetFullPathNameW(path.c_str(), static_cast<DWORD>(sizeof(full) / sizeof(full[0])), full, nullptr);
    std::wstring key;
    if (n > 0 && n < sizeof(full) / sizeof(full[0])) {
        FoldCaseKeyW(full, n, key);
    } else {
        FoldCaseKeyW(path.c_str(), path.size(), key);
    }
    return key;
}

struct PathTracker {
    std::atomic<int> open_count{0};
    std::atomic<uint64_t> generation{1};
    std::mutex tracker_mtx;
    std::vector<nde_sqlite::NdeTable*> active_tables;
};

std::mutex g_path_trackers_mtx;
std::unordered_map<std::wstring, std::shared_ptr<PathTracker>> g_path_trackers;

std::shared_ptr<PathTracker> GetOrCreatePathTracker(const std::wstring& path_key) {
    std::lock_guard<std::mutex> lock(g_path_trackers_mtx);
    auto& sp = g_path_trackers[path_key];
    if (!sp) {
        sp = std::make_shared<PathTracker>();
    }
    sp->open_count.fetch_add(1, std::memory_order_acq_rel);
    return sp;
}

void PrunePathTrackerIfEmpty(const std::wstring& path_key, const std::shared_ptr<PathTracker>& sp) {
    if (!sp) return;
    std::lock_guard<std::mutex> lock(g_path_trackers_mtx);
    if (sp->open_count.load(std::memory_order_acquire) <= 0) {
        auto it = g_path_trackers.find(path_key);
        if (it != g_path_trackers.end() && it->second.get() == sp.get()) {
            g_path_trackers.erase(it);
        }
    }
}

struct RidBucket {
    int64_t first = 0;
    std::vector<int64_t> extra; // sorted ascending, all > first
};

struct MemTextIndex {
    std::unordered_map<std::wstring, RidBucket> key_to_rids;
    std::unordered_map<int64_t, std::wstring> rid_to_key;

    void Clear() {
        key_to_rids.clear();
        rid_to_key.clear();
    }

    void RemoveRid(int64_t rid) {
        auto rit = rid_to_key.find(rid);
        if (rit == rid_to_key.end()) return;
        auto kit = key_to_rids.find(rit->second);
        if (kit != key_to_rids.end()) {
            RidBucket& b = kit->second;
            if (b.first == rid) {
                if (b.extra.empty()) {
                    key_to_rids.erase(kit);
                } else {
                    b.first = b.extra.front();
                    b.extra.erase(b.extra.begin());
                }
            } else {
                auto vit = std::lower_bound(b.extra.begin(), b.extra.end(), rid);
                if (vit != b.extra.end() && *vit == rid) {
                    b.extra.erase(vit);
                }
            }
        }
        rid_to_key.erase(rit);
    }

    void Upsert(int64_t rid, const wchar_t* s, size_t len) {
        if (rid <= 0) return;
        if (!s || len == 0 || s[0] == L'\0') {
            RemoveRid(rid);
            return;
        }
        std::wstring key;
        FoldCaseKeyW(s, len, key);
        auto rit = rid_to_key.find(rid);
        if (rit != rid_to_key.end()) {
            if (rit->second == key) {
                return; // unchanged indexed value (common case on playcount/rating UPDATE)
            }
            RemoveRid(rid);
        }
        auto& b = key_to_rids[key];
        if (b.first == 0) {
            b.first = rid;
        } else if (rid < b.first) {
            b.extra.insert(b.extra.begin(), b.first);
            b.first = rid;
        } else if (rid > b.first) {
            auto vit = std::lower_bound(b.extra.begin(), b.extra.end(), rid);
            if (vit == b.extra.end() || *vit != rid) {
                b.extra.insert(vit, rid);
            }
        }
        rid_to_key[rid] = std::move(key);
    }

    void AppendSorted(int64_t rid, const wchar_t* s, size_t len) {
        if (rid <= 0 || !s || len == 0 || s[0] == L'\0') return;
        std::wstring key;
        FoldCaseKeyW(s, len, key);
        auto& b = key_to_rids[key];
        if (b.first == 0) {
            b.first = rid;
        } else {
            b.extra.push_back(rid);
        }
        rid_to_key[rid] = std::move(key);
    }

    int64_t FindFirstAtOrAfter(const wchar_t* s, size_t len, int64_t min_rid, std::wstring& scratch) const {
        FoldCaseKeyW(s, len, scratch);
        auto it = key_to_rids.find(scratch);
        if (it == key_to_rids.end()) return -1;
        const RidBucket& b = it->second;
        if (b.first >= min_rid) return b.first;
        auto vit = std::lower_bound(b.extra.begin(), b.extra.end(), min_rid);
        if (vit != b.extra.end()) return *vit;
        return -1;
    }
};

} // namespace

void NdeDebugLog(const wchar_t* fmt, ...) {
    InitLogPath();
    if (!g_log_enabled.load(std::memory_order_acquire) || !fmt) return;
    std::lock_guard<std::mutex> lock(g_log_mutex);
    if (g_log_path.empty()) return;

    wchar_t msg[1024] = {};
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf(msg, 1023, fmt, ap);
    va_end(ap);

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t line[1200] = {};
    _snwprintf(line, 1199, L"[%02u:%02u:%02u.%03u][tid=%lu] %ls\r\n",
               st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
               GetCurrentThreadId(), msg);

    std::string utf8 = WideToUtf8(line, std::wcslen(line));
    HANDLE h = CreateFileW(g_log_path.c_str(), FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        WriteFile(h, utf8.data(), static_cast<DWORD>(utf8.size()), &wr, nullptr);
        CloseHandle(h);
    }
}

void FlushNdeDebugLog() {}

struct NdeColumnField {
    HandleKind kind = HandleKind::Column;
    uint8_t id = 0;
    uint8_t data_type = FIELD_UNKNOWN;
    std::wstring name;
    std::string name_utf8;
    std::string sql_col;
    wchar_t* name_nde = nullptr; // genuine refcounted ndestring

    NdeColumnField(uint8_t cid, uint8_t dtype, const std::wstring& cname)
        : id(cid),
          data_type(dtype),
          name(cname),
          name_utf8(WideToUtf8(cname)),
          sql_col("c_" + std::to_string(cid)),
          name_nde(NDE_String_WcsDup(cname.c_str())) {}

    ~NdeColumnField() {
        kind = static_cast<HandleKind>(0);
        if (name_nde) {
            NDE_String_Release(name_nde);
            name_nde = nullptr;
        }
    }
};

struct NdeField {
    HandleKind kind = HandleKind::Field;
    uint8_t id = 0;
    uint8_t type = FIELD_UNKNOWN;
    wchar_t* str_val = nullptr; // genuine refcounted ndestring (for STRING / FILENAME)
    int32_t int_val = 0;
    int64_t int64_val = 0;

    NdeField(uint8_t fid, uint8_t ftype) : id(fid), type(ftype) {}
    ~NdeField() {
        kind = static_cast<HandleKind>(0);
        if (str_val) {
            NDE_String_Release(str_val);
            str_val = nullptr;
        }
    }
};

struct NdeScanner;

struct NdeTable {
    HandleKind kind = HandleKind::Table;
    std::recursive_mutex mtx;
    sqlite3* db = nullptr;
    std::wstring dat_path;
    std::wstring idx_path;
    bool in_tx = false;
    int dirty_writes = 0;
    bool schema_dirty = false;
    int64_t record_count = 0;
    int16_t error_count = 0;

    std::vector<std::unique_ptr<NdeColumnField>> columns;
    NdeColumnField* col_by_id[256] = {};
    std::vector<ColumnDef> col_defs_cache;
    std::unordered_set<uint8_t> persisted_cols;
    std::unordered_set<uint8_t> indexed_cols;

    sqlite3_stmt* stmt_load_row = nullptr;
    std::vector<uint8_t> load_col_ids;
    sqlite3_stmt* stmt_update_row = nullptr;
    std::vector<uint8_t> update_col_ids;
    sqlite3_stmt* stmt_delete_row = nullptr;
    std::unordered_map<uint32_t, sqlite3_stmt*> stmt_locate_cache;

    std::wstring path_key;
    std::shared_ptr<PathTracker> path_tracker;
    uint64_t mem_index_gen = 0;
    uint64_t last_count_gen = 0;
    uint64_t local_mutation_seq = 0;
    std::unordered_map<uint8_t, MemTextIndex> mem_text_indexes;
    std::wstring lookup_key_scratch;

    uint64_t CurrentMutationSeq() const {
        uint64_t g = path_tracker ? path_tracker->generation.load(std::memory_order_acquire) : 0;
        return local_mutation_seq + g;
    }

    std::unique_ptr<NdeScanner> default_scanner;
    std::vector<NdeScanner*> attached_scanners;

    ~NdeTable();

    bool ExecSql(const std::string& sql) {
        if (!db) return false;
        char* err = nullptr;
        int rc = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &err);
        if (rc != SQLITE_OK) {
            NdeDebugLog(L"SQL error (%d): %hs | SQL=%hs", rc, err ? err : "?", sql.c_str());
        }
        if (err) sqlite3_free(err);
        return rc == SQLITE_OK;
    }

    void FinalizeCachedStatements() {
        if (stmt_load_row) {
            sqlite3_finalize(stmt_load_row);
            stmt_load_row = nullptr;
        }
        load_col_ids.clear();
        if (stmt_update_row) {
            sqlite3_finalize(stmt_update_row);
            stmt_update_row = nullptr;
        }
        update_col_ids.clear();
        if (stmt_delete_row) {
            sqlite3_finalize(stmt_delete_row);
            stmt_delete_row = nullptr;
        }
        for (auto& kv : stmt_locate_cache) {
            if (kv.second) sqlite3_finalize(kv.second);
        }
        stmt_locate_cache.clear();
    }

    void BuildMemIndexForColumn(uint8_t cid) {
        if (!db) return;
        NdeColumnField* col = col_by_id[cid];
        if (!col || !IsTextFieldType(col->data_type) || persisted_cols.count(cid) == 0) {
            mem_text_indexes.erase(cid);
            return;
        }
        MemTextIndex& idx = mem_text_indexes[cid];
        idx.Clear();
        std::string sql = "SELECT _rid, " + col->sql_col + " FROM nde_records WHERE " +
                          col->sql_col + " IS NOT NULL AND " + col->sql_col + " != '' ORDER BY _rid ASC;";
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                int64_t rid = sqlite3_column_int64(st, 0);
                const char* txt = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                int bytes = sqlite3_column_bytes(st, 1);
                if (txt && bytes > 0) {
                    std::wstring ws = Utf8ToWide(txt, bytes);
                    if (!ws.empty()) {
                        idx.AppendSorted(rid, ws.c_str(), ws.size());
                    }
                }
            }
            sqlite3_finalize(st);
        }
    }

    void RebuildMemIndexes() {
        mem_text_indexes.clear();
        if (!db) return;
        for (uint8_t cid : indexed_cols) {
            BuildMemIndexForColumn(cid);
        }
        if (path_tracker) {
            mem_index_gen = path_tracker->generation.load(std::memory_order_acquire);
        }
    }

    void NoteLocalMutation() {
        ++local_mutation_seq;
        if (path_tracker) {
            uint64_t prev_gen = path_tracker->generation.fetch_add(1, std::memory_order_acq_rel);
            if (path_tracker->open_count.load(std::memory_order_acquire) == 1) {
                if (prev_gen == mem_index_gen) {
                    mem_index_gen = prev_gen + 1;
                }
                if (prev_gen == last_count_gen) {
                    last_count_gen = prev_gen + 1;
                }
            }
        }
    }

    bool CanUseMemIndex() {
        if (!path_tracker) return true;
        if (path_tracker->open_count.load(std::memory_order_acquire) != 1) {
            return false;
        }
        uint64_t cur_gen = path_tracker->generation.load(std::memory_order_acquire);
        if (cur_gen != mem_index_gen) {
            RebuildMemIndexes();
        }
        return true;
    }

    void BeginTxIfNeeded() {
        if (!db || in_tx) return;
        // Only batch writes inside a transaction when we are the sole open handle for this file.
        if (path_tracker && path_tracker->open_count.load(std::memory_order_acquire) > 1) {
            return;
        }
        if (ExecSql("BEGIN IMMEDIATE;")) {
            in_tx = true;
            dirty_writes = 0;
        }
    }

    void MaybeFlushBatchTx() {
        if (!in_tx) return;
        if (dirty_writes >= 256 ||
            (path_tracker && path_tracker->open_count.load(std::memory_order_acquire) > 1)) {
            CommitTxIfActive();
        }
    }

    bool CommitTxIfActive() {
        if (!db || !in_tx) return true;
        bool had_writes = (dirty_writes > 0);
        if (!ExecSql("COMMIT;")) {
            ExecSql("ROLLBACK;");
            in_tx = false;
            dirty_writes = 0;
            mem_index_gen = 0;
            last_count_gen = 0;
            RefreshRecordCount();
            return false;
        }
        in_tx = false;
        dirty_writes = 0;
        if (had_writes) {
            NoteLocalMutation();
        }
        return true;
    }

    void RebuildColDefsCache() {
        col_defs_cache.clear();
        col_defs_cache.reserve(columns.size());
        for (const auto& c : columns) {
            ColumnDef cd;
            cd.id = c->id;
            cd.type = c->data_type;
            cd.name = c->name;
            cd.name_utf8 = c->name_utf8;
            cd.sql_col = c->sql_col;
            col_defs_cache.push_back(std::move(cd));
        }
    }

    bool EnsureStatementsPrepared() {
        if (!db) return false;
        if (!stmt_delete_row) {
            if (sqlite3_prepare_v2(db, "DELETE FROM nde_records WHERE _rid = ?;", -1, &stmt_delete_row, nullptr) != SQLITE_OK) {
                return false;
            }
        }
        if (!stmt_load_row && !columns.empty()) {
            load_col_ids.clear();
            std::string sql = "SELECT ";
            bool first = true;
            for (const auto& c : columns) {
                if (persisted_cols.count(c->id) == 0) continue;
                if (!first) sql += ", ";
                sql += c->sql_col;
                load_col_ids.push_back(c->id);
                first = false;
            }
            if (!load_col_ids.empty()) {
                sql += " FROM nde_records WHERE _rid = ?;";
                if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt_load_row, nullptr) != SQLITE_OK) {
                    stmt_load_row = nullptr;
                    load_col_ids.clear();
                    return false;
                }
            }
        }
        if (!stmt_update_row && !columns.empty()) {
            update_col_ids.clear();
            std::string sql = "UPDATE nde_records SET ";
            for (const auto& c : columns) {
                if (persisted_cols.count(c->id) == 0) continue;
                if (!update_col_ids.empty()) sql += ", ";
                sql += c->sql_col + " = ?";
                update_col_ids.push_back(c->id);
            }
            if (!update_col_ids.empty()) {
                sql += " WHERE _rid = ?;";
                if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt_update_row, nullptr) != SQLITE_OK) {
                    stmt_update_row = nullptr;
                    update_col_ids.clear();
                    return false;
                }
            }
        }
        return true;
    }

    void RefreshReadableView() {
        if (!db || persisted_cols.empty()) return;
        ExecSql("DROP VIEW IF EXISTS nde_view;");
        std::string sql = "CREATE VIEW nde_view AS SELECT _rid";
        std::unordered_set<std::string> used_names;
        for (const auto& c : columns) {
            if (persisted_cols.count(c->id) == 0) continue;
            std::string alias = c->name_utf8.empty() ? c->sql_col : c->name_utf8;
            std::string lower_alias = alias;
            std::transform(lower_alias.begin(), lower_alias.end(), lower_alias.begin(),
                           [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
            if (lower_alias == "_rid" || used_names.count(lower_alias) > 0) {
                alias = c->sql_col;
            }
            used_names.insert(lower_alias);
            sql += ", " + c->sql_col + " AS " + QuoteSqlIdent(alias);
        }
        sql += " FROM nde_records;";
        ExecSql(sql);
    }

    void ResyncPersistedColsFromSqlite() {
        if (!db) return;
        persisted_cols.clear();
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "PRAGMA table_info(nde_records);", -1, &st, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                const char* cname = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                if (cname && cname[0] == 'c' && cname[1] == '_') {
                    int cid = std::atoi(cname + 2);
                    if (cid >= 0 && cid <= 255) {
                        persisted_cols.insert(static_cast<uint8_t>(cid));
                    }
                }
            }
            sqlite3_finalize(st);
        }
    }

    void PersistPendingColumns() {
        if (!db || !schema_dirty) return;
        CommitTxIfActive();
        FinalizeCachedStatements();

        BeginTxIfNeeded();
        bool any_alter_failed = false;
        bool meta_ok = false;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO nde_columns (id, name, type) VALUES (?, ?, ?);", -1, &st, nullptr) == SQLITE_OK) {
            meta_ok = true;
            for (const auto& c : columns) {
                sqlite3_reset(st);
                sqlite3_bind_int(st, 1, c->id);
                sqlite3_bind_text(st, 2, c->name_utf8.c_str(), static_cast<int>(c->name_utf8.size()), SQLITE_TRANSIENT);
                sqlite3_bind_int(st, 3, c->data_type);
                if (sqlite3_step(st) != SQLITE_DONE) {
                    meta_ok = false;
                }

                if (persisted_cols.count(c->id) == 0) {
                    std::string alter = "ALTER TABLE nde_records ADD COLUMN " + c->sql_col +
                                        (IsTextFieldType(c->data_type) ? " TEXT;" : " INTEGER;");
                    if (ExecSql(alter)) {
                        persisted_cols.insert(c->id);
                    } else {
                        any_alter_failed = true;
                    }
                }
            }
            sqlite3_finalize(st);
        }
        if (any_alter_failed) {
            ResyncPersistedColsFromSqlite();
        }
        RefreshReadableView();
        if (!CommitTxIfActive()) {
            meta_ok = false;
            ResyncPersistedColsFromSqlite();
        }
        RebuildColDefsCache();
        bool all_persisted = meta_ok;
        for (const auto& cd : col_defs_cache) {
            if (persisted_cols.count(cd.id) == 0) {
                all_persisted = false;
                break;
            }
        }
        schema_dirty = !all_persisted;
        ++local_mutation_seq;
    }

    void RefreshRecordCount() {
        if (!db) {
            record_count = 0;
            last_count_gen = 0;
            return;
        }
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM nde_records;", -1, &st, nullptr) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) {
                record_count = sqlite3_column_int64(st, 0);
                if (path_tracker) {
                    last_count_gen = path_tracker->generation.load(std::memory_order_acquire);
                }
            }
            sqlite3_finalize(st);
        }
    }

    void Sync(bool checkpoint_truncate = true) {
        std::lock_guard<std::recursive_mutex> lock(mtx);
        if (!db) return;
        if (schema_dirty) {
            PersistPendingColumns();
        }
        CommitTxIfActive();
        if (checkpoint_truncate) {
            int log_frames = 0, ckpt_frames = 0;
            sqlite3_wal_checkpoint_v2(db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, &log_frames, &ckpt_frames);
        }
    }

    void Close();
};

struct PrefetchedCell {
    uint8_t id = 0;
    uint8_t type = FIELD_UNKNOWN;
    std::string utf8_val;
    int32_t int_val = 0;
    int64_t int64_val = 0;
};

struct PrefetchedRow {
    int64_t rid = 0;
    std::vector<PrefetchedCell> cells;
};

struct NdeScanner {
    static constexpr int kPrefetchChunkSize = 512;

    HandleKind kind = HandleKind::Scanner;
    NdeTable* table = nullptr;
    bool keep_filters_mode = false;

    std::wstring query_str;
    CompiledQuery compiled_query;
    bool has_valid_query = false;
    bool query_bad = false;

    std::vector<int64_t> rowids;
    int64_t cursor_idx = -1;
    bool eof = true;

    // Chunked streaming prefetch cache (keyset-paginated by _rid > last_fetched_rid,
    // releasing SQLite read locks immediately after each chunk).
    std::vector<PrefetchedRow> chunk_rows;
    int64_t chunk_start_idx = -1;
    uint64_t chunk_mutation_seq = 0;
    int64_t last_fetched_rid = 0;
    bool has_more_chunks = false;

    // Lazy per-field materialization state for current row when backed by chunk_rows.
    const PrefetchedRow* active_prefetch_row = nullptr;
    uint64_t materialized_mask[4] = {};
    bool fields_materialized = true;

    bool has_record = false;
    bool is_new = false;
    bool is_editing = false;
    bool is_deleted = false;
    int64_t current_rid = -1;
    std::vector<std::unique_ptr<NdeField>> fields;

    explicit NdeScanner(NdeTable* tbl, bool keep_filters = false)
        : table(tbl), keep_filters_mode(keep_filters) {}

    ~NdeScanner() {
        ClearRecord();
        InvalidateChunkCache();
        kind = static_cast<HandleKind>(0);
    }

    bool IsFieldMaterialized(uint8_t id) const {
        return (materialized_mask[id >> 6] & (1ULL << (id & 63))) != 0;
    }

    void MarkFieldMaterialized(uint8_t id) {
        materialized_mask[id >> 6] |= (1ULL << (id & 63));
    }

    void InvalidateChunkCache() {
        if (active_prefetch_row) {
            MaterializeAllFields();
        }
        chunk_rows.clear();
        chunk_start_idx = -1;
        chunk_mutation_seq = 0;
    }

    void ClearRecord() {
        active_prefetch_row = nullptr;
        std::memset(materialized_mask, 0, sizeof(materialized_mask));
        fields_materialized = true;
        fields.clear();
        has_record = false;
        is_new = false;
        is_editing = false;
        is_deleted = false;
        current_rid = -1;
    }

    NdeField* FindField(uint8_t id) const {
        for (const auto& f : fields) {
            if (f->id == id) return f.get();
        }
        return nullptr;
    }

    std::unique_ptr<NdeField> BuildFieldFromCell(const PrefetchedCell& cell) const {
        auto f = std::make_unique<NdeField>(cell.id, cell.type);
        if (IsTextFieldType(cell.type)) {
            if (!cell.utf8_val.empty()) {
                std::wstring ws = Utf8ToWide(cell.utf8_val.data(), static_cast<int>(cell.utf8_val.size()));
                if (!ws.empty()) {
                    f->str_val = NDE_String_WcsDup(ws.c_str());
                }
            }
            if (!f->str_val) {
                return nullptr;
            }
        } else if (IsInt64FieldType(cell.type)) {
            f->int64_val = cell.int64_val;
        } else {
            f->int_val = cell.int_val;
        }
        return f;
    }

    NdeField* GetOrMaterializeField(uint8_t id) {
        if (NdeField* existing = FindField(id)) {
            return existing;
        }
        if (fields_materialized || !active_prefetch_row || IsFieldMaterialized(id)) {
            return nullptr;
        }
        MarkFieldMaterialized(id);
        for (const auto& cell : active_prefetch_row->cells) {
            if (cell.id == id) {
                auto f = BuildFieldFromCell(cell);
                if (!f) return nullptr;
                NdeField* raw = f.get();
                fields.push_back(std::move(f));
                return raw;
            }
        }
        return nullptr;
    }

    void MaterializeAllFields() {
        if (fields_materialized || !active_prefetch_row) {
            active_prefetch_row = nullptr;
            fields_materialized = true;
            return;
        }
        const PrefetchedRow* row = active_prefetch_row;
        active_prefetch_row = nullptr;
        fields_materialized = true;
        fields.reserve(row->cells.size());
        for (const auto& cell : row->cells) {
            if (IsFieldMaterialized(cell.id)) continue;
            MarkFieldMaterialized(cell.id);
            auto f = BuildFieldFromCell(cell);
            if (f) {
                fields.push_back(std::move(f));
            }
        }
    }

    void BindCompiledParams(sqlite3_stmt* st, int start_idx) const {
        int idx = start_idx;
        for (const auto& p : compiled_query.params) {
            if (p.kind == SqlBindParam::Kind::Text) {
                sqlite3_bind_text(st, idx++, p.text.c_str(), static_cast<int>(p.text.size()), SQLITE_TRANSIENT);
            } else {
                sqlite3_bind_int64(st, idx++, p.i64);
            }
        }
    }

    bool LoadFromPrefetchedRow(const PrefetchedRow& row) {
        ClearRecord();
        current_rid = row.rid;
        has_record = true;
        active_prefetch_row = &row;
        std::memset(materialized_mask, 0, sizeof(materialized_mask));
        fields_materialized = false;
        return true;
    }

    bool LoadRowByRid(int64_t rid) {
        ClearRecord();
        if (!table || !table->db || rid <= 0) return false;
        if (table->schema_dirty) table->PersistPendingColumns();
        if (!table->EnsureStatementsPrepared()) return false;

        current_rid = rid;
        has_record = true;

        if (!table->stmt_load_row) {
            return true;
        }

        sqlite3_stmt* st = table->stmt_load_row;
        sqlite3_reset(st);
        sqlite3_clear_bindings(st);
        sqlite3_bind_int64(st, 1, rid);

        int rc = sqlite3_step(st);
        if (rc != SQLITE_ROW) {
            sqlite3_reset(st);
            ClearRecord();
            return false;
        }

        const size_t ncols = table->load_col_ids.size();
        fields.reserve(ncols);
        for (size_t i = 0; i < ncols; ++i) {
            int col_idx = static_cast<int>(i);
            int stype = sqlite3_column_type(st, col_idx);
            if (stype == SQLITE_NULL) continue;

            uint8_t cid = table->load_col_ids[i];
            NdeColumnField* col = table->col_by_id[cid];
            if (!col) continue;

            auto f = std::make_unique<NdeField>(cid, col->data_type);
            if (IsTextFieldType(col->data_type)) {
                const char* txt = reinterpret_cast<const char*>(sqlite3_column_text(st, col_idx));
                int bytes = sqlite3_column_bytes(st, col_idx);
                if (txt && bytes > 0) {
                    std::wstring ws = Utf8ToWide(txt, bytes);
                    if (!ws.empty()) {
                        f->str_val = NDE_String_WcsDup(ws.c_str());
                    }
                }
                if (!f->str_val) {
                    continue; // treat empty string as absent just like NDE
                }
            } else if (IsInt64FieldType(col->data_type)) {
                f->int64_val = sqlite3_column_int64(st, col_idx);
            } else {
                f->int_val = sqlite3_column_int(st, col_idx);
            }
            fields.push_back(std::move(f));
        }

        sqlite3_reset(st);
        return true;
    }

    // Fetches up to kPrefetchChunkSize rows with _rid > last_fetched_rid and appends them to rowids.
    // Returns false ONLY if aborted via killswitch; sets has_more_chunks=false when exhausted.
    bool FetchNextChunk(int* killswitch) {
        if (active_prefetch_row) {
            MaterializeAllFields();
        }
        chunk_rows.clear();
        chunk_start_idx = -1;
        chunk_mutation_seq = 0;

        if (!table || !table->db || query_bad || !has_more_chunks) {
            has_more_chunks = false;
            return true;
        }
        if (killswitch && *killswitch != 0) {
            return false;
        }
        if (table->schema_dirty) table->PersistPendingColumns();

        std::vector<uint8_t> col_ids;
        col_ids.reserve(table->columns.size());
        std::string sql = "SELECT _rid";
        for (const auto& c : table->columns) {
            if (table->persisted_cols.count(c->id) == 0) continue;
            sql += ", ";
            sql += c->sql_col;
            col_ids.push_back(c->id);
        }
        sql += " FROM nde_records WHERE ";
        if (!compiled_query.where_sql.empty()) {
            sql += "(" + compiled_query.where_sql + ") AND ";
        }
        sql += "_rid > ? ORDER BY _rid ASC LIMIT " + std::to_string(kPrefetchChunkSize) + ";";

        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(table->db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
            NdeDebugLog(L"FetchNextChunk prepare failed: %hs | SQL=%hs", sqlite3_errmsg(table->db), sql.c_str());
            has_more_chunks = false;
            return true;
        }
        BindCompiledParams(st, 1);
        sqlite3_bind_int64(st, static_cast<int>(compiled_query.params.size()) + 1, last_fetched_rid);

        const int64_t start_idx = static_cast<int64_t>(rowids.size());
        chunk_rows.reserve(static_cast<size_t>(kPrefetchChunkSize));
        int fetched = 0;
        bool aborted = false;
        const size_t ncols = col_ids.size();

        while (true) {
            if (killswitch && (fetched & 0x3F) == 0 && *killswitch != 0) {
                aborted = true;
                break;
            }
            int rc = sqlite3_step(st);
            if (rc != SQLITE_ROW) break;

            int64_t rid = sqlite3_column_int64(st, 0);
            PrefetchedRow prow;
            prow.rid = rid;
            prow.cells.reserve(ncols);
            for (size_t i = 0; i < ncols; ++i) {
                int col_idx = static_cast<int>(i + 1);
                if (sqlite3_column_type(st, col_idx) == SQLITE_NULL) continue;
                uint8_t cid = col_ids[i];
                NdeColumnField* col = table->col_by_id[cid];
                if (!col) continue;

                PrefetchedCell cell;
                cell.id = cid;
                cell.type = col->data_type;
                if (IsTextFieldType(col->data_type)) {
                    const char* txt = reinterpret_cast<const char*>(sqlite3_column_text(st, col_idx));
                    int bytes = sqlite3_column_bytes(st, col_idx);
                    if (!txt || bytes <= 0) continue;
                    cell.utf8_val.assign(txt, static_cast<size_t>(bytes));
                } else if (IsInt64FieldType(col->data_type)) {
                    cell.int64_val = sqlite3_column_int64(st, col_idx);
                } else {
                    cell.int_val = sqlite3_column_int(st, col_idx);
                }
                prow.cells.push_back(std::move(cell));
            }

            last_fetched_rid = rid;
            rowids.push_back(rid);
            chunk_rows.push_back(std::move(prow));
            ++fetched;
        }
        sqlite3_finalize(st);

        if (aborted) {
            // Roll back partial chunk rowids so subsequent calls stay consistent
            rowids.resize(static_cast<size_t>(start_idx));
            chunk_rows.clear();
            return false;
        }

        if (fetched > 0) {
            chunk_start_idx = start_idx;
            chunk_mutation_seq = table->CurrentMutationSeq();
        }
        has_more_chunks = (fetched == kPrefetchChunkSize);
        return true;
    }

    bool TryLoadFromChunk(int64_t idx) {
        if (!table || chunk_rows.empty() || chunk_start_idx < 0) return false;
        if (chunk_mutation_seq != table->CurrentMutationSeq()) return false;
        if (idx < chunk_start_idx) return false;
        int64_t off = idx - chunk_start_idx;
        if (off >= static_cast<int64_t>(chunk_rows.size())) return false;
        return LoadFromPrefetchedRow(chunk_rows[static_cast<size_t>(off)]);
    }

    bool LoadCurrentOrAdvanceForward(int* killswitch = nullptr) {
        while (true) {
            while (cursor_idx >= 0 && cursor_idx < static_cast<int64_t>(rowids.size())) {
                if (TryLoadFromChunk(cursor_idx)) {
                    eof = false;
                    return true;
                }
                if (LoadRowByRid(rowids[static_cast<size_t>(cursor_idx)])) {
                    eof = false;
                    return true;
                }
                ++cursor_idx;
            }
            if (cursor_idx >= static_cast<int64_t>(rowids.size()) && has_more_chunks) {
                if (!FetchNextChunk(killswitch)) {
                    return false; // aborted via killswitch
                }
                if (cursor_idx < static_cast<int64_t>(rowids.size())) {
                    continue;
                }
            }
            break;
        }
        eof = true;
        ClearRecord();
        return false;
    }

    bool LoadCurrentOrAdvanceBackward() {
        while (cursor_idx >= 0 && cursor_idx < static_cast<int64_t>(rowids.size())) {
            if (TryLoadFromChunk(cursor_idx)) {
                eof = false;
                return true;
            }
            if (LoadRowByRid(rowids[static_cast<size_t>(cursor_idx)])) {
                eof = false;
                return true;
            }
            --cursor_idx;
        }
        cursor_idx = -1;
        eof = true;
        ClearRecord();
        return false;
    }

    void RunFirst(int* killswitch) {
        ClearRecord();
        InvalidateChunkCache();
        rowids.clear();
        cursor_idx = -1;
        last_fetched_rid = 0;
        has_more_chunks = false;
        eof = true;

        if (!table || !table->db || query_bad) return;
        if (table->schema_dirty) table->PersistPendingColumns();

        has_more_chunks = true;
        bool ok = FetchNextChunk(killswitch);

        if (IsNdeLogEnabled()) {
            NdeDebugLog(L"RunFirst('%ls'): q='%ls' -> first_chunk=%zu%ls%ls",
                        table->dat_path.c_str(), query_str.c_str(), rowids.size(),
                        has_more_chunks ? L"+" : L"",
                        ok ? L"" : L" (aborted)");
        }

        if (!ok || rowids.empty()) {
            rowids.clear();
            InvalidateChunkCache();
            has_more_chunks = false;
            cursor_idx = 0;
            eof = true;
            return;
        }
        cursor_idx = 0;
        LoadCurrentOrAdvanceForward(killswitch);
    }

    int LocateValue(uint8_t col_id, int from, bool is_string, const wchar_t* str_val, int int_val, int* ns) {
        if (IsValidPointer(ns)) *ns = 0;
        else ns = nullptr;
        if (is_string && !IsValidPointer(str_val)) str_val = nullptr;
        if (!table || !table->db) return 0;
        if (table->schema_dirty) table->PersistPendingColumns();

        NdeColumnField* col = table->col_by_id[col_id];
        if (!col || table->persisted_cols.count(col_id) == 0) {
            eof = true;
            ClearRecord();
            return 0;
        }

        // Winamp/WACUP NDE Locate* searches the table index directly across all rows,
        // independent of any previous Query filter set on this scanner.
        int64_t min_rid = (from == FIRST_RECORD || from < 0) ? 0 : static_cast<int64_t>(from);
        int64_t found_rid = -1;

        bool handled_by_mem = false;
        if (is_string && str_val && str_val[0] && table->CanUseMemIndex()) {
            auto mit = table->mem_text_indexes.find(col_id);
            if (mit != table->mem_text_indexes.end()) {
                found_rid = mit->second.FindFirstAtOrAfter(str_val, std::wcslen(str_val),
                                                           min_rid, table->lookup_key_scratch);
                handled_by_mem = true;
            }
        }

        if (!handled_by_mem) {
            bool is_empty = (is_string && (!str_val || !str_val[0]));
            bool ascii = true;
            if (is_string && !is_empty) {
                for (const wchar_t* p = str_val; *p; ++p) {
                    if (static_cast<uint16_t>(*p) >= 0x80) { ascii = false; break; }
                }
            }
            uint32_t cache_key = (static_cast<uint32_t>(col_id) << 3) |
                                 (is_string ? 4u : 0u) |
                                 (is_empty ? 2u : 0u) |
                                 (ascii ? 1u : 0u);
            sqlite3_stmt* st = nullptr;
            auto cit = table->stmt_locate_cache.find(cache_key);
            if (cit != table->stmt_locate_cache.end()) {
                st = cit->second;
            } else {
                std::string sql = "SELECT _rid FROM nde_records WHERE ";
                if (is_string) {
                    if (is_empty) {
                        sql += "(" + col->sql_col + " IS NULL OR " + col->sql_col + " = '')";
                    } else {
                        sql += "(" + col->sql_col + (ascii ? " = ? COLLATE NOCASE)" : " = ? COLLATE NDE_NOCASE)");
                    }
                } else {
                    sql += "(" + col->sql_col + " = ?)";
                }
                sql += " AND _rid >= ? ORDER BY _rid ASC LIMIT 1;";
                if (sqlite3_prepare_v2(table->db, sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
                    NdeDebugLog(L"LocateValue prepare failed: %hs | SQL=%hs", sqlite3_errmsg(table->db), sql.c_str());
                    return 0;
                }
                table->stmt_locate_cache[cache_key] = st;
            }

            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
            int bidx = 1;
            if (is_string) {
                if (!is_empty) {
                    std::string u8 = WideToUtf8(str_val, std::wcslen(str_val));
                    sqlite3_bind_text(st, bidx++, u8.c_str(), static_cast<int>(u8.size()), SQLITE_TRANSIENT);
                }
            } else {
                sqlite3_bind_int(st, bidx++, int_val);
            }
            sqlite3_bind_int64(st, bidx++, min_rid);

            if (sqlite3_step(st) == SQLITE_ROW) {
                found_rid = sqlite3_column_int64(st, 0);
            }
            sqlite3_reset(st);
        }

        if (IsNdeLogEnabled()) {
            NdeDebugLog(L"LocateValue('%ls', col=%u, from=%d, val='%ls'/%d) -> rid=%lld",
                        table->dat_path.c_str(), static_cast<unsigned>(col_id), from,
                        (is_string && str_val) ? str_val : L"", int_val, static_cast<long long>(found_rid));
        }
        if (found_rid <= 0) {
            InvalidateChunkCache();
            has_more_chunks = false;
            rowids.clear();
            cursor_idx = 0;
            eof = true;
            ClearRecord();
            return 0;
        }

        InvalidateChunkCache();
        has_more_chunks = false;
        rowids.clear();
        rowids.push_back(found_rid);
        cursor_idx = 0;
        eof = false;
        if (!LoadRowByRid(found_rid)) {
            rowids.clear();
            cursor_idx = 0;
            eof = true;
            if (ns) *ns = 0;
            return 0;
        }
        if (ns) *ns = static_cast<int>(found_rid);
        return 1;
    }
};

NdeTable::~NdeTable() {
    Close();
    kind = static_cast<HandleKind>(0);
}

void NdeTable::Close() {
    // 1. Flush any pending writes before detaching from PathTracker (lock order: never hold mtx while locking tracker_mtx)
    {
        std::lock_guard<std::recursive_mutex> lock(mtx);
        Sync(true);
    }
    if (path_tracker) {
        auto sp = path_tracker;
        {
            std::lock_guard<std::mutex> tlock(sp->tracker_mtx);
            auto it = std::find(sp->active_tables.begin(), sp->active_tables.end(), this);
            if (it != sp->active_tables.end()) {
                sp->active_tables.erase(it);
            }
            sp->open_count.fetch_sub(1, std::memory_order_acq_rel);
        }
        path_tracker.reset();
        PrunePathTrackerIfEmpty(path_key, sp);
    }

    std::lock_guard<std::recursive_mutex> lock(mtx);
    Sync(true);
    FinalizeCachedStatements();

    for (NdeScanner* sc : attached_scanners) {
        if (sc) {
            sc->InvalidateChunkCache();
            sc->has_more_chunks = false;
            sc->table = nullptr;
        }
    }
    attached_scanners.clear();
    if (default_scanner) {
        default_scanner->table = nullptr;
        default_scanner.reset();
    }
    if (db) {
        sqlite3_close(db);
        db = nullptr;
    }
    columns.clear();
    std::memset(col_by_id, 0, sizeof(col_by_id));
    col_defs_cache.clear();
    persisted_cols.clear();
    indexed_cols.clear();
    mem_text_indexes.clear();
    mem_index_gen = 0;
    last_count_gen = 0;
    record_count = 0;
}

struct NdeDatabase {
    HandleKind kind = HandleKind::Database;
    std::mutex mtx;
    std::vector<NdeTable*> open_tables;

    ~NdeDatabase() {
        kind = static_cast<HandleKind>(0);
    }
};

namespace {

NdeTable* AsTable(void* p) {
    if (!IsValidPointer(p)) return nullptr;
    auto* t = static_cast<NdeTable*>(p);
    return (t->kind == HandleKind::Table) ? t : nullptr;
}

NdeScanner* ResolveScanner(void* p) {
    if (!IsValidPointer(p)) return nullptr;
    HandleKind k = *static_cast<HandleKind*>(p);
    if (k == HandleKind::Scanner) return static_cast<NdeScanner*>(p);
    if (k == HandleKind::Table) {
        auto* t = static_cast<NdeTable*>(p);
        return t->default_scanner.get();
    }
    return nullptr;
}

NdeField* AsField(void* p) {
    if (!IsValidPointer(p)) return nullptr;
    auto* f = static_cast<NdeField*>(p);
    return (f->kind == HandleKind::Field) ? f : nullptr;
}

NdeColumnField* AsColumn(void* p) {
    if (!IsValidPointer(p)) return nullptr;
    auto* c = static_cast<NdeColumnField*>(p);
    return (c->kind == HandleKind::Column) ? c : nullptr;
}

NdeDatabase* AsDatabase(void* p) {
    if (!IsValidPointer(p)) return nullptr;
    auto* d = static_cast<NdeDatabase*>(p);
    return (d->kind == HandleKind::Database) ? d : nullptr;
}

bool LoadExistingTableMetadata(NdeTable* tbl) {
    if (!tbl || !tbl->db) return false;

    // 1. Discover existing columns in nde_records via PRAGMA table_info
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(tbl->db, "PRAGMA table_info(nde_records);", -1, &st, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                const char* cname = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                if (cname && cname[0] == 'c' && cname[1] == '_') {
                    int cid = std::atoi(cname + 2);
                    if (cid >= 0 && cid <= 255) {
                        tbl->persisted_cols.insert(static_cast<uint8_t>(cid));
                    }
                }
            }
            sqlite3_finalize(st);
        }
    }

    // 2. Load nde_columns definitions
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(tbl->db, "SELECT id, name, type FROM nde_columns ORDER BY id ASC;", -1, &st, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                int cid = sqlite3_column_int(st, 0);
                const char* nm = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                int nbytes = sqlite3_column_bytes(st, 1);
                int dtype = sqlite3_column_int(st, 2);
                if (cid < 0 || cid > 255 || !nm) continue;
                uint8_t ucid = static_cast<uint8_t>(cid);
                if (tbl->col_by_id[ucid]) continue;
                std::wstring wname = Utf8ToWide(nm, nbytes);
                auto cf = std::make_unique<NdeColumnField>(ucid, static_cast<uint8_t>(dtype), wname);
                tbl->col_by_id[ucid] = cf.get();
                tbl->columns.push_back(std::move(cf));
                if (tbl->persisted_cols.count(ucid) == 0) {
                    tbl->schema_dirty = true;
                }
            }
            sqlite3_finalize(st);
        }
    }

    // 3. Load nde_indexes
    {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(tbl->db, "SELECT id FROM nde_indexes;", -1, &st, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                int cid = sqlite3_column_int(st, 0);
                if (cid >= 0 && cid <= 255) {
                    tbl->indexed_cols.insert(static_cast<uint8_t>(cid));
                }
            }
            sqlite3_finalize(st);
        }
    }

    if (tbl->schema_dirty) {
        tbl->PersistPendingColumns();
    } else {
        tbl->RebuildColDefsCache();
        if (!tbl->persisted_cols.empty()) {
            bool has_view = false;
            sqlite3_stmt* vst = nullptr;
            if (sqlite3_prepare_v2(tbl->db, "SELECT 1 FROM sqlite_master WHERE type='view' AND name='nde_view';", -1, &vst, nullptr) == SQLITE_OK) {
                has_view = (sqlite3_step(vst) == SQLITE_ROW);
                sqlite3_finalize(vst);
            }
            if (!has_view) {
                tbl->RefreshReadableView();
            }
        }
    }
    tbl->RefreshRecordCount();
    tbl->RebuildMemIndexes();
    return true;
}

} // namespace

} // namespace nde_sqlite

using namespace nde_sqlite;

extern "C" {

// --- Database / Table lifecycle ---

// @86
nde_database_t __cdecl NDE_CreateDatabase(void) {
    auto* db = new (std::nothrow) NdeDatabase();
    NdeDebugLog(L"NDE_CreateDatabase() -> 0x%p", db);
    return db;
}

// @89
void __cdecl NDE_DestroyDatabase(nde_database_t db_ptr) {
    NdeDatabase* db = AsDatabase(db_ptr);
    if (!db) return;
    NdeDebugLog(L"NDE_DestroyDatabase(0x%p)", db);
    std::vector<NdeTable*> leftovers;
    {
        std::lock_guard<std::mutex> lock(db->mtx);
        leftovers.swap(db->open_tables);
    }
    for (NdeTable* t : leftovers) {
        if (t) {
            t->Close();
            delete t;
        }
    }
    delete db;
}

// @88
nde_table_t __cdecl NDE_Database_OpenTable(nde_database_t db_ptr,
                                           const wchar_t* filename,
                                           const wchar_t* indexname,
                                           int create,
                                           int cached) {
    (void)cached;
    NdeDatabase* db = AsDatabase(db_ptr);
    if (!db || !IsValidPointer(filename) || filename[0] == L'\0') {
        return nullptr;
    }

    std::wstring dat_path(filename);
    std::wstring idx_path = (IsValidPointer(indexname) && indexname[0] != L'\0') ? std::wstring(indexname) : L"";

    std::wstring path_key = CanonicalPathKey(dat_path);
    auto tracker = GetOrCreatePathTracker(path_key);
    auto release_tracker = [&]() {
        if (tracker) {
            tracker->open_count.fetch_sub(1, std::memory_order_acq_rel);
            PrunePathTrackerIfEmpty(path_key, tracker);
            tracker.reset();
        }
    };

    bool file_exists = false;
    bool preopen_ok = true;
    {
        // Serialize legacy NDE detection/migration and sibling transaction flushes per database path.
        std::lock_guard<std::mutex> tlock(tracker->tracker_mtx);
        DWORD attrs = GetFileAttributesW(dat_path.c_str());
        file_exists = (attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY));
        if (!file_exists) {
            if (create == 0) {
                NdeDebugLog(L"NDE_Database_OpenTable('%ls', create=0) -> not found", dat_path.c_str());
                preopen_ok = false;
            } else {
                EnsureParentDirectoryExists(dat_path);
            }
        } else if (IsLegacyNdeTableFile(dat_path)) {
            // Auto-migrate existing legacy NDE v1/v2 database into SQLite seamlessly!
            std::wstring mig_idx = idx_path;
            if (mig_idx.empty() && dat_path.size() > 4 &&
                _wcsicmp(dat_path.c_str() + dat_path.size() - 4, L".dat") == 0) {
                mig_idx = dat_path.substr(0, dat_path.size() - 4) + L".idx";
            }
            NdeDebugLog(L"NDE_Database_OpenTable: detected legacy NDE file '%ls', migrating to SQLite...", dat_path.c_str());
            if (!MigrateLegacyNdeToSqlite(dat_path, mig_idx)) {
                NdeDebugLog(L"NDE_Database_OpenTable: legacy migration failed for '%ls'", dat_path.c_str());
                preopen_ok = false;
            }
        }

        if (preopen_ok) {
            // Flush any open batched write transaction on sibling handles BEFORE opening this handle,
            // so concurrent handles immediately see prior Posts without requiring explicit NDE_Table_Sync.
            for (NdeTable* sibling : tracker->active_tables) {
                if (sibling) {
                    std::lock_guard<std::recursive_mutex> slock(sibling->mtx);
                    sibling->CommitTxIfActive();
                }
            }
        }
    }

    if (!preopen_ok) {
        release_tracker();
        return nullptr;
    }

    sqlite3* sqldb = nullptr;
    std::string utf8_path = WideToUtf8(dat_path);
    int open_flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX;
    if (create != 0 || !file_exists) {
        open_flags |= SQLITE_OPEN_CREATE;
    }
    int rc = sqlite3_open_v2(utf8_path.c_str(), &sqldb, open_flags, nullptr);
    if (rc != SQLITE_OK || !sqldb) {
        NdeDebugLog(L"NDE_Database_OpenTable: sqlite3_open_v2('%ls') failed rc=%d", dat_path.c_str(), rc);
        if (sqldb) sqlite3_close(sqldb);
        release_tracker();
        return nullptr;
    }

    sqlite3_busy_timeout(sqldb, 5000);
    RegisterNdeSqliteFunctions(sqldb);

    auto* tbl = new (std::nothrow) NdeTable();
    if (!tbl) {
        sqlite3_close(sqldb);
        release_tracker();
        return nullptr;
    }
    tbl->db = sqldb;
    tbl->dat_path = dat_path;
    tbl->idx_path = idx_path;
    tbl->path_key = path_key;
    tbl->path_tracker = tracker;
    {
        std::lock_guard<std::mutex> tlock(tracker->tracker_mtx);
        tracker->active_tables.push_back(tbl);
    }
    tbl->default_scanner = std::make_unique<NdeScanner>(tbl, false);

    tbl->ExecSql("PRAGMA journal_mode=WAL;");
    tbl->ExecSql("PRAGMA synchronous=NORMAL;");
    tbl->ExecSql("PRAGMA temp_store=MEMORY;");
    tbl->ExecSql("PRAGMA cache_size=-16384;");

    bool init_ok =
        tbl->ExecSql("CREATE TABLE IF NOT EXISTS nde_columns (id INTEGER PRIMARY KEY, name TEXT NOT NULL, type INTEGER NOT NULL);") &&
        tbl->ExecSql("CREATE TABLE IF NOT EXISTS nde_indexes (id INTEGER PRIMARY KEY, name TEXT NOT NULL);") &&
        tbl->ExecSql("CREATE TABLE IF NOT EXISTS nde_records (_rid INTEGER PRIMARY KEY AUTOINCREMENT);");

    if (!init_ok) {
        tbl->Close();
        delete tbl;
        return nullptr;
    }

    LoadExistingTableMetadata(tbl);
    if (!idx_path.empty()) {
        TouchSqliteIdxMarker(idx_path);
    }

    {
        std::lock_guard<std::mutex> lock(db->mtx);
        db->open_tables.push_back(tbl);
    }

    NdeDebugLog(L"NDE_Database_OpenTable('%ls') -> 0x%p (cols=%zu, rows=%lld)",
                dat_path.c_str(), tbl, tbl->columns.size(), static_cast<long long>(tbl->record_count));
    return tbl;
}

// @87
void __cdecl NDE_Database_CloseTable(nde_database_t db_ptr, nde_table_t table_ptr) {
    NdeDatabase* db = AsDatabase(db_ptr);
    NdeTable* tbl = AsTable(table_ptr);
    if (!db || !tbl) return;

    NdeDebugLog(L"NDE_Database_CloseTable(db=0x%p, tbl=0x%p '%ls')", db, tbl, tbl->dat_path.c_str());
    {
        std::lock_guard<std::mutex> lock(db->mtx);
        auto it = std::find(db->open_tables.begin(), db->open_tables.end(), tbl);
        if (it != db->open_tables.end()) {
            db->open_tables.erase(it);
        }
    }
    tbl->Close();
    delete tbl;
}

// @180
void __cdecl NDE_Database_CloseTableAndDestroy(nde_database_t db_ptr, nde_table_t table_ptr) {
    if (db_ptr && table_ptr) {
        NDE_Database_CloseTable(db_ptr, table_ptr);
    }
    if (db_ptr) {
        NDE_DestroyDatabase(db_ptr);
    }
}

// --- Columns & Indexes ---

// @83
unsigned char __cdecl NDE_ColumnField_GetDataType(nde_column_t col_ptr) {
    NdeColumnField* c = AsColumn(col_ptr);
    return c ? c->data_type : FIELD_UNKNOWN;
}

// @85
wchar_t* __cdecl NDE_ColumnField_GetFieldName(nde_column_t col_ptr) {
    NdeColumnField* c = AsColumn(col_ptr);
    return c ? c->name_nde : nullptr;
}

// @143
nde_column_t __cdecl NDE_Table_NewColumnW(nde_table_t table_ptr,
                                          unsigned char id,
                                          const wchar_t* name,
                                          unsigned char type) {
    NdeTable* tbl = AsTable(table_ptr);
    if (!tbl || !IsValidPointer(name) || name[0] == L'\0') {
        return nullptr;
    }

    std::lock_guard<std::recursive_mutex> lock(tbl->mtx);

    if (tbl->col_by_id[id]) {
        NdeColumnField* existing = tbl->col_by_id[id];
        if (existing->data_type != type && IsSupportedFieldType(type)) {
            existing->data_type = type;
            tbl->schema_dirty = true;
            tbl->RebuildColDefsCache();
        }
        return existing;
    }

    std::wstring wname(name);
    for (const auto& c : tbl->columns) {
        if (EqualsNoCaseW(c->name, wname)) {
            return c.get();
        }
    }

    auto cf = std::make_unique<NdeColumnField>(id, type, wname);
    NdeColumnField* raw = cf.get();
    tbl->col_by_id[id] = raw;
    tbl->columns.push_back(std::move(cf));
    tbl->schema_dirty = true;
    tbl->RebuildColDefsCache();
    return raw;
}

// @144
void __cdecl NDE_Table_PostColumns(nde_table_t table_ptr) {
    NdeTable* tbl = AsTable(table_ptr);
    if (!tbl) return;
    std::lock_guard<std::recursive_mutex> lock(tbl->mtx);
    tbl->PersistPendingColumns();
}

// @135
int __cdecl NDE_Table_AddIndexByIDW(nde_table_t table_ptr, unsigned char id, const wchar_t* name) {
    NdeTable* tbl = AsTable(table_ptr);
    if (!tbl || !IsValidPointer(name) || name[0] == L'\0') {
        return -1;
    }

    std::lock_guard<std::recursive_mutex> lock(tbl->mtx);
    if (tbl->schema_dirty) {
        tbl->PersistPendingColumns();
    }

    NdeColumnField* col = tbl->col_by_id[id];
    if (!col || tbl->persisted_cols.count(id) == 0) {
        return -1;
    }

    tbl->CommitTxIfActive();
    std::string iname = WideToUtf8(name, std::wcslen(name));
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(tbl->db, "INSERT OR REPLACE INTO nde_indexes (id, name) VALUES (?, ?);", -1, &st, nullptr) == SQLITE_OK) {
        sqlite3_bind_int(st, 1, id);
        sqlite3_bind_text(st, 2, iname.c_str(), static_cast<int>(iname.size()), SQLITE_TRANSIENT);
        sqlite3_step(st);
        sqlite3_finalize(st);
    }

    std::string idx_sql = "CREATE INDEX IF NOT EXISTS idx_nde_c_" + std::to_string(id) +
                          " ON nde_records(" + col->sql_col +
                          (IsTextFieldType(col->data_type) ? " COLLATE NOCASE);" : ");");
    if (!tbl->ExecSql(idx_sql)) {
        return -1;
    }
    tbl->indexed_cols.insert(id);
    if (IsTextFieldType(col->data_type)) {
        tbl->BuildMemIndexForColumn(id);
    }
    return static_cast<int>(id);
}

// @157
nde_column_t __cdecl NDE_Table_GetColumnByNameW(nde_table_t table_ptr, const wchar_t* name) {
    NdeTable* tbl = AsTable(table_ptr);
    if (!tbl || !IsValidPointer(name) || name[0] == L'\0') {
        return nullptr;
    }
    std::lock_guard<std::recursive_mutex> lock(tbl->mtx);
    std::wstring wname(name);
    for (const auto& c : tbl->columns) {
        if (EqualsNoCaseW(c->name, wname)) {
            return c.get();
        }
    }
    return nullptr;
}

// @146
void __cdecl NDE_Table_Sync(nde_table_t table_ptr) {
    NdeTable* tbl = AsTable(table_ptr);
    if (!tbl) return;
    std::lock_guard<std::recursive_mutex> lock(tbl->mtx);
    if (IsNdeLogEnabled()) {
        NdeDebugLog(L"NDE_Table_Sync('%ls', in_tx=%d, dirty=%d)", tbl->dat_path.c_str(), tbl->in_tx ? 1 : 0, tbl->dirty_writes);
    }
    tbl->Sync(true);
}

// @172
void __cdecl NDE_Database_CompactEx(nde_database_t db_ptr,
                                    nde_table_t table_ptr,
                                    int* progress,
                                    NDE_CompactProgressCb cb) {
    (void)db_ptr;
    NdeTable* tbl = AsTable(table_ptr);
    if (!tbl) return;

    auto report = [&](int pct) {
        if (progress) *progress = pct;
        if (cb) cb(pct);
    };

    std::lock_guard<std::recursive_mutex> lock(tbl->mtx);
    report(0);
    if (tbl->db) {
        if (IsNdeLogEnabled()) {
            NdeDebugLog(L"NDE_Database_CompactEx('%ls', in_tx=%d, dirty=%d)", tbl->dat_path.c_str(), tbl->in_tx ? 1 : 0, tbl->dirty_writes);
        }
        tbl->Sync(true);
        tbl->FinalizeCachedStatements();
        report(25);
        tbl->ExecSql("VACUUM;");
        report(85);
        int log_f = 0, ckpt_f = 0;
        sqlite3_wal_checkpoint_v2(tbl->db, nullptr, SQLITE_CHECKPOINT_TRUNCATE, &log_f, &ckpt_f);
        tbl->RefreshRecordCount();
        tbl->RebuildMemIndexes();
    }
    report(100);
}

// @136
void __cdecl NDE_Table_Compact(nde_database_t db_ptr, nde_table_t table_ptr, int* progress) {
    NDE_Database_CompactEx(db_ptr, table_ptr, progress, nullptr);
}

// @141 & @114
int __cdecl NDE_Table_GetRecordsCount(void* table_or_scanner) {
    if (!IsValidPointer(table_or_scanner)) return 0;
    HandleKind k = *static_cast<HandleKind*>(table_or_scanner);
    NdeTable* tbl = nullptr;
    if (k == HandleKind::Table) {
        tbl = static_cast<NdeTable*>(table_or_scanner);
    } else if (k == HandleKind::Scanner) {
        tbl = static_cast<NdeScanner*>(table_or_scanner)->table;
    }
    if (!tbl) return 0;
    std::lock_guard<std::recursive_mutex> lock(tbl->mtx);
    if (tbl->path_tracker) {
        uint64_t cur_gen = tbl->path_tracker->generation.load(std::memory_order_acquire);
        if (cur_gen != tbl->last_count_gen) {
            tbl->RefreshRecordCount();
        }
    }
    return static_cast<int>(tbl->record_count);
}

int __cdecl NDE_Scanner_GetRecordsCount(void* scanner_or_table) {
    return NDE_Table_GetRecordsCount(scanner_or_table);
}

// @179
int __cdecl NDE_Table_GetErrorCount(nde_table_t table_ptr) {
    NdeTable* tbl = AsTable(table_ptr);
    return tbl ? static_cast<int>(tbl->error_count) : 0;
}

// --- Scanners ---

// @137
nde_scanner_t __cdecl NDE_Table_CreateScanner(nde_table_t table_ptr) {
    NdeTable* tbl = AsTable(table_ptr);
    if (!tbl) return nullptr;
    std::lock_guard<std::recursive_mutex> lock(tbl->mtx);
    auto* sc = new (std::nothrow) NdeScanner(tbl, false);
    if (sc) {
        tbl->attached_scanners.push_back(sc);
    }
    return sc;
}

// @162
nde_scanner_t __cdecl NDE_Table_CreateScannerEx(nde_table_t table_ptr) {
    NdeTable* tbl = AsTable(table_ptr);
    if (!tbl) return nullptr;
    std::lock_guard<std::recursive_mutex> lock(tbl->mtx);
    auto* sc = new (std::nothrow) NdeScanner(tbl, true);
    if (sc) {
        tbl->attached_scanners.push_back(sc);
    }
    return sc;
}

// @138
void __cdecl NDE_Table_DestroyScanner(nde_table_t table_ptr, nde_scanner_t scanner_ptr) {
    NdeScanner* sc = ResolveScanner(scanner_ptr);
    if (!sc) return;
    NdeTable* tbl = AsTable(table_ptr);
    if (!tbl) tbl = sc->table;
    if (tbl) {
        std::lock_guard<std::recursive_mutex> lock(tbl->mtx);
        if (tbl->default_scanner.get() == sc) return; // never delete table's embedded default scanner
        auto it = std::find(tbl->attached_scanners.begin(), tbl->attached_scanners.end(), sc);
        if (it != tbl->attached_scanners.end()) {
            tbl->attached_scanners.erase(it);
        }
    }
    delete sc;
}

// @110
void __cdecl NDE_Scanner_First(nde_scanner_t s_ptr, int* killswitch) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    sc->RunFirst(killswitch);
}

// @125
int __cdecl NDE_Scanner_Next(nde_scanner_t s_ptr, int* killswitch) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return 0;
    if (killswitch && *killswitch != 0) return 0;

    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    if (sc->query_bad) return 0;
    ++sc->cursor_idx;
    if (sc->cursor_idx < 0) {
        sc->eof = true;
        sc->ClearRecord();
        return 1;
    }
    if (sc->cursor_idx >= static_cast<int64_t>(sc->rowids.size()) && !sc->has_more_chunks) {
        sc->eof = true;
        sc->ClearRecord();
        return 1;
    }
    sc->LoadCurrentOrAdvanceForward(killswitch);
    if (killswitch && *killswitch != 0) return 0;
    return 1;
}

// @170
int __cdecl NDE_Scanner_Previous(nde_scanner_t s_ptr, int* killswitch) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return 0;
    if (killswitch && *killswitch != 0) return 0;

    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    if (sc->query_bad) return 0;
    --sc->cursor_idx;
    if (sc->cursor_idx < 0) {
        sc->cursor_idx = -1;
        sc->eof = true;
        sc->ClearRecord();
        return 1;
    }
    if (sc->cursor_idx >= static_cast<int64_t>(sc->rowids.size())) {
        sc->eof = true;
        sc->ClearRecord();
        return 1;
    }
    sc->LoadCurrentOrAdvanceBackward();
    return 1;
}

// @108
int __cdecl NDE_Scanner_EOF(nde_scanner_t s_ptr) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return 1;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    if (sc->query_bad) return 1;
    if (sc->is_new) return 0;
    return (sc->eof || sc->cursor_idx < 0 ||
            sc->cursor_idx >= static_cast<int64_t>(sc->rowids.size())) ? 1 : 0;
}

// @121
void __cdecl NDE_Scanner_New(nde_scanner_t s_ptr) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    sc->ClearRecord();
    sc->InvalidateChunkCache();
    sc->has_more_chunks = false;
    sc->has_record = true;
    sc->is_new = true;
    sc->is_editing = true;
    sc->is_deleted = false;
    sc->eof = false;
}

// @109
void __cdecl NDE_Scanner_Edit(nde_scanner_t s_ptr) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    sc->MaterializeAllFields();
    sc->is_editing = true;
    sc->is_deleted = false;
}

// @106
void __cdecl NDE_Scanner_Delete(nde_scanner_t s_ptr) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table || !sc->table->db) return;

    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    NdeTable* tbl = sc->table;
    sc->InvalidateChunkCache();
    sc->is_deleted = true;

    int64_t rid = sc->current_rid;
    if (rid > 0) {
        if (tbl->schema_dirty) tbl->PersistPendingColumns();
        tbl->BeginTxIfNeeded();
        if (tbl->EnsureStatementsPrepared() && tbl->stmt_delete_row) {
            sqlite3_reset(tbl->stmt_delete_row);
            sqlite3_bind_int64(tbl->stmt_delete_row, 1, rid);
            if (sqlite3_step(tbl->stmt_delete_row) == SQLITE_DONE) {
                int chg = sqlite3_changes(tbl->db);
                if (chg > 0 && tbl->record_count >= chg) {
                    tbl->record_count -= chg;
                }
                ++tbl->dirty_writes;
                for (auto& kv : tbl->mem_text_indexes) {
                    kv.second.RemoveRid(rid);
                }
                tbl->NoteLocalMutation();
            }
            sqlite3_reset(tbl->stmt_delete_row);
        }
        tbl->MaybeFlushBatchTx();

        // Remove deleted rid from scanner's materialized rowids so cursor stays aligned
        if (sc->cursor_idx >= 0 && sc->cursor_idx < static_cast<int64_t>(sc->rowids.size()) &&
            sc->rowids[static_cast<size_t>(sc->cursor_idx)] == rid) {
            sc->rowids.erase(sc->rowids.begin() + static_cast<ptrdiff_t>(sc->cursor_idx));
            if (sc->cursor_idx >= static_cast<int64_t>(sc->rowids.size())) {
                if (sc->has_more_chunks) {
                    sc->FetchNextChunk(nullptr);
                }
                if (sc->cursor_idx >= static_cast<int64_t>(sc->rowids.size())) {
                    sc->eof = true;
                }
            }
        }
    }

    sc->ClearRecord();
    sc->is_deleted = true;
}

// @126
void __cdecl NDE_Scanner_Post(nde_scanner_t s_ptr) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table || !sc->table->db) return;

    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    NdeTable* tbl = sc->table;

    if (sc->is_deleted) {
        sc->is_deleted = false;
        sc->is_editing = false;
        sc->is_new = false;
        return;
    }

    if (!sc->has_record || (!sc->is_new && !sc->is_editing)) {
        return;
    }

    sc->MaterializeAllFields();

    if (tbl->schema_dirty) {
        tbl->PersistPendingColumns();
    }

    // Batch writes inside a SQLite transaction (flushed on NDE_Table_Sync, Close, 256 writes,
    // or whenever a second handle opens the same file) so Post runs at ~10us RAM speed like NDE.
    tbl->BeginTxIfNeeded();

    if (sc->is_new) {
        // INSERT new record
        std::vector<NdeField*> present;
        present.reserve(sc->fields.size());
        for (const auto& f : sc->fields) {
            if (tbl->persisted_cols.count(f->id) == 0) continue;
            if (IsTextFieldType(f->type) && (!f->str_val || f->str_val[0] == L'\0')) continue;
            present.push_back(f.get());
        }

        std::string sql;
        if (present.empty()) {
            sql = "INSERT INTO nde_records DEFAULT VALUES;";
        } else {
            sql = "INSERT INTO nde_records (";
            std::string vals = " VALUES (";
            for (size_t i = 0; i < present.size(); ++i) {
                if (i > 0) { sql += ", "; vals += ", "; }
                sql += "c_" + std::to_string(present[i]->id);
                vals += "?";
            }
            sql += ")" + vals + ");";
        }

        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(tbl->db, sql.c_str(), -1, &st, nullptr) == SQLITE_OK) {
            for (size_t i = 0; i < present.size(); ++i) {
                NdeField* f = present[i];
                int bidx = static_cast<int>(i + 1);
                if (IsTextFieldType(f->type)) {
                    std::string u8 = WideToUtf8(f->str_val, NDE_String_Len(f->str_val));
                    sqlite3_bind_text(st, bidx, u8.c_str(), static_cast<int>(u8.size()), SQLITE_TRANSIENT);
                } else if (IsInt64FieldType(f->type)) {
                    sqlite3_bind_int64(st, bidx, f->int64_val);
                } else {
                    sqlite3_bind_int(st, bidx, f->int_val);
                }
            }
            if (sqlite3_step(st) == SQLITE_DONE) {
                sc->current_rid = sqlite3_last_insert_rowid(tbl->db);
                ++tbl->record_count;
                ++tbl->dirty_writes;
                for (auto& kv : tbl->mem_text_indexes) {
                    NdeField* f = sc->FindField(kv.first);
                    if (f && IsTextFieldType(f->type) && f->str_val && f->str_val[0] != L'\0') {
                        kv.second.Upsert(sc->current_rid, f->str_val, NDE_String_Len(f->str_val));
                    }
                }
                tbl->NoteLocalMutation();
                sc->rowids.push_back(sc->current_rid);
                sc->cursor_idx = static_cast<int64_t>(sc->rowids.size()) - 1;
                sc->eof = false;
                if (IsNdeLogEnabled()) {
                    NdeDebugLog(L"Post INSERT('%ls') -> rid=%lld (fields=%zu)",
                                tbl->dat_path.c_str(), static_cast<long long>(sc->current_rid), present.size());
                }
            }
            sqlite3_finalize(st);
        }
    } else if (sc->current_rid > 0) {
        // UPDATE existing record (all persisted columns so deleted fields become NULL)
        if (!tbl->columns.empty() && tbl->EnsureStatementsPrepared() && tbl->stmt_update_row) {
            sqlite3_stmt* st = tbl->stmt_update_row;
            sqlite3_reset(st);
            sqlite3_clear_bindings(st);
            const auto& upd_cols = tbl->update_col_ids;
            for (size_t i = 0; i < upd_cols.size(); ++i) {
                int bidx = static_cast<int>(i + 1);
                NdeField* f = sc->FindField(upd_cols[i]);
                if (!f) {
                    sqlite3_bind_null(st, bidx);
                } else if (IsTextFieldType(f->type)) {
                    if (!f->str_val || f->str_val[0] == L'\0') {
                        sqlite3_bind_null(st, bidx);
                    } else {
                        std::string u8 = WideToUtf8(f->str_val, NDE_String_Len(f->str_val));
                        sqlite3_bind_text(st, bidx, u8.c_str(), static_cast<int>(u8.size()), SQLITE_TRANSIENT);
                    }
                } else if (IsInt64FieldType(f->type)) {
                    sqlite3_bind_int64(st, bidx, f->int64_val);
                } else {
                    sqlite3_bind_int(st, bidx, f->int_val);
                }
            }
            sqlite3_bind_int64(st, static_cast<int>(upd_cols.size() + 1), sc->current_rid);
            if (sqlite3_step(st) == SQLITE_DONE) {
                ++tbl->dirty_writes;
                for (auto& kv : tbl->mem_text_indexes) {
                    NdeField* f = sc->FindField(kv.first);
                    if (f && IsTextFieldType(f->type) && f->str_val && f->str_val[0] != L'\0') {
                        kv.second.Upsert(sc->current_rid, f->str_val, NDE_String_Len(f->str_val));
                    } else {
                        kv.second.RemoveRid(sc->current_rid);
                    }
                }
                tbl->NoteLocalMutation();
                if (IsNdeLogEnabled()) {
                    NdeDebugLog(L"Post UPDATE('%ls') -> rid=%lld (present_fields=%zu)",
                                tbl->dat_path.c_str(), static_cast<long long>(sc->current_rid), sc->fields.size());
                }
            }
            sqlite3_reset(st);
        }
    }

    tbl->MaybeFlushBatchTx();
    sc->is_new = false;
    sc->is_editing = false;
}

// @171
void __cdecl NDE_Scanner_DeleteAndPost(nde_scanner_t s_ptr, unsigned char no_prev) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    NDE_Scanner_Edit(sc);
    NDE_Scanner_Delete(sc);
    NDE_Scanner_Post(sc);
    if (no_prev == 0) {
        NDE_Scanner_Previous(sc, nullptr);
    } else if (!sc->eof || sc->has_more_chunks) {
        sc->LoadCurrentOrAdvanceForward(nullptr);
    }
}

// @127
int __cdecl NDE_Scanner_Query(nde_scanner_t s_ptr, const wchar_t* query) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table || !IsValidPointer(query)) return 0;

    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    CompiledQuery cq;
    bool ok = CompileNdeQueryToSql(query, sc->table->col_defs_cache, cq);
    if (ok) {
        sc->query_str = query;
        sc->compiled_query = std::move(cq);
        sc->has_valid_query = true;
        sc->query_bad = false;
        return 1;
    }
    if (sc->keep_filters_mode && sc->has_valid_query && !sc->query_bad) {
        sc->eof = true;
        sc->has_more_chunks = false;
        sc->InvalidateChunkCache();
        sc->ClearRecord();
    } else {
        sc->query_str = query;
        sc->compiled_query = CompiledQuery{};
        sc->compiled_query.valid = false;
        sc->has_valid_query = false;
        sc->query_bad = true;
        sc->eof = true;
        sc->has_more_chunks = false;
        sc->InvalidateChunkCache();
        sc->ClearRecord();
    }
    NdeDebugLog(L"NDE_Scanner_Query parse failed: '%ls'", query);
    return 0;
}

// @175
unsigned char __cdecl NDE_Scanner_QueryAndFirst(nde_scanner_t s_ptr,
                                                const wchar_t* query,
                                                int* killswitch) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (sc && sc->table) {
        std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
        if (query) {
            NDE_Scanner_Query(sc, query);
        }
        if (!sc->query_bad) {
            sc->RunFirst(killswitch);
        }
    }
    return (!killswitch || *killswitch == 0) ? 1 : 0;
}

// @116
int __cdecl NDE_Scanner_LocateFilename(nde_scanner_t s_ptr,
                                       unsigned char id,
                                       int from,
                                       wchar_t* filename,
                                       int* ns) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return 0;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    return sc->LocateValue(id, from, true, filename, 0, ns);
}

// @117
int __cdecl NDE_Scanner_LocateInteger(nde_scanner_t s_ptr,
                                      unsigned char id,
                                      int from,
                                      int value,
                                      int* ns) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return 0;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    return sc->LocateValue(id, from, false, nullptr, value, ns);
}

// @173
unsigned char __cdecl NDE_Scanner_FirstAndLocateString(nde_scanner_t s_ptr,
                                                       unsigned char id,
                                                       int from,
                                                       const wchar_t* str,
                                                       int* ns) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return 0;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    return sc->LocateValue(id, from, true, str, 0, ns) != 0 ? 1 : 0;
}

// @174
unsigned char __cdecl NDE_Scanner_FirstAndLocateFilename(nde_scanner_t s_ptr,
                                                         unsigned char id,
                                                         int from,
                                                         const wchar_t* str,
                                                         unsigned char is_nde,
                                                         int* ns) {
    (void)is_nde;
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return 0;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    return sc->LocateValue(id, from, true, str, 0, ns) != 0 ? 1 : 0;
}

// @158
float __cdecl NDE_Scanner_Fragmentation(nde_scanner_t s_ptr) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table || !sc->table->db) return -1.0f;

    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    int64_t page_count = 0, free_count = 0;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(sc->table->db, "PRAGMA page_count;", -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) page_count = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    if (sqlite3_prepare_v2(sc->table->db, "PRAGMA freelist_count;", -1, &st, nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) free_count = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    if (page_count <= 0) return 0.0f;
    return static_cast<float>(free_count) * 100.0f / static_cast<float>(page_count);
}

// --- Fields & Fast Field Accessors ---

// @90
unsigned char __cdecl NDE_Field_GetID(nde_field_t f_ptr) {
    if (!IsValidPointer(f_ptr)) return 0xFF;
    HandleKind k = *static_cast<HandleKind*>(f_ptr);
    if (k == HandleKind::Field) return static_cast<NdeField*>(f_ptr)->id;
    if (k == HandleKind::Column) return static_cast<NdeColumnField*>(f_ptr)->id;
    return 0xFF;
}

// @91
unsigned char __cdecl NDE_Field_GetType(nde_field_t f_ptr) {
    if (!IsValidPointer(f_ptr)) return 0xFF;
    HandleKind k = *static_cast<HandleKind*>(f_ptr);
    if (k == HandleKind::Field) return static_cast<NdeField*>(f_ptr)->type;
    if (k == HandleKind::Column) return FIELD_COLUMN;
    return 0xFF;
}

// @111
nde_field_t __cdecl NDE_Scanner_GetFieldByID(nde_scanner_t s_ptr, unsigned char id) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return nullptr;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    if (!sc->has_record) return nullptr;
    return sc->GetOrMaterializeField(id);
}

// @122
nde_field_t __cdecl NDE_Scanner_NewFieldByID(nde_scanner_t s_ptr, unsigned char id) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return nullptr;

    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    if (!sc->has_record) return nullptr;
    if (NdeField* existing = sc->GetOrMaterializeField(id)) {
        return existing;
    }
    NdeColumnField* col = sc->table->col_by_id[id];
    if (!col || !IsSupportedFieldType(col->data_type)) {
        return nullptr;
    }
    uint8_t ftype = col->data_type;
    auto nf = std::make_unique<NdeField>(id, ftype);
    NdeField* raw = nf.get();
    sc->MarkFieldMaterialized(id);
    sc->fields.push_back(std::move(nf));
    return raw;
}

// @107
void __cdecl NDE_Scanner_DeleteField(nde_scanner_t s_ptr, nde_field_t f_ptr) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    NdeField* f = AsField(f_ptr);
    if (!sc || !sc->table || !f) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    sc->MaterializeAllFields();
    if (IsNdeLogEnabled()) {
        NdeDebugLog(L"DeleteField(rid=%lld, id=%u)", static_cast<long long>(sc->current_rid), static_cast<unsigned>(f->id));
    }
    for (auto it = sc->fields.begin(); it != sc->fields.end(); ++it) {
        if (it->get() == f) {
            sc->fields.erase(it);
            return;
        }
    }
}

// @169
void __cdecl NDE_Scanner_DeleteFieldByID(nde_scanner_t s_ptr, unsigned char id) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    sc->MaterializeAllFields();
    if (IsNdeLogEnabled()) {
        NdeDebugLog(L"DeleteFieldByID(rid=%lld, id=%u)", static_cast<long long>(sc->current_rid), static_cast<unsigned>(id));
    }
    for (auto it = sc->fields.begin(); it != sc->fields.end(); ++it) {
        if ((*it)->id == id) {
            sc->fields.erase(it);
            return;
        }
    }
}

// @130
void __cdecl NDE_Scanner_WalkFields(nde_scanner_t s_ptr, NDE_WalkFieldsCb cb, void* user_data) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table || !cb) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    if (!sc->has_record) return;
    sc->MaterializeAllFields();
    // Snapshot field IDs on the stack (at most 256 distinct uint8_t IDs) so callback deletions
    // (of current or later fields) never cause UAF or skip fields, with zero per-row heap alloc.
    uint8_t field_ids[256];
    size_t count = 0;
    for (const auto& f : sc->fields) {
        if (count < 256) {
            field_ids[count++] = f->id;
        }
    }
    for (size_t i = 0; i < count; ++i) {
        if (!sc->has_record) break;
        NdeField* f = sc->FindField(field_ids[i]);
        if (f) {
            cb(f, user_data);
        }
    }
}

// @161
void __cdecl NDE_Scanner_WalkFilters(nde_scanner_t s_ptr, NDE_WalkFiltersCb cb, void* user_data) {
    (void)s_ptr;
    (void)cb;
    (void)user_data;
    // Filters are compiled directly to SQLite WHERE predicates; no legacy Filter nodes exposed.
}

// @131
wchar_t* __cdecl NDE_StringField_GetString(nde_field_t f_ptr) {
    if (!IsValidPointer(f_ptr)) return nullptr;
    HandleKind k = *static_cast<HandleKind*>(f_ptr);
    if (k == HandleKind::Column) {
        return static_cast<NdeColumnField*>(f_ptr)->name_nde;
    }
    NdeField* f = AsField(f_ptr);
    return f ? f->str_val : nullptr;
}

// @132
void __cdecl NDE_StringField_SetNDEString(nde_field_t f_ptr, wchar_t* ndestr) {
    NdeField* f = AsField(f_ptr);
    if (!f) return;
    wchar_t* old = f->str_val;
    wchar_t* retained = (IsValidPointer(ndestr) && ndestr[0] != L'\0') ? NDE_String_Retain(ndestr) : nullptr;
    f->str_val = retained;
    if (old) {
        NDE_String_Release(old);
    }
}

// @133
void __cdecl NDE_StringField_SetString(nde_field_t f_ptr, const wchar_t* str) {
    NdeField* f = AsField(f_ptr);
    if (!f) return;
    wchar_t* dup = (IsValidPointer(str) && str[0] != L'\0') ? NDE_String_WcsDup(str) : nullptr;
    if (f->str_val) {
        NDE_String_Release(f->str_val);
    }
    f->str_val = dup;
}

// @101
int __cdecl NDE_IntegerField_GetValue(nde_field_t f_ptr) {
    NdeField* f = AsField(f_ptr);
    return f ? static_cast<int>(f->int_val) : 0;
}

// @102
void __cdecl NDE_IntegerField_SetValue(nde_field_t f_ptr, int val) {
    NdeField* f = AsField(f_ptr);
    if (!f) return;
    f->int_val = static_cast<int32_t>(val);
}

// @98
int64_t __cdecl NDE_Int64Field_GetValue(nde_field_t f_ptr) {
    NdeField* f = AsField(f_ptr);
    return f ? f->int64_val : 0;
}

// @99
void __cdecl NDE_Int64Field_SetValue(nde_field_t f_ptr, int64_t val) {
    NdeField* f = AsField(f_ptr);
    if (!f) return;
    f->int64_val = val;
}

// @163
void __cdecl NDE_Scanner_NewStringFieldByID(nde_scanner_t s_ptr, unsigned char id, const wchar_t* val) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    nde_field_t f = NDE_Scanner_NewFieldByID(sc, id);
    if (f) NDE_StringField_SetString(f, val);
}

// @164
void __cdecl NDE_Scanner_NewIntFieldByID(nde_scanner_t s_ptr, unsigned char id, int val) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    nde_field_t f = NDE_Scanner_NewFieldByID(sc, id);
    if (f) NDE_IntegerField_SetValue(f, val);
}

// @165
void __cdecl NDE_Scanner_NewInt64FieldByID(nde_scanner_t s_ptr, unsigned char id, int64_t val) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    nde_field_t f = NDE_Scanner_NewFieldByID(sc, id);
    if (f) NDE_Int64Field_SetValue(f, val);
}

// @166
void __cdecl NDE_Scanner_SetStringValueByID(nde_scanner_t s_ptr, unsigned char id, const wchar_t* val) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    nde_field_t f = NDE_Scanner_GetFieldByID(sc, id);
    if (!f) f = NDE_Scanner_NewFieldByID(sc, id);
    if (f) NDE_StringField_SetString(f, val);
}

// @167
void __cdecl NDE_Scanner_SetIntValueByID(nde_scanner_t s_ptr, unsigned char id, int val) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    nde_field_t f = NDE_Scanner_GetFieldByID(sc, id);
    if (!f) f = NDE_Scanner_NewFieldByID(sc, id);
    if (f) NDE_IntegerField_SetValue(f, val);
}

// @168
void __cdecl NDE_Scanner_SetInt64ValueByID(nde_scanner_t s_ptr, unsigned char id, int64_t val) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    nde_field_t f = NDE_Scanner_GetFieldByID(sc, id);
    if (!f) f = NDE_Scanner_NewFieldByID(sc, id);
    if (f) NDE_Int64Field_SetValue(f, val);
}

// @184
void __cdecl NDE_Scanner_SetNDEStringValueByID(nde_scanner_t s_ptr, unsigned char id, wchar_t* ndestr) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    nde_field_t f = NDE_Scanner_GetFieldByID(sc, id);
    if (!f) f = NDE_Scanner_NewFieldByID(sc, id);
    if (f) NDE_StringField_SetNDEString(f, ndestr);
}

// @176
wchar_t* __cdecl NDE_Scanner_GetStringValueByID(nde_scanner_t s_ptr, unsigned char id, wchar_t* def_val) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return def_val;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    NdeField* f = AsField(NDE_Scanner_GetFieldByID(sc, id));
    return (f && f->str_val) ? f->str_val : def_val;
}

// @177
int __cdecl NDE_Scanner_GetIntValueByID(nde_scanner_t s_ptr, unsigned char id, int def_val) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return def_val;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    if (!sc->has_record) return def_val;
    if (!sc->fields_materialized && sc->active_prefetch_row && !sc->IsFieldMaterialized(id)) {
        for (const auto& cell : sc->active_prefetch_row->cells) {
            if (cell.id == id) return static_cast<int>(cell.int_val);
        }
        return def_val;
    }
    NdeField* f = sc->GetOrMaterializeField(id);
    return f ? static_cast<int>(f->int_val) : def_val;
}

// @178
int64_t __cdecl NDE_Scanner_GetInt64ValueByID(nde_scanner_t s_ptr, unsigned char id, int64_t def_val) {
    NdeScanner* sc = ResolveScanner(s_ptr);
    if (!sc || !sc->table) return def_val;
    std::lock_guard<std::recursive_mutex> lock(sc->table->mtx);
    if (!sc->has_record) return def_val;
    if (!sc->fields_materialized && sc->active_prefetch_row && !sc->IsFieldMaterialized(id)) {
        for (const auto& cell : sc->active_prefetch_row->cells) {
            if (cell.id == id) return cell.int64_val;
        }
        return def_val;
    }
    NdeField* f = sc->GetOrMaterializeField(id);
    return f ? f->int64_val : def_val;
}

// @147
int64_t __cdecl NDE_DateTime_Parse(int64_t base_time, const wchar_t* expr, void* out_timeparse) {
    return ParseNdeDateTimeExpr(base_time, expr, static_cast<NdeTimeParseOut*>(out_timeparse));
}

// @185 & @186: unused internal WACUP compression/file-mapping helpers (safe no-op stubs)
int __cdecl NDE_CompatStub185(void*, void*, void*, int) {
    return 0;
}

void* __cdecl NDE_CompatStub186(void*, void*, void*) {
    return nullptr;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
    }
    return TRUE;
}
