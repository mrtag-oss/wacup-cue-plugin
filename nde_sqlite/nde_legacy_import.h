#pragma once

#include <string>

namespace nde_sqlite {

// Detects whether the file at dat_path is a legacy Nullsoft NDE database
// ("NDETABLE" v1 or "NDETBLv2" gzip-compressed v2).
bool IsLegacyNdeTableFile(const std::wstring& dat_path);

// Migrates an existing legacy NDE .dat (+ optional .idx) table file to a SQLite database
// at dat_path, preserving original files as <dat_path>.nde_bak / <idx_path>.nde_bak.
// Returns true on success (dat_path is now a valid SQLite 3 database).
bool MigrateLegacyNdeToSqlite(const std::wstring& dat_path, const std::wstring& idx_path);

} // namespace nde_sqlite
