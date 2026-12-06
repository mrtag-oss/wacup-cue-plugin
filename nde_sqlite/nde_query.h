#pragma once

#include "nde_abi.h"

#include <cstdint>
#include <string>
#include <vector>

struct sqlite3;

namespace nde_sqlite {

struct ColumnDef {
    uint8_t id = 0;
    uint8_t type = FIELD_UNKNOWN;
    std::wstring name;
    std::string name_utf8;
    std::string sql_col; // "c_<id>"
};

struct SqlBindParam {
    enum class Kind { Text, Int64 };
    Kind kind = Kind::Text;
    std::string text;
    int64_t i64 = 0;
};

struct CompiledQuery {
    std::string where_sql; // e.g. "((c_10 = 0 OR c_10 IS NULL) AND ...)" or empty for match-all
    std::vector<SqlBindParam> params;
    bool valid = true;
};

// UTF-8 <-> UTF-16 helpers
std::string WideToUtf8(const wchar_t* s, size_t len);
std::string WideToUtf8(const std::wstring& s);
std::wstring Utf8ToWide(const char* s, int len = -1);

// Registers NDE_NOCASE collation and NDE scalar SQL functions
// (nde_has, nde_begins, nde_ends, nde_like, nde_beginslike, nde_ext) on db.
void RegisterNdeSqliteFunctions(sqlite3* db);

// Parses Winamp/WACUP NDE relative/absolute date/time expressions such as:
//   "2 weeks ago", "3 days ago", "yesterday", "today", "now", "midnight",
//   "1 month ago", "2026-01-15", "15 jan 2026 12:30", etc.
// Returns Unix timestamp (seconds since 1970-01-01 UTC) or 0 on parse failure.
int64_t ParseNdeDateTimeExpr(int64_t base_time, const wchar_t* expr, NdeTimeParseOut* out_tp = nullptr);

// Parses an NDE query string and compiles it into a parameterized SQLite WHERE clause.
// Returns true if query syntax is valid (including empty query = match all), false on syntax error.
bool CompileNdeQueryToSql(const wchar_t* query,
                          const std::vector<ColumnDef>& columns,
                          CompiledQuery& out_compiled);

} // namespace nde_sqlite
