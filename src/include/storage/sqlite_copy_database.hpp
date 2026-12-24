//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/sqlite_copy_database.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"

namespace duckdb {
struct DBConfig;

//! COPY FROM DATABASE with a SQLite database as the target, or from a SQLite database into a DuckDB database.
//! The objects that the target cannot represent are skipped, with a warning in the DuckDB log, instead of failing
//! the statement. Errors that are not about a single object (e.g. a name that is taken in the target, or a value that
//! cannot be converted) still fail it.
struct SQLiteCopyDatabase {
	static void Register(DBConfig &config);
};

} // namespace duckdb
