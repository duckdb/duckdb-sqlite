#include "storage/sqlite_schema_entry.hpp"
#include "storage/sqlite_table_entry.hpp"
#include "storage/sqlite_transaction.hpp"
#include "duckdb/catalog/dependency_list.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/constraints/list.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/parser/parsed_data/alter_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/statement/select_statement.hpp"

namespace duckdb {

SQLiteSchemaEntry::SQLiteSchemaEntry(Catalog &catalog, CreateSchemaInfo &info) : SchemaCatalogEntry(catalog, info) {
}

SQLiteTransaction &GetSQLiteTransaction(CatalogTransaction transaction) {
	if (!transaction.transaction) {
		throw InternalException("No transaction!?");
	}
	return transaction.transaction->Cast<SQLiteTransaction>();
}

//! As TableCatalogEntry::ColumnsToSQL, with the names quoted for SQLite, which has keywords that DuckDB does not
static string SQLiteColumnsToSQL(const ColumnList &columns, const vector<unique_ptr<Constraint>> &constraints) {
	logical_index_set_t not_null_columns;
	logical_index_set_t unique_columns;
	logical_index_set_t pk_columns;
	identifier_set_t multi_key_pks;
	vector<string> extra_constraints;
	for (auto &constraint : constraints) {
		if (constraint->type == ConstraintType::NOT_NULL) {
			not_null_columns.insert(constraint->Cast<NotNullConstraint>().index);
		} else if (constraint->type == ConstraintType::UNIQUE) {
			auto &unique = constraint->Cast<UniqueConstraint>();
			if (unique.HasIndex()) {
				(unique.IsPrimaryKey() ? pk_columns : unique_columns).insert(unique.GetIndex());
				continue;
			}
			vector<string> names;
			for (auto &name : unique.GetColumnNames()) {
				if (unique.IsPrimaryKey()) {
					multi_key_pks.insert(name);
				}
				names.push_back(SQLiteUtils::WriteOptionallyQuoted(name.GetIdentifierName()));
			}
			extra_constraints.push_back(StringUtil::Format("%s(%s)", unique.IsPrimaryKey() ? "PRIMARY KEY" : "UNIQUE",
			                                               StringUtil::Join(names, ", ")));
		} else if (constraint->type == ConstraintType::FOREIGN_KEY) {
			auto &foreign_key = constraint->Cast<ForeignKeyConstraint>();
			if (foreign_key.info.type == ForeignKeyType::FK_TYPE_FOREIGN_KEY_TABLE ||
			    foreign_key.info.type == ForeignKeyType::FK_TYPE_SELF_REFERENCE_TABLE) {
				extra_constraints.push_back(constraint->ToString());
			}
		} else {
			extra_constraints.push_back(constraint->ToString());
		}
	}
	vector<string> definitions;
	for (auto &column : columns.Logical()) {
		auto &name = column.Name().GetIdentifierName();
		// the type, collation and default follow the name that DuckDB writes
		auto definition = SQLiteUtils::WriteOptionallyQuoted(name) +
		                  column.ToSQLString().substr(SQLIdentifier::ToString(name).size());
		bool is_single_key_pk = pk_columns.count(column.Logical()) > 0;
		bool is_multi_key_pk = multi_key_pks.count(column.Name()) > 0;
		if (not_null_columns.count(column.Logical()) && !is_single_key_pk && !is_multi_key_pk) {
			definition += " NOT NULL";
		}
		if (is_single_key_pk) {
			definition += " PRIMARY KEY";
		}
		if (unique_columns.count(column.Logical())) {
			definition += " UNIQUE";
		}
		definitions.push_back(std::move(definition));
	}
	for (auto &extra_constraint : extra_constraints) {
		definitions.push_back(extra_constraint);
	}
	return "(" + StringUtil::Join(definitions, ", ") + ")";
}

string GetCreateTableSQL(CreateTableInfo &info) {
	for (idx_t i = 0; i < info.columns.LogicalColumnCount(); i++) {
		auto &col = info.columns.GetColumnMutable(LogicalIndex(i));
		col.SetType(SQLiteUtils::ToSQLiteType(col.GetType()));
	}

	std::stringstream ss;
	ss << "CREATE TABLE ";
	if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
		ss << "IF NOT EXISTS ";
	}
	ss << SQLiteUtils::WriteOptionallyQuoted(info.GetTableName().GetIdentifierName());
	ss << SQLiteColumnsToSQL(info.columns, info.constraints);
	ss << ";";
	return ss.str();
}

void SQLiteSchemaEntry::TryDropEntry(ClientContext &context, CatalogType catalog_type, const string &name) {
	DropInfo info;
	info.type = catalog_type;
	info.SetName(Identifier(name));
	info.cascade = false;
	info.if_not_found = OnEntryNotFound::RETURN_NULL;
	DropEntry(context, info);
}

optional_ptr<CatalogEntry> SQLiteSchemaEntry::CreateTable(CatalogTransaction transaction, BoundCreateTableInfo &info) {
	auto &sqlite_transaction = GetSQLiteTransaction(transaction);
	auto &base_info = info.Base();
	auto table_name = base_info.GetTableName();
	if (base_info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT) {
		// CREATE OR REPLACE - drop any existing entries first (if any)
		TryDropEntry(transaction.GetContext(), CatalogType::TABLE_ENTRY, table_name.GetIdentifierName());
	}

	sqlite_transaction.GetDB(transaction.GetContext()).Execute(GetCreateTableSQL(base_info));
	return GetEntry(transaction, CatalogType::TABLE_ENTRY, table_name);
}

optional_ptr<CatalogEntry> SQLiteSchemaEntry::CreateFunction(CatalogTransaction transaction, CreateFunctionInfo &info) {
	throw BinderException("SQLite databases do not support creating functions");
}

void RewriteDuckDBOperatorsForSQLite(ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &func = expr.Cast<FunctionExpression>();
		auto *sqlite_op = SQLiteUtils::ToSQLiteOperator(func.FunctionName().GetIdentifierName());
		if (sqlite_op) {
			func.SetFunctionName(sqlite_op);
		}
	}
	ParsedExpressionIterator::EnumerateChildren(expr, RewriteDuckDBOperatorsForSQLite);
}

void UnqualifyColumnReferences(ParsedExpression &expr) {
	if (expr.GetExpressionType() == ExpressionType::COLUMN_REF) {
		auto &colref = expr.Cast<ColumnRefExpression>();
		auto name = std::move(colref.ColumnNamesMutable().back());
		colref.ColumnNamesMutable() = {std::move(name)};
		return;
	}
	ParsedExpressionIterator::EnumerateChildren(expr, UnqualifyColumnReferences);
}

string GetCreateIndexSQL(CreateIndexInfo &info, TableCatalogEntry &tbl) {
	string sql;
	sql = "CREATE";
	if (info.constraint_type == IndexConstraintType::UNIQUE) {
		sql += " UNIQUE";
	}
	sql += " INDEX ";
	if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
		sql += " IF NOT EXISTS ";
	}
	sql += SQLiteUtils::WriteOptionallyQuoted(info.GetIndexName().GetIdentifierName());
	sql += " ON ";
	sql += SQLiteUtils::WriteOptionallyQuoted(tbl.name.GetIdentifierName());
	sql += "(";
	for (idx_t i = 0; i < info.parsed_expressions.size(); i++) {
		if (i > 0) {
			sql += ", ";
		}
		UnqualifyColumnReferences(*info.parsed_expressions[i]);
		if (info.parsed_expressions[i]->GetExpressionType() == ExpressionType::COLUMN_REF) {
			auto &column_name = info.parsed_expressions[i]->Cast<ColumnRefExpression>().GetColumnName();
			sql += SQLiteUtils::WriteOptionallyQuoted(column_name.GetIdentifierName());
			continue;
		}
		RewriteDuckDBOperatorsForSQLite(*info.parsed_expressions[i]);
		sql += info.parsed_expressions[i]->ToString();
	}
	sql += ")";
	return sql;
}

optional_ptr<CatalogEntry> SQLiteSchemaEntry::CreateIndex(CatalogTransaction transaction, CreateIndexInfo &info,
                                                          TableCatalogEntry &table) {
	auto &sqlite_transaction = SQLiteTransaction::Get(transaction.GetContext(), table.catalog);
	sqlite_transaction.GetDB(transaction.GetContext()).Execute(GetCreateIndexSQL(info, table));
	return nullptr;
}

string GetCreateViewSQL(CreateViewInfo &info) {
	string sql;
	sql = "CREATE VIEW ";
	if (info.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
		sql += "IF NOT EXISTS ";
	}
	sql += SQLiteUtils::WriteOptionallyQuoted(info.GetViewName().GetIdentifierName());
	sql += " ";
	if (!info.aliases.empty()) {
		sql += "(";
		for (idx_t i = 0; i < info.aliases.size(); i++) {
			if (i > 0) {
				sql += ", ";
			}
			auto &alias = info.aliases[i];
			sql += SQLiteUtils::WriteOptionallyQuoted(alias.GetIdentifierName());
		}
		sql += ") ";
	}
	sql += "AS ";
	auto sqlite_query = unique_ptr_cast<SQLStatement, SelectStatement>(info.query->Copy());
	ParsedExpressionIterator::EnumerateQueryNodeChildren(
	    *sqlite_query->node, [](unique_ptr<ParsedExpression> &child) { RewriteDuckDBOperatorsForSQLite(*child); });
	sql += sqlite_query->ToString();
	return sql;
}

optional_ptr<CatalogEntry> SQLiteSchemaEntry::CreateView(CatalogTransaction transaction, CreateViewInfo &info) {
	if (info.sql.empty()) {
		throw BinderException("Cannot create view in SQLite that originated from "
		                      "an empty SQL statement");
	}
	if (info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT) {
		// CREATE OR REPLACE - drop any existing entries first (if any)
		TryDropEntry(transaction.GetContext(), CatalogType::VIEW_ENTRY, info.GetViewName().GetIdentifierName());
	}
	auto &sqlite_transaction = GetSQLiteTransaction(transaction);
	sqlite_transaction.GetDB(transaction.GetContext()).Execute(GetCreateViewSQL(info));
	return GetEntry(transaction, CatalogType::VIEW_ENTRY, info.GetViewName());
}

optional_ptr<CatalogEntry> SQLiteSchemaEntry::CreateSequence(CatalogTransaction transaction, CreateSequenceInfo &info) {
	throw BinderException("SQLite databases do not support creating sequences");
}

optional_ptr<CatalogEntry> SQLiteSchemaEntry::CreateTableFunction(CatalogTransaction transaction,
                                                                  CreateTableFunctionInfo &info) {
	throw BinderException("SQLite databases do not support creating table functions");
}

optional_ptr<CatalogEntry> SQLiteSchemaEntry::CreateCopyFunction(CatalogTransaction transaction,
                                                                 CreateCopyFunctionInfo &info) {
	throw BinderException("SQLite databases do not support creating copy functions");
}

optional_ptr<CatalogEntry> SQLiteSchemaEntry::CreatePragmaFunction(CatalogTransaction transaction,
                                                                   CreatePragmaFunctionInfo &info) {
	throw BinderException("SQLite databases do not support creating pragma functions");
}

optional_ptr<CatalogEntry> SQLiteSchemaEntry::CreateType(CatalogTransaction transaction, CreateTypeInfo &info) {
	throw BinderException("SQLite databases do not support creating types");
}

void SQLiteSchemaEntry::AlterTable(ClientContext &context, SQLiteTransaction &sqlite_transaction,
                                   RenameTableInfo &info) {
	string sql = "ALTER TABLE ";
	sql += SQLiteUtils::WriteOptionallyQuoted(info.GetQualifiedName().Name().GetIdentifierName());
	sql += " RENAME TO ";
	sql += SQLiteUtils::WriteOptionallyQuoted(info.new_table_name.GetIdentifierName());
	sqlite_transaction.GetDB(context).Execute(sql);
}

void SQLiteSchemaEntry::AlterTable(ClientContext &context, SQLiteTransaction &sqlite_transaction,
                                   RenameColumnInfo &info) {
	string sql = "ALTER TABLE ";
	sql += SQLiteUtils::WriteOptionallyQuoted(info.GetQualifiedName().Name().GetIdentifierName());
	sql += " RENAME COLUMN  ";
	sql += SQLiteUtils::WriteOptionallyQuoted(info.old_name.GetIdentifierName());
	sql += " TO ";
	sql += SQLiteUtils::WriteOptionallyQuoted(info.new_name.GetIdentifierName());
	sqlite_transaction.GetDB(context).Execute(sql);
}

void SQLiteSchemaEntry::AlterTable(ClientContext &context, SQLiteTransaction &sqlite_transaction, AddColumnInfo &info) {
	if (info.if_column_not_exists) {
		if (sqlite_transaction.GetDB(context).ColumnExists(info.GetQualifiedName().Name().GetIdentifierName(),
		                                                   info.new_column.GetName().GetIdentifierName())) {
			return;
		}
	}
	string sql = "ALTER TABLE ";
	sql += SQLiteUtils::WriteOptionallyQuoted(info.GetQualifiedName().Name().GetIdentifierName());
	sql += " ADD COLUMN  ";
	sql += SQLiteUtils::WriteOptionallyQuoted(info.new_column.Name().GetIdentifierName());
	sql += " ";
	sql += info.new_column.Type().ToString();
	sqlite_transaction.GetDB(context).Execute(sql);
}

void SQLiteSchemaEntry::AlterTable(ClientContext &context, SQLiteTransaction &sqlite_transaction,
                                   RemoveColumnInfo &info) {
	if (info.if_column_exists) {
		if (!sqlite_transaction.GetDB(context).ColumnExists(info.GetQualifiedName().Name().GetIdentifierName(),
		                                                    info.removed_column.GetIdentifierName())) {
			return;
		}
	}
	string sql = "ALTER TABLE ";
	sql += SQLiteUtils::WriteOptionallyQuoted(info.GetQualifiedName().Name().GetIdentifierName());
	sql += " DROP COLUMN  ";
	sql += SQLiteUtils::WriteOptionallyQuoted(info.removed_column.GetIdentifierName());
	sqlite_transaction.GetDB(context).Execute(sql);
}

void SQLiteSchemaEntry::Alter(CatalogTransaction catalog_transaction, AlterInfo &info) {
	if (info.type != AlterType::ALTER_TABLE) {
		throw BinderException("Only altering tables is supported for now");
	}
	auto &alter = info.Cast<AlterTableInfo>();
	auto &context = catalog_transaction.GetContext();
	auto &transaction = SQLiteTransaction::Get(context, catalog);
	switch (alter.alter_table_type) {
	case AlterTableType::RENAME_TABLE:
		AlterTable(context, transaction, alter.Cast<RenameTableInfo>());
		break;
	case AlterTableType::RENAME_COLUMN:
		AlterTable(context, transaction, alter.Cast<RenameColumnInfo>());
		break;
	case AlterTableType::ADD_COLUMN:
		AlterTable(context, transaction, alter.Cast<AddColumnInfo>());
		break;
	case AlterTableType::REMOVE_COLUMN:
		AlterTable(context, transaction, alter.Cast<RemoveColumnInfo>());
		break;
	default:
		throw BinderException("Unsupported ALTER TABLE type - SQLite tables only "
		                      "support RENAME TABLE, RENAME COLUMN, "
		                      "ADD COLUMN and DROP COLUMN");
	}
	transaction.ClearTableEntry(info.GetQualifiedName().Name().GetIdentifierName());
}

void SQLiteSchemaEntry::Scan(ClientContext &context, CatalogType type,
                             const std::function<void(CatalogEntry &)> &callback) {
	auto &transaction = SQLiteTransaction::Get(context, catalog);
	vector<string> entries;
	switch (type) {
	case CatalogType::TABLE_ENTRY:
		entries = transaction.GetDB(context).GetTables();
		break;
	case CatalogType::VIEW_ENTRY:
		entries = transaction.GetDB(context).GetEntries("view");
		break;
	case CatalogType::INDEX_ENTRY:
		entries = transaction.GetDB(context).GetEntries("index");
		break;
	default:
		// no entries of this catalog type
		return;
	}
	for (auto &entry_name : entries) {
		callback(*GetEntry(GetCatalogTransaction(context), type, Identifier(entry_name)));
	}
}
void SQLiteSchemaEntry::Scan(CatalogType type, const std::function<void(CatalogEntry &)> &callback) {
	throw InternalException("Scan");
}

void SQLiteSchemaEntry::DropEntry(ClientContext &context, DropInfo &info) {
	switch (info.type) {
	case CatalogType::TABLE_ENTRY:
	case CatalogType::VIEW_ENTRY:
	case CatalogType::INDEX_ENTRY:
		break;
	default:
		throw BinderException("SQLite databases do not support dropping entries of type \"%s\"",
		                      CatalogTypeToString(type));
	}
	auto table = GetEntry(GetCatalogTransaction(context), info.type, info.GetQualifiedName().Name());
	if (!table) {
		if (info.if_not_found == OnEntryNotFound::RETURN_NULL) {
			return;
		}
		throw InternalException("Failed to drop entry \"%s\" - could not find entry", info.GetQualifiedName().Name());
	}
	auto &transaction = SQLiteTransaction::Get(context, catalog);
	transaction.DropEntry(context, info.type, info.GetQualifiedName().Name().GetIdentifierName(), info.cascade);
}

optional_ptr<CatalogEntry> SQLiteSchemaEntry::LookupEntry(CatalogTransaction transaction,
                                                          const EntryLookupInfo &lookup_info) {
	auto &sqlite_transaction = GetSQLiteTransaction(transaction);
	switch (lookup_info.GetCatalogType()) {
	case CatalogType::INDEX_ENTRY:
	case CatalogType::TABLE_ENTRY:
	case CatalogType::VIEW_ENTRY:
		return sqlite_transaction.GetCatalogEntry(transaction.GetContext(), lookup_info.GetEntryName());
	default:
		return nullptr;
	}
}

} // namespace duckdb
