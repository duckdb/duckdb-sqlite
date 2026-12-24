#include "storage/sqlite_copy_database.hpp"

#include "duckdb/catalog/catalog_entry/index_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/view_catalog_entry.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/index/unbound_index.hpp"
#include "duckdb/execution/operator/persistent/physical_export.hpp"
#include "duckdb/logging/logger.hpp"
#include "duckdb/parser/constraints/list.hpp"
#include "duckdb/parser/expression/list.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/copy_database_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression_binder/constant_binder.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/planner/operator/logical_extension_operator.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator_extension.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/planner/planner_extension.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "sqlite_db.hpp"
#include "sqlite_stmt.hpp"
#include "sqlite_utils.hpp"
#include "storage/sqlite_catalog.hpp"
#include "storage/sqlite_schema_entry.hpp"
#include "storage/sqlite_table_entry.hpp"
#include "storage/sqlite_transaction.hpp"

namespace duckdb {

static bool IsSQLiteCatalog(Catalog &catalog) {
	return catalog.GetCatalogType() == "sqlite";
}

//! Names with this prefix are reserved for the internal objects of SQLite
static bool IsReservedName(const string &name) {
	return StringUtil::StartsWith(StringUtil::Lower(name), "sqlite_");
}

//! The first line of an error that is about a single object - errors that are not are thrown again
static string GetSkipReason(const std::exception &ex) {
	ErrorData error(ex);
	switch (error.Type()) {
	case ExceptionType::BINDER:
	case ExceptionType::CATALOG:
	case ExceptionType::PARSER:
	case ExceptionType::SYNTAX:
	case ExceptionType::NOT_IMPLEMENTED:
	case ExceptionType::INVALID_INPUT:
	case ExceptionType::CONVERSION:
	case ExceptionType::OUT_OF_RANGE:
	case ExceptionType::MISMATCH_TYPE:
	case ExceptionType::INVALID_TYPE:
	case ExceptionType::EXPRESSION:
	case ExceptionType::EXECUTOR:
	// the errors of SQLite
	case ExceptionType::INVALID:
		break;
	default:
		error.Throw();
	}
	auto &message = error.RawMessage();
	return message.substr(0, message.find('\n'));
}

//! Binds a query in a database, sets the reason if it uses an object of another database. DuckDB also looks up names in
//! the current database: a name that is missing in the database of the query can resolve to an unrelated object.
static void CheckForeignReferences(ClientContext &context, Catalog &catalog, const SelectStatement &query,
                                   string &reason) {
	auto binder = Binder::CreateBinder(context);
	binder->SetSearchPath(catalog, Identifier::DefaultSchema());
	binder->SetCatalogLookupCallback([&](CatalogEntry &entry) {
		auto &entry_catalog = entry.ParentCatalog();
		if (&entry_catalog == &catalog || entry_catalog.IsSystemCatalog() || !reason.empty()) {
			return;
		}
		reason = StringUtil::Format("it references \"%s\" in another database, \"%s\"", entry.name.GetIdentifierName(),
		                            entry_catalog.GetName().GetIdentifierName());
	});
	auto copy = query.Copy();
	binder->Bind(*copy);
}

//! As CheckForeignReferences, throws if there are any
static void VerifyNoForeignReferences(ClientContext &context, Catalog &catalog, const SelectStatement &query) {
	string reason;
	CheckForeignReferences(context, catalog, query, reason);
	if (!reason.empty()) {
		throw BinderException(reason);
	}
}

//! Verifies expressions, which can use the columns of a table (if any)
static void VerifyNoForeignReferences(ClientContext &context, Catalog &catalog,
                                      vector<unique_ptr<ParsedExpression>> expressions, unique_ptr<TableRef> table) {
	auto node = make_uniq<SelectNode>();
	node->select_list = std::move(expressions);
	node->from_table = table ? std::move(table) : make_uniq<EmptyTableRef>();
	SelectStatement query;
	query.node = std::move(node);
	VerifyNoForeignReferences(context, catalog, query);
}

//===--------------------------------------------------------------------===//
// Source Objects
//===--------------------------------------------------------------------===//
//! Collects the objects of the source database that can be copied, warns about the others if report is set
class CopyDatabaseSource {
public:
	CopyDatabaseSource(ClientContext &context, Catalog &source, Catalog &target, bool report)
	    : context(context), source(source), from_sqlite(IsSQLiteCatalog(source)), to_sqlite(IsSQLiteCatalog(target)),
	      report(report) {
		if (from_sqlite) {
			CollectSQLite();
		} else {
			CollectDuckDB();
		}
	}

	vector<reference<TableCatalogEntry>> tables;
	vector<reference<ViewCatalogEntry>> views;
	vector<reference<IndexCatalogEntry>> indexes;
	//! The CREATE VIEW statements of the views of a SQLite database
	vector<pair<string, string>> sqlite_views;
	//! The names of the indexes of a SQLite database that is copied to SQLite, DuckDB cannot read all of them
	vector<string> sqlite_indexes;

public:
	void Warn(const string &message) {
		if (report) {
			DUCKDB_LOG_WARNING(context, "COPY FROM DATABASE: " + message);
		}
	}
	void WarnSkipped(const string &type, const string &name, const string &reason) {
		Warn(StringUtil::Format("skipped %s \"%s\": %s", type, name, reason));
	}

private:
	void CollectSQLite() {
		auto &transaction = SQLiteTransaction::Get(context, source);
		auto &db = transaction.GetDB(context);
		case_insensitive_set_t shadow_tables;
		{
			// the tables in which a virtual table (e.g. a full text index) stores its data
			auto stmt = db.Prepare("SELECT name FROM pragma_table_list WHERE schema='main' AND type='shadow'");
			while (stmt.Step()) {
				shadow_tables.insert(stmt.GetValue<string>(0));
			}
		}
		for (auto &name : db.GetTables()) {
			if (IsReservedName(name) || shadow_tables.count(name) > 0) {
				// not created by the user, and of no use outside of the source database
				continue;
			}
			try {
				tables.push_back(transaction.GetCatalogEntry(context, name)->Cast<TableCatalogEntry>());
			} catch (std::exception &ex) {
				WarnSkipped("table", name, GetSkipReason(ex));
			}
		}
		if (!report) {
			// only the tables have data
			return;
		}
		for (auto &name : db.GetEntries("view")) {
			string sql;
			db.GetViewInfo(name, sql);
			sqlite_views.emplace_back(name, std::move(sql));
		}
		if (to_sqlite) {
			sqlite_indexes = db.GetEntries("index");
		}
		for (auto &name : to_sqlite ? vector<string>() : db.GetEntries("index")) {
			try {
				indexes.push_back(transaction.GetCatalogEntry(context, name)->Cast<IndexCatalogEntry>());
			} catch (std::exception &ex) {
				WarnSkipped("index", name, GetSkipReason(ex));
			}
		}
		for (auto &name : db.GetEntries("trigger")) {
			WarnSkipped("trigger", name, "SQLite triggers cannot be copied");
		}
	}

	void CollectDuckDB() {
		auto default_schema = source.GetDefaultSchema();
		auto main_schema = default_schema ? *default_schema : Identifier::DefaultSchema();
		for (auto &entry_ref : PhysicalExport::GetNaiveExportOrder(context, source)) {
			auto &entry = entry_ref.get();
			auto &name = entry.name.GetIdentifierName();
			if (entry.type == CatalogType::SCHEMA_ENTRY) {
				auto schema_path = entry.Cast<SchemaCatalogEntry>().GetSchemaPath();
				if (schema_path.size() > 1 || schema_path[0] != main_schema) {
					WarnSkipped("schema", name, "SQLite databases have a single schema, its objects are not copied");
				}
				continue;
			}
			auto schema_path = entry.ParentSchema().GetSchemaPath();
			if (schema_path.size() > 1 || schema_path[0] != main_schema) {
				// reported with the schema
				continue;
			}
			switch (entry.type) {
			case CatalogType::SEQUENCE_ENTRY:
				WarnSkipped("sequence", name, "SQLite does not support sequences");
				continue;
			case CatalogType::TYPE_ENTRY:
				WarnSkipped("type", name, "SQLite does not support user-defined types");
				continue;
			case CatalogType::MACRO_ENTRY:
			case CatalogType::TABLE_MACRO_ENTRY:
				WarnSkipped("macro", name, "SQLite does not support macros");
				continue;
			default:
				break;
			}
			if (IsReservedName(name)) {
				WarnSkipped(StringUtil::Lower(CatalogTypeToString(entry.type)), name,
				            "names that start with \"sqlite_\" are reserved in SQLite");
				continue;
			}
			switch (entry.type) {
			case CatalogType::TABLE_ENTRY: {
				auto &table = entry.Cast<TableCatalogEntry>();
				tables.push_back(table);
				table.ScanTriggers(source.GetCatalogTransaction(context), [&](CatalogEntry &trigger) {
					WarnSkipped("trigger", trigger.name.GetIdentifierName(), "DuckDB triggers cannot be copied");
				});
				break;
			}
			case CatalogType::VIEW_ENTRY:
				views.push_back(entry.Cast<ViewCatalogEntry>());
				break;
			case CatalogType::INDEX_ENTRY:
				indexes.push_back(entry.Cast<IndexCatalogEntry>());
				break;
			default:
				WarnSkipped(StringUtil::Lower(CatalogTypeToString(entry.type)), name, "it cannot be stored in SQLite");
				break;
			}
		}
	}

public:
	ClientContext &context;
	Catalog &source;
	const bool from_sqlite;
	const bool to_sqlite;

private:
	const bool report;
};

//===--------------------------------------------------------------------===//
// Expressions
//===--------------------------------------------------------------------===//
//! The kinds of values for which SQLite computes the same results as DuckDB
enum class PortableKind : uint8_t { NOT_PORTABLE, NULL_VALUE, INTEGER, NUMBER, TEXT };

//! The kind of the values of an expression, NOT_PORTABLE unless SQLite computes exactly what DuckDB does. SQLite also
//! accepts expressions that it computes differently: 5 / 2 is 2, and a DECIMAL or a DATE is stored as text.
static PortableKind GetPortableKind(const ParsedExpression &expr, const ColumnList &columns) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		auto &type = columns.GetColumn(expr.Cast<ColumnRefExpression>().GetColumnName()).Type();
		switch (type.id()) {
		case LogicalTypeId::TINYINT:
		case LogicalTypeId::SMALLINT:
		case LogicalTypeId::INTEGER:
		case LogicalTypeId::BIGINT:
		case LogicalTypeId::UTINYINT:
		case LogicalTypeId::USMALLINT:
		case LogicalTypeId::UINTEGER:
			return PortableKind::INTEGER;
		case LogicalTypeId::DOUBLE:
			return PortableKind::NUMBER;
		case LogicalTypeId::VARCHAR:
			// the collation is not copied
			return type.HasAlias() || !StringType::GetCollation(type).empty() ? PortableKind::NOT_PORTABLE
			                                                                  : PortableKind::TEXT;
		default:
			return PortableKind::NOT_PORTABLE;
		}
	}
	case ExpressionClass::CONSTANT: {
		auto &literal = expr.Cast<ConstantExpression>().GetLiteral();
		int64_t integer;
		switch (literal.kind) {
		case LiteralKind::NULL_LITERAL:
			return PortableKind::NULL_VALUE;
		case LiteralKind::INTEGER:
			return literal.TryGetInt64(integer) ? PortableKind::INTEGER : PortableKind::NOT_PORTABLE;
		case LiteralKind::NUMERIC:
			return PortableKind::NUMBER;
		case LiteralKind::STRING:
			return PortableKind::TEXT;
		default:
			return PortableKind::NOT_PORTABLE;
		}
	}
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		auto &name = function.FunctionName().GetIdentifierName();
		if (name != "+" && name != "-" && name != "*") {
			return PortableKind::NOT_PORTABLE;
		}
		for (auto &argument : function.GetArguments()) {
			if (GetPortableKind(argument.GetExpression(), columns) != PortableKind::INTEGER) {
				return PortableKind::NOT_PORTABLE;
			}
		}
		return PortableKind::INTEGER;
	}
	default:
		return PortableKind::NOT_PORTABLE;
	}
}

static bool AreComparable(const vector<const_reference<ParsedExpression>> &operands, const ColumnList &columns) {
	bool has_number = false;
	bool has_text = false;
	for (auto &operand : operands) {
		switch (GetPortableKind(operand.get(), columns)) {
		case PortableKind::NOT_PORTABLE:
			return false;
		case PortableKind::INTEGER:
		case PortableKind::NUMBER:
			has_number = true;
			break;
		case PortableKind::TEXT:
			has_text = true;
			break;
		default:
			break;
		}
	}
	return !has_number || !has_text;
}

//! Whether SQLite evaluates a condition to what DuckDB evaluates it to
static bool IsPortableCondition(const ParsedExpression &expr, const ColumnList &columns) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::CONJUNCTION:
		for (auto &child : expr.Cast<ConjunctionExpression>().GetChildren()) {
			if (!IsPortableCondition(*child, columns)) {
				return false;
			}
		}
		return true;
	case ExpressionClass::COMPARISON: {
		switch (expr.GetExpressionType()) {
		case ExpressionType::COMPARE_EQUAL:
		case ExpressionType::COMPARE_NOTEQUAL:
		case ExpressionType::COMPARE_LESSTHAN:
		case ExpressionType::COMPARE_GREATERTHAN:
		case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
			break;
		default:
			return false;
		}
		auto &comparison = expr.Cast<ComparisonExpression>();
		return AreComparable({comparison.Left(), comparison.Right()}, columns);
	}
	case ExpressionClass::BETWEEN: {
		auto &between = expr.Cast<BetweenExpression>();
		return AreComparable({between.Input(), between.LowerBound(), between.UpperBound()}, columns);
	}
	case ExpressionClass::OPERATOR: {
		auto &children = expr.Cast<OperatorExpression>().GetChildren();
		switch (expr.GetExpressionType()) {
		case ExpressionType::OPERATOR_NOT:
			return IsPortableCondition(*children[0], columns);
		case ExpressionType::OPERATOR_IS_NULL:
		case ExpressionType::OPERATOR_IS_NOT_NULL:
			return children[0]->GetExpressionClass() == ExpressionClass::COLUMN_REF;
		case ExpressionType::COMPARE_IN:
		case ExpressionType::COMPARE_NOT_IN: {
			vector<const_reference<ParsedExpression>> operands;
			for (auto &child : children) {
				operands.push_back(*child);
			}
			return AreComparable(operands, columns);
		}
		default:
			return false;
		}
	}
	default:
		return false;
	}
}

//! Converts the default value of a DuckDB column for SQLite: to the constant that it evaluates to. Returns nullptr and
//! sets the reason if there is none.
static unique_ptr<ParsedExpression> GetSQLiteDefault(ClientContext &context, const ColumnDefinition &column,
                                                     string &reason) {
	auto &default_value = column.DefaultValue();
	if (column.Type().id() == LogicalTypeId::DATE &&
	    StringUtil::CIEquals(StringUtil::Replace(default_value.ToString(), "()", ""), "current_date")) {
		// a keyword in SQLite, with the format in which dates are stored
		return default_value.Copy();
	}
	Value value;
	try {
		auto binder = Binder::CreateBinder(context);
		ConstantBinder constant_binder(*binder, context, "DEFAULT value");
		constant_binder.target_type = column.Type();
		auto bound = constant_binder.Bind(default_value);
		// functions that depend on the query or the session (e.g. now()) are constants after binding, but require a
		// rebind
		if (!bound->IsFoldable() || !bound->IsConsistent() || binder->GetStatementProperties().always_require_rebind) {
			reason = StringUtil::Format("%s is not a constant", default_value.ToString());
			return nullptr;
		}
		value = ExpressionExecutor::EvaluateScalar(context, *bound)
		            .CastAs(context, SQLiteUtils::ToSQLiteType(column.Type()));
	} catch (std::exception &ex) {
		reason = GetSkipReason(ex);
		return nullptr;
	}
	if (value.IsNull()) {
		return make_uniq<ConstantExpression>(Literal::Null());
	}
	switch (value.type().id()) {
	case LogicalTypeId::BIGINT:
		return make_uniq<ConstantExpression>(Literal::Integer(value.GetValue<int64_t>()));
	case LogicalTypeId::VARCHAR: {
		auto text = value.GetValue<string>();
		if (text.find('\0') == string::npos) {
			return make_uniq<ConstantExpression>(Literal::String(std::move(text)));
		}
		break;
	}
	case LogicalTypeId::DOUBLE:
		if (Value::DoubleIsFinite(value.GetValue<double>())) {
			return make_uniq<ConstantExpression>(Literal::Number(value.ToString()));
		}
		break;
	case LogicalTypeId::BLOB: {
		string hex;
		for (auto c : value.GetValueUnsafe<string>()) {
			hex += StringUtil::Format("%02x", static_cast<uint8_t>(c));
		}
		return make_uniq<ConstantExpression>(Literal::Hex(std::move(hex)));
	}
	default:
		break;
	}
	reason = StringUtil::Format("%s cannot be written in SQLite", default_value.ToString());
	return nullptr;
}

//===--------------------------------------------------------------------===//
// Copy into SQLite
//===--------------------------------------------------------------------===//
class CopySchemaToSQLite {
public:
	CopySchemaToSQLite(ClientContext &context, CopyDatabaseSource &source, Catalog &target)
	    : context(context), source(source), transaction(SQLiteTransaction::Get(context, target)),
	      db(transaction.GetDB(context)) {
	}

	void Copy() {
		for (auto &table : source.tables) {
			CopyTable(table.get());
		}
		CopyViews();
		for (auto &name : source.sqlite_indexes) {
			if (CheckName("index", name)) {
				TryCreateFromSource("index", name, GetSourceSQL("index", name));
			}
		}
		for (auto &index : source.indexes) {
			CopyIndex(index.get());
		}
	}

private:
	//! Tables, views and indexes share a namespace in SQLite. Returns false if the copy itself has used the name
	bool CheckName(const string &type, const string &name) {
		if (created_names.count(name) > 0) {
			source.WarnSkipped(type, name, "SQLite has a single namespace, which has another object with this name");
			return false;
		}
		if (db.GetEntryType(name) != CatalogType::INVALID) {
			throw CatalogException("Cannot copy %s \"%s\": the target SQLite database has an object with this name",
			                       type, name);
		}
		return true;
	}

	bool TryCreate(const string &type, const string &name, const string &sql) {
		string error;
		if (!db.TryPrepareStrict(sql, error)) {
			source.WarnSkipped(type, name, error);
			return false;
		}
		db.Execute(sql);
		created_names.insert(name);
		return true;
	}

	//! The statement that created an object of a SQLite database, empty for virtual tables
	string GetSourceSQL(const string &type, const string &name) {
		auto &source_db = SQLiteTransaction::Get(context, source.source).GetDB(context);
		auto stmt = source_db.Prepare(
		    StringUtil::Format("SELECT sql FROM sqlite_master WHERE type='%s' AND lower(name)=lower('%s') AND "
		                       "sql NOT LIKE 'CREATE VIRTUAL %%'",
		                       type, SQLiteUtils::SanitizeString(name)));
		return stmt.Step() ? stmt.GetValue<string>(0) : string();
	}

	void CopyTable(TableCatalogEntry &table) {
		auto &name = table.name.GetIdentifierName();
		if (!CheckName("table", name)) {
			return;
		}
		if (source.from_sqlite) {
			auto sql = GetSourceSQL("table", name);
			if (!sql.empty()) {
				TryCreateFromSource("table", name, sql);
				return;
			}
		}
		auto info = unique_ptr_cast<CreateInfo, CreateTableInfo>(table.GetInfo());
		info->on_conflict = OnCreateConflict::ERROR_ON_CONFLICT;
		info->columns = GetSQLiteColumns(table);
		vector<unique_ptr<Constraint>> optional_constraints;
		auto constraints = std::move(info->constraints);
		info->constraints.clear();
		for (auto &constraint : constraints) {
			switch (constraint->type) {
			case ConstraintType::CHECK:
				if (!IsPortableCondition(*constraint->Cast<CheckConstraint>().expression, table.GetColumns())) {
					WarnConstraint(name, *constraint, "SQLite can evaluate it differently");
					break;
				}
				optional_constraints.push_back(std::move(constraint));
				break;
			case ConstraintType::FOREIGN_KEY: {
				auto &foreign_key = constraint->Cast<ForeignKeyConstraint>();
				if (foreign_key.info.type == ForeignKeyType::FK_TYPE_PRIMARY_KEY_TABLE) {
					// the referenced side, which the referencing table creates
					break;
				}
				optional_constraints.push_back(std::move(constraint));
				break;
			}
			default:
				info->constraints.push_back(std::move(constraint));
				break;
			}
		}
		for (auto &constraint : optional_constraints) {
			info->constraints.push_back(constraint->Copy());
			string error;
			if (!db.TryPrepareStrict(GetCreateTableSQL(*info), error)) {
				info->constraints.pop_back();
				// report the table itself if it cannot be created without the constraint either
				if (!db.TryPrepareStrict(GetCreateTableSQL(*info), error)) {
					break;
				}
				WarnConstraint(name, *constraint, "SQLite does not accept it");
			}
		}
		TryCreate("table", name, GetCreateTableSQL(*info));
	}

	void TryCreateFromSource(const string &type, const string &name, const string &sql) {
		// the source accepted the statement, it can use double quotes for strings
		SQLiteStatement stmt;
		if (!db.TryPrepare(sql, stmt)) {
			source.WarnSkipped(type, name, sqlite3_errmsg(db.db));
			return;
		}
		stmt.Close();
		db.Execute(sql);
		created_names.insert(name);
	}

	void WarnConstraint(const string &table_name, const Constraint &constraint, const string &reason) {
		source.Warn(StringUtil::Format("table \"%s\" is copied without the constraint %s: %s", table_name,
		                               constraint.ToString(), reason));
	}

	ColumnList GetSQLiteColumns(TableCatalogEntry &table) {
		ColumnList result;
		for (auto &column : table.GetColumns().Logical()) {
			auto &column_name = column.Name().GetIdentifierName();
			ColumnDefinition definition(column.Name(), column.Type());
			if (column.Type().id() == LogicalTypeId::VARCHAR && !StringType::GetCollation(column.Type()).empty()) {
				source.Warn(StringUtil::Format("column \"%s\" of table \"%s\" is copied without its collation",
				                               column_name, table.name.GetIdentifierName()));
			}
			if (column.Generated()) {
				// SQLite can compute other values than DuckDB - and DuckDB does not read generated columns of SQLite
				source.Warn(StringUtil::Format("generated column \"%s\" of table \"%s\" is copied as a regular column",
				                               column_name, table.name.GetIdentifierName()));
			} else if (column.HasDefaultValue()) {
				string reason;
				auto default_value = GetSQLiteDefault(context, column, reason);
				if (default_value) {
					definition.SetDefaultValue(std::move(default_value));
				} else {
					source.Warn(
					    StringUtil::Format("column \"%s\" of table \"%s\" is copied without its default value: %s",
					                       column_name, table.name.GetIdentifierName(), reason));
				}
			}
			result.AddColumn(std::move(definition));
		}
		return result;
	}

	void CopyViews() {
		for (auto &view : source.sqlite_views) {
			if (CheckName("view", view.first)) {
				TryCreateFromSource("view", view.first, view.second);
			}
		}
		vector<reference<ViewCatalogEntry>> pending;
		for (auto &view : source.views) {
			if (CheckName("view", view.get().name.GetIdentifierName())) {
				pending.push_back(view);
			}
		}
		// SQLite only resolves the query of a view when the view is used, and a view can use a view that is created
		// later: create all of them, then drop the ones that cannot be used until there are none left
		vector<reference<ViewCatalogEntry>> created;
		for (auto &view : pending) {
			auto info = unique_ptr_cast<CreateInfo, CreateViewInfo>(view.get().GetInfo());
			info->on_conflict = OnCreateConflict::ERROR_ON_CONFLICT;
			string reason;
			try {
				CheckForeignReferences(context, source.source, *info->query, reason);
			} catch (std::exception &ex) {
				// SQLite decides whether it can use the view
				GetSkipReason(ex);
			}
			if (!reason.empty()) {
				source.WarnSkipped("view", view.get().name.GetIdentifierName(), reason);
				continue;
			}
			if (TryCreate("view", view.get().name.GetIdentifierName(), GetCreateViewSQL(*info))) {
				created.push_back(view);
			}
		}
		bool dropped = true;
		while (dropped) {
			dropped = false;
			vector<reference<ViewCatalogEntry>> usable;
			for (auto &view : created) {
				auto &name = view.get().name.GetIdentifierName();
				auto quoted_name = SQLiteUtils::WriteQuotedAndEscaped(name, '"');
				string error;
				if (db.TryPrepareStrict("SELECT * FROM " + quoted_name, error)) {
					usable.push_back(view);
					continue;
				}
				db.Execute("DROP VIEW " + quoted_name);
				created_names.erase(name);
				source.WarnSkipped("view", name, error);
				dropped = true;
			}
			created = std::move(usable);
		}
	}

	void CopyIndex(IndexCatalogEntry &index) {
		auto &name = index.name.GetIdentifierName();
		if (!CheckName("index", name)) {
			return;
		}
		auto info = unique_ptr_cast<CreateInfo, CreateIndexInfo>(index.GetInfo());
		info->on_conflict = OnCreateConflict::ERROR_ON_CONFLICT;
		if (!info->index_type.empty() && !StringUtil::CIEquals(info->index_type, "ART")) {
			source.WarnSkipped("index", name,
			                   StringUtil::Format("SQLite does not support %s indexes", info->index_type));
			return;
		}
		optional_ptr<TableCatalogEntry> table;
		for (auto &entry : source.tables) {
			if (entry.get().name == info->table) {
				table = entry.get();
			}
		}
		if (!table || created_names.count(info->table.GetIdentifierName()) == 0) {
			source.WarnSkipped("index", name, "its table is not copied");
			return;
		}
		if (info->constraint_type == IndexConstraintType::UNIQUE) {
			// different values of the expression would make SQLite reject the rows
			for (auto &expr : info->parsed_expressions) {
				if (expr->GetExpressionClass() != ExpressionClass::COLUMN_REF &&
				    GetPortableKind(*expr, table->GetColumns()) == PortableKind::NOT_PORTABLE) {
					source.WarnSkipped(
					    "index", name,
					    StringUtil::Format("SQLite can evaluate the unique key %s differently", expr->ToString()));
					return;
				}
			}
		}
		TryCreate("index", name, GetCreateIndexSQL(*info, *table));
	}

private:
	ClientContext &context;
	CopyDatabaseSource &source;
	SQLiteTransaction &transaction;
	SQLiteDB &db;
	case_insensitive_set_t created_names;
};

//===--------------------------------------------------------------------===//
// Copy from SQLite into DuckDB
//===--------------------------------------------------------------------===//
class CopySchemaFromSQLite {
public:
	CopySchemaFromSQLite(ClientContext &context, CopyDatabaseSource &source, Catalog &target)
	    : context(context), source(source), db(SQLiteTransaction::Get(context, source.source).GetDB(context)),
	      target(target) {
	}

	void Copy() {
		for (auto &table : source.tables) {
			CopyTable(table.get().Cast<SQLiteTableEntry>());
		}
		CopyViews();
		for (auto &index : source.indexes) {
			CopyIndex(index.get());
		}
	}

private:
	QualifiedName GetTargetName(const string &name) {
		return QualifiedName(target.GetName(), Identifier::DefaultSchema(), Identifier(name));
	}

	bool QueryHasRows(const string &sql) {
		return db.Prepare(sql).Step();
	}

	//! SQLite does not list the CHECK constraints: look for "CHECK (" in the CREATE TABLE statement
	bool HasCheckConstraint(const string &table_name) {
		auto stmt = db.Prepare(
		    StringUtil::Format("SELECT lower(sql) FROM sqlite_master WHERE type='table' AND lower(name)=lower('%s')",
		                       SQLiteUtils::SanitizeString(table_name)));
		if (!stmt.Step()) {
			return false;
		}
		auto sql = stmt.GetValue<string>(0);
		static constexpr idx_t KEYWORD_SIZE = 5;
		for (auto pos = sql.find("check"); pos != string::npos; pos = sql.find("check", pos + 1)) {
			if (pos > 0 && (StringUtil::CharacterIsAlphaNumeric(sql[pos - 1]) || sql[pos - 1] == '_')) {
				continue;
			}
			auto end = pos + KEYWORD_SIZE;
			while (end < sql.size() && StringUtil::CharacterIsSpace(sql[end])) {
				end++;
			}
			if (end < sql.size() && sql[end] == '(') {
				return true;
			}
		}
		return false;
	}

	void CopyTable(SQLiteTableEntry &table) {
		auto &name = table.name.GetIdentifierName();
		auto info = unique_ptr_cast<CreateInfo, CreateTableInfo>(table.GetInfo());
		info->SetQualifiedName(GetTargetName(name));
		info->on_conflict = OnCreateConflict::ERROR_ON_CONFLICT;

		auto sanitized_name = SQLiteUtils::SanitizeString(name);
		identifier_map_t<string> current_defaults;
		{
			// the table entry reads these keywords as strings
			auto stmt = db.Prepare(StringUtil::Format("SELECT name, dflt_value FROM pragma_table_info('%s') WHERE "
			                                          "lower(dflt_value) IN ('current_timestamp', 'current_date', "
			                                          "'current_time')",
			                                          sanitized_name));
			while (stmt.Step()) {
				current_defaults[Identifier(stmt.GetValue<string>(0))] = StringUtil::Lower(stmt.GetValue<string>(1));
			}
		}

		ColumnList columns;
		for (auto &source_column : info->columns.Logical()) {
			auto column = source_column.Copy();
			auto current_default = current_defaults.find(column.Name());
			if (current_default != current_defaults.end()) {
				column.SetDefaultValue(make_uniq<ColumnRefExpression>(Identifier(current_default->second)));
				if (!column.Type().IsTemporal()) {
					source.Warn(StringUtil::Format("column \"%s\" of table \"%s\" is copied without its default "
					                               "value: %s has another format in DuckDB",
					                               column.Name().GetIdentifierName(), name, current_default->second));
					columns.AddColumn(ColumnDefinition(column.Name(), column.Type()));
					continue;
				}
			}
			if (!column.HasDefaultValue()) {
				columns.AddColumn(column.Copy());
				continue;
			}
			try {
				vector<unique_ptr<ParsedExpression>> expressions;
				expressions.push_back(column.DefaultValue().Copy());
				VerifyNoForeignReferences(context, target, std::move(expressions), nullptr);
				auto binder = Binder::CreateBinder(context);
				vector<unique_ptr<Expression>> bound_defaults;
				binder->BindDefaultValue(column, bound_defaults, target.GetName().GetIdentifierName());
				if (bound_defaults[0]->IsFoldable()) {
					// SQLite does not check that the value has the type of the column
					ExpressionExecutor::EvaluateScalar(context, *bound_defaults[0]);
				}
				columns.AddColumn(column.Copy());
			} catch (std::exception &ex) {
				source.Warn(StringUtil::Format("column \"%s\" of table \"%s\" is copied without its default value: %s",
				                               column.Name().GetIdentifierName(), name, GetSkipReason(ex)));
				columns.AddColumn(ColumnDefinition(column.Name(), column.Type()));
			}
		}
		info->columns = std::move(columns);

		unique_ptr<BoundCreateTableInfo> bound_info;
		try {
			auto binder = Binder::CreateBinder(context);
			bound_info = binder->BindCreateTableInfo(std::move(info));
		} catch (std::exception &ex) {
			source.WarnSkipped("table", name, GetSkipReason(ex));
			return;
		}
		target.CreateTable(context, *bound_info);
		created_tables.insert(name);

		if (table.generated_columns) {
			source.Warn(StringUtil::Format("table \"%s\" is copied without its generated columns", name));
		}
		if (HasCheckConstraint(name)) {
			source.Warn(StringUtil::Format("table \"%s\" is copied without its CHECK constraints", name));
		}
		if (QueryHasRows(
		        StringUtil::Format("SELECT 1 FROM pragma_index_list('%s') WHERE origin='u'", sanitized_name))) {
			source.Warn(StringUtil::Format("table \"%s\" is copied without its UNIQUE constraints", name));
		}
		if (QueryHasRows(StringUtil::Format("SELECT 1 FROM pragma_foreign_key_list('%s')", sanitized_name))) {
			source.Warn(StringUtil::Format("table \"%s\" is copied without its FOREIGN KEY constraints", name));
		}
	}

	bool TryCreateView(const string &name, const string &sql, string &error) {
		unique_ptr<CreateViewInfo> info;
		try {
			auto parser = Parser::GetBuiltinParser();
			parser.ParseQuery(sql);
			if (parser.statements.size() != 1 || parser.statements[0]->type != StatementType::CREATE_STATEMENT ||
			    parser.statements[0]->Cast<CreateStatement>().info->type != CatalogType::VIEW_ENTRY) {
				throw ParserException("not a CREATE VIEW statement");
			}
			info = unique_ptr_cast<CreateInfo, CreateViewInfo>(
			    std::move(parser.statements[0]->Cast<CreateStatement>().info));
			info->SetQualifiedName(GetTargetName(name));
			info->on_conflict = OnCreateConflict::ERROR_ON_CONFLICT;
			VerifyNoForeignReferences(context, target, *info->query);
			auto binder = Binder::CreateBinder(context);
			binder->BindCreateViewInfo(target, *info);
		} catch (std::exception &ex) {
			error = GetSkipReason(ex);
			return false;
		}
		target.CreateView(context, *info);
		return true;
	}

	void CopyViews() {
		// a view can use a view that comes later: try again for as long as views are created
		auto pending = source.sqlite_views;
		vector<string> errors;
		bool created = true;
		while (created) {
			created = false;
			errors.clear();
			vector<pair<string, string>> failed;
			for (auto &view : pending) {
				string error;
				if (TryCreateView(view.first, view.second, error)) {
					created = true;
					continue;
				}
				failed.push_back(view);
				errors.push_back(std::move(error));
			}
			pending = std::move(failed);
		}
		for (idx_t i = 0; i < pending.size(); i++) {
			source.WarnSkipped("view", pending[i].first, errors[i]);
		}
	}

	void CopyIndex(IndexCatalogEntry &index) {
		auto &name = index.name.GetIdentifierName();
		auto info = unique_ptr_cast<CreateInfo, CreateIndexInfo>(index.GetInfo());
		auto table_name = index.GetTableName();
		if (created_tables.count(table_name.GetIdentifierName()) == 0) {
			source.WarnSkipped("index", name, "its table is not copied");
			return;
		}
		info->table = table_name;
		info->SetQualifiedName(GetTargetName(name));
		info->on_conflict = OnCreateConflict::ERROR_ON_CONFLICT;
		try {
			vector<unique_ptr<ParsedExpression>> expressions;
			for (auto &expr : info->parsed_expressions) {
				expressions.push_back(expr->Copy());
			}
			auto table_ref = make_uniq<BaseTableRef>();
			table_ref->SetQualifiedName(GetTargetName(table_name.GetIdentifierName()));
			VerifyNoForeignReferences(context, target, std::move(expressions), std::move(table_ref));
			// creating an index that cannot be bound would leave it in the catalog: plan a CREATE INDEX first
			CreateStatement statement;
			statement.info = info->Copy();
			auto &statement_info = statement.info->Cast<CreateIndexInfo>();
			statement_info.expressions.clear();
			for (auto &expr : info->parsed_expressions) {
				statement_info.expressions.push_back(expr->Copy());
			}
			auto binder = Binder::CreateBinder(context);
			binder->Bind(static_cast<SQLStatement &>(statement));
		} catch (std::exception &ex) {
			source.WarnSkipped("index", name, GetSkipReason(ex));
			return;
		}
		if (QueryHasRows(StringUtil::Format("SELECT 1 FROM pragma_index_xinfo('%s') WHERE key AND coll<>'BINARY'",
		                                    SQLiteUtils::SanitizeString(name)))) {
			source.Warn(StringUtil::Format("index \"%s\" is copied without its collation", name));
		}

		// as PhysicalCopyDatabase
		auto index_entry = target.CreateIndex(context, *info);
		auto &table = Catalog::GetEntry<TableCatalogEntry>(context, GetTargetName(table_name.GetIdentifierName()));
		auto &data_table = table.GetStorage();
		IndexStorageInfo storage_info(info->GetIndexName());
		storage_info.options.emplace("v1_0_0_storage", false);
		auto unbound_index = make_uniq<UnboundIndex>(info->Copy(), std::move(storage_info),
		                                             data_table.GetTableIOManager(), target.GetAttached());
		data_table.AddIndex(std::move(unbound_index), index_entry->oid);
		data_table.GetDataTableInfo()->BindIndexes(context);
	}

private:
	ClientContext &context;
	CopyDatabaseSource &source;
	SQLiteDB &db;
	Catalog &target;
	case_insensitive_set_t created_tables;
};

//===--------------------------------------------------------------------===//
// COPY FROM DATABASE ... (SCHEMA)
//===--------------------------------------------------------------------===//
class SQLiteCopySchema : public PhysicalOperator {
public:
	SQLiteCopySchema(PhysicalPlan &physical_plan, vector<LogicalType> types, Identifier source_name,
	                 Identifier target_name)
	    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, std::move(types), 1),
	      source_name(std::move(source_name)), target_name(std::move(target_name)) {
	}

	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override {
		auto &source_catalog = Catalog::GetCatalog(context.client, source_name);
		auto &target_catalog = Catalog::GetCatalog(context.client, target_name);
		CopyDatabaseSource source(context.client, source_catalog, target_catalog, true);
		if (source.to_sqlite) {
			CopySchemaToSQLite(context.client, source, target_catalog).Copy();
		} else {
			CopySchemaFromSQLite(context.client, source, target_catalog).Copy();
		}
		return SourceResultType::FINISHED;
	}

	bool IsSource() const override {
		return true;
	}

	string GetName() const override {
		return "SQLITE_COPY_SCHEMA";
	}

private:
	Identifier source_name;
	Identifier target_name;
};

class LogicalSQLiteCopySchema : public LogicalExtensionOperator {
public:
	LogicalSQLiteCopySchema(Identifier source_name, Identifier target_name)
	    : source_name(std::move(source_name)), target_name(std::move(target_name)) {
	}

	PhysicalOperator &CreatePlan(ClientContext &context, PhysicalPlanGenerator &planner) override {
		return planner.Make<SQLiteCopySchema>(types, source_name, target_name);
	}

	void Serialize(Serializer &serializer) const override {
		throw NotImplementedException("Cannot serialize COPY FROM DATABASE with a SQLite database");
	}

	void ResolveTypes() override {
		types = {LogicalType::BOOLEAN};
	}

private:
	Identifier source_name;
	Identifier target_name;
};

//===--------------------------------------------------------------------===//
// COPY FROM DATABASE ... (DATA)
//===--------------------------------------------------------------------===//
static bool HaveSameColumns(const TableCatalogEntry &left, const TableCatalogEntry &right) {
	return left.GetColumns().GetColumnNames() == right.GetColumns().GetColumnNames();
}

static unique_ptr<LogicalOperator> BindCopyData(ClientContext &context, Binder &binder, Catalog &source_catalog,
                                                Catalog &target_catalog) {
	CopyDatabaseSource source(context, source_catalog, target_catalog, false);
	vector<unique_ptr<LogicalOperator>> insert_nodes;
	for (auto &table_ref : source.tables) {
		auto &table = table_ref.get();
		QualifiedName target_name(target_catalog.GetName(), Identifier::DefaultSchema(), table.name);
		auto target_table = Catalog::GetEntry<TableCatalogEntry>(context, target_name, OnEntryNotFound::RETURN_NULL);
		if (!target_table) {
			// copying the schema has skipped the table
			DUCKDB_LOG_WARNING(context, StringUtil::Format("COPY FROM DATABASE: skipped the rows of table \"%s\": the "
			                                               "table does not exist in the target database",
			                                               table.name.GetIdentifierName()));
			continue;
		}
		InsertStatement insert;
		auto &insert_node = *insert.node;
		insert_node.qualified_name = target_name;
		auto select_node = make_uniq<SelectNode>();
		// generated columns of DuckDB are copied as regular columns
		for (auto &column : table.GetColumns().Logical()) {
			insert_node.columns.push_back(column.Name());
			select_node->select_list.push_back(make_uniq<ColumnRefExpression>(column.Name(), table.name));
		}
		auto from_table = make_uniq<BaseTableRef>();
		from_table->SetQualifiedName(
		    table.ParentSchema().GetQualifiedName(table.name).WithCatalog(source_catalog.GetName()));
		select_node->from_table = std::move(from_table);
		auto select = make_uniq<SelectStatement>();
		select->node = std::move(select_node);
		if (source.from_sqlite && source.to_sqlite && HaveSameColumns(table, *target_table)) {
			// binding an INSERT statement binds the default values of the target, which DuckDB cannot always do
			auto logical_insert = make_uniq<LogicalInsert>(*target_table, binder.GenerateTableIndex());
			auto select_binder = Binder::CreateBinder(context, &binder);
			logical_insert->AddChild(select_binder->Bind(static_cast<SQLStatement &>(*select)).plan);
			insert_nodes.push_back(std::move(logical_insert));
			continue;
		}
		insert_node.select_statement = std::move(select);
		insert_nodes.push_back(binder.Bind(static_cast<SQLStatement &>(insert)).plan);
	}
	if (!insert_nodes.empty()) {
		return binder.UnionOperators(std::move(insert_nodes));
	}
	vector<unique_ptr<Expression>> row;
	row.push_back(make_uniq<BoundConstantExpression>(Value::BIGINT(0)));
	vector<vector<unique_ptr<Expression>>> rows;
	rows.push_back(std::move(row));
	unique_ptr<LogicalOperator> result = make_uniq<LogicalExpressionGet>(
	    binder.GenerateTableIndex(), vector<LogicalType> {LogicalType::BIGINT}, std::move(rows));
	result->children.push_back(make_uniq<LogicalDummyScan>(binder.GenerateTableIndex()));
	return result;
}

//===--------------------------------------------------------------------===//
// Extension
//===--------------------------------------------------------------------===//
//! Whether the statement copies into a SQLite database, or from a SQLite database into a DuckDB database
static bool HandlesStatement(ClientContext &context, SQLStatement &statement) {
	if (statement.type != StatementType::COPY_DATABASE_STATEMENT) {
		return false;
	}
	auto &copy = statement.Cast<CopyDatabaseStatement>();
	auto source = Catalog::GetCatalogEntry(context, copy.from_database);
	auto target = Catalog::GetCatalogEntry(context, copy.to_database);
	if (!source || !target || source.get() == target.get() || target->IsSystemCatalog()) {
		// DuckDB reports the error
		return false;
	}
	return IsSQLiteCatalog(*target) || (IsSQLiteCatalog(*source) && target->IsDuckCatalog());
}

static BoundStatement BindSQLiteCopyDatabase(ClientContext &context, Binder &binder, OperatorExtensionInfo *info,
                                             SQLStatement &statement) {
	BoundStatement result;
	if (!HandlesStatement(context, statement)) {
		return result;
	}
	auto &copy = statement.Cast<CopyDatabaseStatement>();
	auto &source = Catalog::GetCatalog(context, copy.from_database);
	auto &target = Catalog::GetCatalog(context, copy.to_database);
	if (copy.copy_type == CopyDatabaseType::COPY_SCHEMA) {
		result.types = {LogicalType::BOOLEAN};
		result.names = {"Success"};
		result.plan = make_uniq<LogicalSQLiteCopySchema>(source.GetName(), target.GetName());
	} else {
		result.types = {LogicalType::BIGINT};
		result.names = {"Count"};
		result.plan = BindCopyData(context, binder, source, target);
	}
	auto &properties = binder.GetStatementProperties();
	properties.return_type = StatementReturnType::NOTHING;
	properties.RegisterDBRead(source, context);
	DatabaseModificationType modification;
	modification |= DatabaseModificationType::INSERT_DATA;
	modification |= DatabaseModificationType::CREATE_CATALOG_ENTRY;
	properties.RegisterDBModify(target, context, modification);
	return result;
}

//! DuckDB only asks operator extensions to bind the statements that it fails to bind itself. It could bind some of
//! these, depending on the objects in the databases: always fail, so that all of them are handled the same way.
static void PreBindSQLiteCopyDatabase(PlannerExtensionInput &input, SQLStatement &statement) {
	if (HandlesStatement(input.context, statement)) {
		throw BinderException("COPY FROM DATABASE with a SQLite database is bound by the sqlite_scanner extension");
	}
}

class SQLiteCopyDatabaseExtension : public OperatorExtension {
public:
	SQLiteCopyDatabaseExtension() {
		Bind = BindSQLiteCopyDatabase;
	}

	std::string GetName() override {
		return "sqlite_copy_database";
	}

	unique_ptr<LogicalExtensionOperator> Deserialize(Deserializer &deserializer) override {
		throw NotImplementedException("Cannot deserialize COPY FROM DATABASE with a SQLite database");
	}
};

void SQLiteCopyDatabase::Register(DBConfig &config) {
	PlannerExtension planner_extension;
	planner_extension.pre_bind_function = PreBindSQLiteCopyDatabase;
	PlannerExtension::Register(config, std::move(planner_extension));
	OperatorExtension::Register(config, make_shared_ptr<SQLiteCopyDatabaseExtension>());
}

} // namespace duckdb
