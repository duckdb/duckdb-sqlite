//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/sqlite_transaction.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/transaction/transaction.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/atomic.hpp"
#include "sqlite_db.hpp"

namespace duckdb {
class SQLiteCatalog;
class SQLiteTableEntry;
class SQLiteCatalogMap;

class SQLiteTransaction : public Transaction {
public:
	SQLiteTransaction(SQLiteCatalog &sqlite_catalog, TransactionManager &manager, Context &context);
	~SQLiteTransaction() override;

	void Start();
	void Commit();
	void Rollback();

	SQLiteDB &GetDB(ClientContext &context);
	optional_ptr<CatalogEntry> GetCatalogEntry(ClientContext &context, const string &table_name);
	void DropEntry(ClientContext &context, CatalogType type, const string &table_name, bool cascade);
	void ClearTableEntry(const string &table_name);
	//! Remove all cached catalog entries - after a statement that was executed in SQLite modified them
	void ClearCatalogCache();
	//! Make the cached table entries read their row id range again - after a statement that was executed in SQLite
	//! wrote to the database
	void ClearRowIdInfo();
	//! Make the cached entry of a table, if any, read its row id range again - after the transaction wrote to it
	void ClearRowIdInfo(const string &table_name);

	static SQLiteTransaction &Get(ClientContext &context, Catalog &catalog);

private:
	SQLiteCatalog &sqlite_catalog;
	SQLiteDB *db = nullptr;
	SQLiteDB owned_db;
	unique_ptr<SQLiteCatalogMap> catalog_map;

	// On-disk (local and remote) databases defer their connection open + BEGIN to first use (GetDB()) so
	// no I/O runs while the MetaTransaction lock is held in StartTransaction(). In-memory databases
	// are initialized in the constructor. `initialized` is atomic for the
	// lock-free fast path in GetDB(); `started` is written in Start() (before any scan thread) or under
	// init_lock in GetDB(), and read in Start(), Commit, and Rollback (the latter two after the scans
	// join), so it needs no atomic.
	mutex init_lock;
	atomic<bool> initialized {false};
	bool started = false;
};

} // namespace duckdb
