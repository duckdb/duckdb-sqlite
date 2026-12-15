#include "duckdb.hpp"

#include "dbconnector/attached.hpp"

#include "sqlite_db.hpp"
#include "sqlite_filter_pushdown.hpp"
#include "sqlite_stmt.hpp"
#include "sqlite_scanner.hpp"
#include "storage/sqlite_table_entry.hpp"
#include "storage/sqlite_transaction.hpp"
#include <stdint.h>
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/storage/table/column_segment.hpp"
#include "duckdb/storage/table/row_group.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/common/operator/cast_operators.hpp"
#include <cmath>

namespace duckdb {

struct SqliteLocalState : public LocalTableFunctionState {
	SQLiteDB *db = nullptr;
	SQLiteDB owned_db;
	SQLiteStatement stmt;
	string stmt_sql;
	bool done = false;
	vector<column_t> column_ids;
	//! The WHERE condition of the pushed down filters
	string filter_condition;
	//! The pushed down filters that are evaluated in DuckDB
	vector<SQLiteScanFilter> filters;
	//! The amount of rows we scanned as part of this row group
	idx_t scan_count = 1;

	~SqliteLocalState() {
	}
};

struct SqliteGlobalState : public GlobalTableFunctionState {
	explicit SqliteGlobalState(idx_t max_threads) : max_threads(max_threads) {
	}

	mutex lock;
	idx_t position = 0;
	idx_t max_threads;
	idx_t rows_per_group = 0;

	idx_t MaxThreads() const override {
		return max_threads;
	}
};

static unique_ptr<FunctionData> SqliteBind(ClientContext &context, TableFunctionBindInput &input,
                                           vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<SqliteBindData>();
	result->file_name = input.inputs[0].GetValue<string>();
	result->table_name = input.inputs[1].GetValue<string>();

	SQLiteDB db;
	SQLiteStatement stmt;
	SQLiteOpenOptions options;
	options.access_mode = AccessMode::READ_ONLY;
	db = SQLiteDB::Open(result->file_name, options, context);

	ColumnList columns;
	vector<unique_ptr<Constraint>> constraints;

	result->all_varchar = SQLiteUtils::AllVarchar(context);
	SQLiteTableShape shape;
	db.GetTableInfo(result->table_name, db.IsUTF8(), columns, constraints, result->all_varchar,
	                result->utf8_text_affinity, shape);
	result->rowid_name = shape.rowid_name;
	for (auto &column : columns.Logical()) {
		names.emplace_back(column.GetName());
		return_types.push_back(column.GetType());
	}

	if (names.empty()) {
		throw std::runtime_error("no columns for table " + result->table_name);
	}

	if (!db.GetRowIdInfo(result->table_name, result->rowid_name, result->row_id_info)) {
		result->rows_per_group = optional_idx();
	}

	for (auto &nm : names) {
		result->names.push_back(nm.GetIdentifierName());
	}
	result->types = return_types;

	return std::move(result);
}

static string SqliteGetScanSQL(const SqliteBindData &bind_data, const vector<column_t> &column_ids,
                               const string &filter_condition) {
	if (!bind_data.sql.empty()) {
		return bind_data.sql;
	}
	auto col_names = StringUtil::Join(column_ids.data(), column_ids.size(), ", ", [&](const idx_t column_id) {
		if (column_id != (column_t)-1) {
			return '"' + SQLiteUtils::SanitizeIdentifier(bind_data.names[column_id]) + '"';
		}
		if (bind_data.rowid_name.empty()) {
			throw BinderException("Cannot read the row id of SQLite table \"%s\": columns named rowid, _rowid_ and oid "
			                      "hide it",
			                      bind_data.table_name);
		}
		return bind_data.rowid_name;
	});

	auto sql =
	    StringUtil::Format("SELECT %s FROM \"%s\"", col_names, SQLiteUtils::SanitizeIdentifier(bind_data.table_name));
	vector<string> conditions;
	if (bind_data.rows_per_group.IsValid()) {
		conditions.push_back(bind_data.rowid_name + " BETWEEN ? AND ?");
	}
	if (!filter_condition.empty()) {
		conditions.push_back(filter_condition);
	}
	if (!conditions.empty()) {
		sql += " WHERE " + StringUtil::Join(conditions, " AND ");
	}
	return sql;
}

static void SqlitePrepareStatement(SqliteLocalState &local_state, const string &sql) {
	if (!local_state.stmt.IsOpen() || local_state.stmt_sql != sql) {
		local_state.stmt.Close();
		local_state.stmt = local_state.db->Prepare(sql.c_str());
		local_state.stmt_sql = sql;
		return;
	}
	local_state.stmt.Reset();
	local_state.stmt.ClearBindings();
}

static void SqliteInitInternal(ClientContext &context, const SqliteBindData &bind_data, SqliteLocalState &local_state,
                               idx_t rowid_min, idx_t rowid_max) {
	D_ASSERT(rowid_min <= rowid_max);

	local_state.done = false;
	if (!local_state.db) {
		SQLiteOpenOptions options;
		options.access_mode = AccessMode::READ_ONLY;
		local_state.owned_db = SQLiteDB::Open(bind_data.file_name.c_str(), options, context);
		local_state.db = &local_state.owned_db;
	}
	string sql = SqliteGetScanSQL(bind_data, local_state.column_ids, local_state.filter_condition);
	SqlitePrepareStatement(local_state, sql);
	if (bind_data.typed_result && local_state.stmt.GetColumnCount() != bind_data.types.size()) {
		// sqlite_query with column_types does not prepare the query when it is bound
		throw InvalidInputException("The query returns %llu columns, but %llu column_types were specified",
		                            local_state.stmt.GetColumnCount(), bind_data.types.size());
	}

	idx_t param_idx = 0;
	for (; param_idx < bind_data.params.size(); param_idx++) {
		const Value &param = bind_data.params[param_idx];
		local_state.stmt.BindParameter(param, param_idx);
	}

	if (bind_data.rows_per_group.IsValid()) {
		local_state.stmt.Bind<int64_t>(param_idx++, UnsafeNumericCast<int64_t>(rowid_min));
		local_state.stmt.Bind<int64_t>(param_idx++, UnsafeNumericCast<int64_t>(rowid_max));
	}
}

static unique_ptr<NodeStatistics> SqliteCardinality(ClientContext &context, const FunctionData *bind_data_p) {
	D_ASSERT(bind_data_p);
	auto &bind_data = bind_data_p->Cast<SqliteBindData>();
	if (!bind_data.row_id_info.max_rowid.IsValid()) {
		return nullptr;
	}
	auto row_count = bind_data.row_id_info.max_rowid.GetIndex() - bind_data.row_id_info.min_rowid.GetIndex();
	return make_uniq<NodeStatistics>(row_count);
}

static idx_t SqliteMaxThreads(ClientContext &context, const FunctionData *bind_data_p) {
	D_ASSERT(bind_data_p);
	auto &bind_data = bind_data_p->Cast<SqliteBindData>();
	if (bind_data.command_only) {
		return 1;
	}
	if (!bind_data.catalog_name.empty()) {
		return 1;
	}
	if (!bind_data.row_id_info.max_rowid.IsValid()) {
		return 1;
	}
	auto row_count = bind_data.row_id_info.max_rowid.GetIndex() - bind_data.row_id_info.min_rowid.GetIndex();
	return row_count / bind_data.rows_per_group.GetIndex();
}

static bool SqliteClaimNextSlice(const SqliteBindData &bind_data, SqliteLocalState &lstate, SqliteGlobalState &gstate,
                                 idx_t &rowid_min, idx_t &rowid_max) {
	lock_guard<mutex> parallel_lock(gstate.lock);
	if (!bind_data.rows_per_group.IsValid()) {
		// not doing a parallel scan - scan everything at once
		if (gstate.position > 0) {
			return false;
		}
		gstate.position = static_cast<idx_t>(-1);
		lstate.scan_count = 0;
		return true;
	}
	auto max_row_id = bind_data.row_id_info.max_rowid.GetIndex();
	if (gstate.position > max_row_id) {
		return false;
	}
	if (lstate.scan_count == 0 && gstate.rows_per_group < max_row_id) {
		// we scanned no rows in our previous slice - double the rows per group
		gstate.rows_per_group *= 2;
	}
	if (gstate.rows_per_group == 0) {
		throw InternalException("SqliteParallelStateNext - gstate.rows_per_group not set");
	}
	rowid_min = gstate.position;
	rowid_max = MinValue<idx_t>(max_row_id, rowid_min + gstate.rows_per_group - 1);
	gstate.position = rowid_max + 1;
	lstate.scan_count = 0;
	return true;
}

static bool SqliteParallelStateNext(ClientContext &context, const SqliteBindData &bind_data, SqliteLocalState &lstate,
                                    SqliteGlobalState &gstate) {
	idx_t rowid_min = 0;
	idx_t rowid_max = 0;
	if (!SqliteClaimNextSlice(bind_data, lstate, gstate, rowid_min, rowid_max)) {
		return false;
	}
	SqliteInitInternal(context, bind_data, lstate, rowid_min, rowid_max);
	return true;
}

static unique_ptr<LocalTableFunctionState>
SqliteInitLocalState(ExecutionContext &context, TableFunctionInitInput &input, GlobalTableFunctionState *global_state) {
	auto &bind_data = input.bind_data->CastNoConst<SqliteBindData>();
	auto &gstate = global_state->Cast<SqliteGlobalState>();
	auto result = make_uniq<SqliteLocalState>();
	if (bind_data.command_only) {
		return std::move(result);
	}
	result->column_ids = input.column_ids;
	result->filter_condition = SQLiteFilterPushdown::TransformFilters(context.client, bind_data, input.column_ids,
	                                                                  input.filters, result->filters);
	if (!bind_data.catalog_name.empty()) {
		auto attached_catalog = SQLiteCatalog::Lookup(context.client, bind_data.catalog_name);
		SQLiteCatalog &catalog = attached_catalog.Get<SQLiteCatalog>();
		result->db = &SQLiteTransaction::Get(context.client, catalog).GetDB(context.client);
	}
	if (!SqliteParallelStateNext(context.client, bind_data, *result, gstate)) {
		result->done = true;
	}
	return std::move(result);
}

static unique_ptr<GlobalTableFunctionState> SqliteInitGlobalState(ClientContext &context,
                                                                  TableFunctionInitInput &input) {
	auto &bind_data = input.bind_data->Cast<SqliteBindData>();
	if (bind_data.modifies_database) {
		D_ASSERT(!bind_data.catalog_name.empty());
		auto attached_catalog = SQLiteCatalog::Lookup(context, bind_data.catalog_name);
		auto &transaction = SQLiteTransaction::Get(context, attached_catalog.Get<SQLiteCatalog>());
		if (!bind_data.preliminary_queries.empty()) {
			for (auto &query : bind_data.preliminary_queries) {
				transaction.GetDB(context).Execute(query);
			}
			if (bind_data.clear_catalog_cache) {
				transaction.ClearCatalogCache();
			}
		}
		// the statements of the transaction that are bound after this one read the row id ranges again
		transaction.ClearRowIdInfo();
	}
	auto result = make_uniq<SqliteGlobalState>(SqliteMaxThreads(context, input.bind_data.get()));
	result->position = 0;
	if (bind_data.rows_per_group.IsValid()) {
		auto min_row_id = bind_data.row_id_info.min_rowid.GetIndex();
		if (min_row_id > 0) {
			result->position = min_row_id - 1;
		}
		result->rows_per_group = bind_data.rows_per_group.GetIndex();
	}
	return std::move(result);
}

static timestamp_t ConvertTimestampInteger(sqlite3_stmt *stmt, int col) {
	return Timestamp::FromEpochSeconds(sqlite3_column_int64(stmt, col));
}

static timestamp_t ConvertTimestampFloat(sqlite3_stmt *stmt, int col) {
	int64_t timestamp_micros = Cast::Operation<double, int64_t>(sqlite3_column_double(stmt, col) * 1000000.0);
	return Timestamp::FromEpochMicroSeconds(timestamp_micros);
}

//! Read a value of a typed sqlite_query result - values of other storage classes are converted to the column type
static void SqliteReadTypedValue(sqlite3_stmt *stmt, int col, int sqlite_column_type, Vector &out_vec, idx_t out_idx) {
	auto &type = out_vec.GetType();
	switch (type.id()) {
	case LogicalTypeId::BIGINT:
		if (sqlite_column_type == SQLITE_INTEGER) {
			FlatVector::GetDataMutable<int64_t>(out_vec)[out_idx] = sqlite3_column_int64(stmt, col);
			return;
		}
		break;
	case LogicalTypeId::DOUBLE:
		if (sqlite_column_type == SQLITE_INTEGER || sqlite_column_type == SQLITE_FLOAT) {
			FlatVector::GetDataMutable<double>(out_vec)[out_idx] = sqlite3_column_double(stmt, col);
			return;
		}
		break;
	case LogicalTypeId::BOOLEAN:
		if (sqlite_column_type == SQLITE_INTEGER) {
			FlatVector::GetDataMutable<bool>(out_vec)[out_idx] = sqlite3_column_int64(stmt, col) != 0;
			return;
		}
		break;
	case LogicalTypeId::VARCHAR:
		if (sqlite_column_type == SQLITE_TEXT) {
			FlatVector::GetDataMutable<string_t>(out_vec)[out_idx] = StringVector::AddString(
			    out_vec, const_char_ptr_cast(sqlite3_column_text(stmt, col)), sqlite3_column_bytes(stmt, col));
			return;
		}
		break;
	case LogicalTypeId::BLOB:
		if (sqlite_column_type == SQLITE_BLOB) {
			FlatVector::GetDataMutable<string_t>(out_vec)[out_idx] = StringVector::AddStringOrBlob(
			    out_vec, const_char_ptr_cast(sqlite3_column_blob(stmt, col)), sqlite3_column_bytes(stmt, col));
			return;
		}
		break;
	default:
		break;
	}
	auto value = SQLiteUtils::ToDuckDBValue(SQLiteUtils::ReadColumn(stmt, col), type);
	out_vec.SetValue(out_idx, value);
}

static void SqliteApplyFilters(SqliteLocalState &state, DataChunk &output) {
	auto count = output.size();
	if (state.filters.empty() || count == 0) {
		return;
	}
	SelectionVector sel;
	idx_t approved_count = count;
	for (auto &filter : state.filters) {
		ColumnSegment::FilterSelection(sel, output.data[filter.column_index], *filter.state, count, approved_count);
		if (approved_count == 0) {
			break;
		}
	}
	if (approved_count == 0) {
		output.Reset();
	} else if (approved_count != count) {
		output.Slice(sel, approved_count);
	}
}

static void SqliteScan(ClientContext &context, TableFunctionInput &data, DataChunk &output) {
	auto &state = data.local_state->Cast<SqliteLocalState>();
	auto &gstate = data.global_state->Cast<SqliteGlobalState>();
	auto &bind_data = data.bind_data->CastNoConst<SqliteBindData>();

	if (bind_data.command_only) {
		if (state.done) {
			output.SetChildCardinality(0);
			return;
		}
		D_ASSERT(!bind_data.catalog_name.empty());
		auto attached_catalog = SQLiteCatalog::Lookup(context, bind_data.catalog_name);
		SQLiteCatalog &catalog = attached_catalog.Get<SQLiteCatalog>();
		auto &transaction = SQLiteTransaction::Get(context, catalog);
		auto &con = transaction.GetDB(context);
		int64_t affected_rows;
		if (bind_data.params.empty()) {
			affected_rows = con.Execute(bind_data.sql);
		} else {
			// the parameters are bound to a prepared statement
			auto stmt = con.Prepare(bind_data.sql);
			for (idx_t param_idx = 0; param_idx < bind_data.params.size(); param_idx++) {
				stmt.BindParameter(bind_data.params[param_idx], param_idx);
			}
			while (stmt.Step()) {
			}
			affected_rows = static_cast<int64_t>(sqlite3_changes64(con.db));
		}
		if (bind_data.clear_catalog_cache) {
			transaction.ClearCatalogCache();
		}
		int64_t *vec_data = FlatVector::GetDataMutable<int64_t>(output.data[0]);
		vec_data[0] = affected_rows;
		state.done = true;
		output.SetChildCardinality(1);
		return;
	}

	while (output.size() == 0) {
		if (state.done) {
			if (!SqliteParallelStateNext(context, bind_data, state, gstate)) {
				return;
			}
		}

		auto SetVectorSizes = [&](idx_t count) {
			for (idx_t col_idx = 0; col_idx < output.ColumnCount(); col_idx++) {
				FlatVector::SetSize(output.data[col_idx], count_t(count));
			}
		};
		idx_t out_idx = 0;
		while (true) {
			if (out_idx == STANDARD_VECTOR_SIZE) {
				output.SetChildCardinality(out_idx);
				SetVectorSizes(out_idx);
				break;
			}
			auto &stmt = state.stmt;
			auto has_more = stmt.Step();
			if (!has_more) {
				state.done = true;
				output.SetChildCardinality(out_idx);
				SetVectorSizes(out_idx);
				break;
			}
			state.scan_count++;
			for (idx_t col_idx = 0; col_idx < output.ColumnCount(); col_idx++) {
				auto &out_vec = output.data[col_idx];
				auto sqlite_column_type = stmt.GetType(col_idx);
				if (sqlite_column_type == SQLITE_NULL) {
					auto &mask = FlatVector::ValidityMutable(out_vec);
					mask.Set(out_idx, false);
					continue;
				}

				// sqlite3_column_value() returns an unprotected sqlite3_value, which must not be read with
				// sqlite3_value_*() from a parallel scan; sqlite3_column_*() hold the connection mutex.
				auto raw = stmt.stmt;
				auto col = int(col_idx);
				if (bind_data.typed_result) {
					SqliteReadTypedValue(raw, col, sqlite_column_type, out_vec, out_idx);
					continue;
				}
				switch (out_vec.GetType().id()) {
				case LogicalTypeId::BIGINT:
					stmt.CheckTypeMatches(bind_data, sqlite_column_type, SQLITE_INTEGER, col_idx);
					FlatVector::GetDataMutable<int64_t>(out_vec)[out_idx] = sqlite3_column_int64(raw, col);
					break;
				case LogicalTypeId::DOUBLE:
					stmt.CheckTypeIsFloatOrInteger(sqlite_column_type, col_idx);
					FlatVector::GetDataMutable<double>(out_vec)[out_idx] = sqlite3_column_double(raw, col);
					break;
				case LogicalTypeId::VARCHAR:
					stmt.CheckTypeMatches(bind_data, sqlite_column_type, SQLITE_TEXT, col_idx);
					FlatVector::GetDataMutable<string_t>(out_vec)[out_idx] = StringVector::AddString(
					    out_vec, (const char *)sqlite3_column_text(raw, col), sqlite3_column_bytes(raw, col));
					break;
				case LogicalTypeId::DATE:
					if (sqlite_column_type == SQLITE_INTEGER) {
						// unix timestamp
						FlatVector::GetDataMutable<date_t>(out_vec)[out_idx] =
						    Timestamp::GetDate(ConvertTimestampInteger(raw, col));
					} else if (sqlite_column_type == SQLITE_FLOAT) {
						FlatVector::GetDataMutable<date_t>(out_vec)[out_idx] =
						    Timestamp::GetDate(ConvertTimestampFloat(raw, col));
					} else if (sqlite_column_type == SQLITE_TEXT) {
						FlatVector::GetDataMutable<date_t>(out_vec)[out_idx] = Date::FromCString(
						    (const char *)sqlite3_column_text(raw, col), sqlite3_column_bytes(raw, col));
					} else {
						throw NotImplementedException("Unimplemented SQLite type for column of type DATE\n* SET "
						                              "sqlite_all_varchar=true to "
						                              "load all columns as VARCHAR and skip type conversions");
					}
					break;
				case LogicalTypeId::TIMESTAMP:
					// SQLite does not have a timestamp type - but it has "conventions"
					// See https://www.sqlite.org/lang_datefunc.html
					// The conventions are:
					// A text string that is an ISO 8601 date/time value
					// The number of days including fractional days since -4713-11-24
					// 12:00:00 The number of seconds including fractional seconds since
					// 1970-01-01 00:00:00 for now we only support ISO-8601 and unix
					// timestamps
					if (sqlite_column_type == SQLITE_INTEGER) {
						// unix timestamp
						FlatVector::GetDataMutable<timestamp_t>(out_vec)[out_idx] = ConvertTimestampInteger(raw, col);
					} else if (sqlite_column_type == SQLITE_FLOAT) {
						FlatVector::GetDataMutable<timestamp_t>(out_vec)[out_idx] = ConvertTimestampFloat(raw, col);
					} else if (sqlite_column_type == SQLITE_TEXT) {
						// ISO-8601
						FlatVector::GetDataMutable<timestamp_t>(out_vec)[out_idx] = Timestamp::FromCString(
						    (const char *)sqlite3_column_text(raw, col), sqlite3_column_bytes(raw, col));
					} else {
						throw NotImplementedException("Unimplemented SQLite type for column of type TIMESTAMP\n* SET "
						                              "sqlite_all_varchar=true to "
						                              "load all columns as VARCHAR and skip type conversions");
					}
					break;
				case LogicalTypeId::TIME:
					// SQLite's time() returns HH:MM:SS - numbers are read as seconds since midnight
					FlatVector::GetDataMutable<dtime_t>(out_vec)[out_idx] =
					    SQLiteUtils::ToTime(SQLiteUtils::ReadColumn(raw, col));
					break;
				case LogicalTypeId::BLOB:
					FlatVector::GetDataMutable<string_t>(out_vec)[out_idx] = StringVector::AddStringOrBlob(
					    out_vec, (const char *)sqlite3_column_blob(raw, col), sqlite3_column_bytes(raw, col));
					break;
				default:
					throw std::runtime_error(out_vec.GetType().ToString());
				}
			}
			out_idx++;
		}
		SqliteApplyFilters(state, output);
	}
}

static InsertionOrderPreservingMap<string> SqliteToString(TableFunctionToStringInput &input) {
	D_ASSERT(input.bind_data);
	InsertionOrderPreservingMap<string> result;
	auto &bind_data = input.bind_data->Cast<SqliteBindData>();
	result["Table"] = bind_data.table_name;
	result["File"] = bind_data.file_name;
	return result;
}

optional_ptr<TableCatalogEntry> SqliteGetTableEntry(optional_ptr<const FunctionData> bind_data_p) {
	auto &bdata = bind_data_p->Cast<SqliteBindData>();
	shared_ptr<ClientContext> ctx = bdata.context_ptr.lock();
	if (!ctx) { // cannot fail in known scenarios
		return nullptr;
	}
	auto attached_table = SQLiteTableEntry::Lookup(*ctx, bdata.qualified_table_name);
	return attached_table.Get<SQLiteTableEntry>();
}

/*
static unique_ptr<BaseStatistics>
SqliteStatistics(ClientContext &context, const FunctionData *bind_data_p,
                 column_t column_index) {
  auto &bind_data = (SqliteBindData &)*bind_data_p;
  auto stats = BaseStatistics::CreateEmpty(bind_data.types[column_index]);
  stats->validity_stats =
      make_uniq<ValidityStatistics>(!bind_data.not_nulls[column_index]);
  return stats;
}
*/

static void SqliteScanSerialize(Serializer &serializer, const optional_ptr<const FunctionData> bind_data_p,
                                const BoundTableFunction &function) {
	throw NotImplementedException("SqliteScanSerialize");
}

static unique_ptr<FunctionData> SqliteScanDeserialize(Deserializer &deserializer, BoundTableFunction &function) {
	throw NotImplementedException("SqliteScanDeserialize");
}

SqliteScanFunction::SqliteScanFunction()
    : TableFunction("sqlite_scan",
                    FunctionSignature()
                        .AddPositionalOnly("path", LogicalType::VARCHAR)
                        .AddPositionalOnly("table_name", LogicalType::VARCHAR),
                    SqliteScan, SqliteBind, SqliteInitGlobalState, SqliteInitLocalState) {
	cardinality = SqliteCardinality;
	to_string = SqliteToString;
	serialize = SqliteScanSerialize;
	deserialize = SqliteScanDeserialize;
	get_table_entry = SqliteGetTableEntry;
	projection_pushdown = true;
}

struct AttachFunctionData : public TableFunctionData {
	AttachFunctionData() {
	}

	bool finished = false;
	bool overwrite = false;
	string file_name = "";
};

static unique_ptr<FunctionData> AttachBind(ClientContext &context, TableFunctionBindInput &input,
                                           vector<LogicalType> &return_types, vector<Identifier> &names) {
	auto result = make_uniq<AttachFunctionData>();
	result->file_name = input.inputs[0].GetValue<string>();

	for (auto &kv : input.named_parameters) {
		if (kv.first == "overwrite") {
			result->overwrite = BooleanValue::Get(kv.second);
		}
	}

	return_types.emplace_back(LogicalType::BOOLEAN);
	names.emplace_back("Success");
	return std::move(result);
}

static void CreateTableView(Connection &con, const string &file_name, const string &table_name, bool overwrite) {
	// construct the `sqlite_scan(<file>, <table>)` function expression
	vector<unique_ptr<ParsedExpression>> arguments;
	arguments.push_back(ConstantExpression::FromValue(Value(file_name)));
	arguments.push_back(ConstantExpression::FromValue(Value(table_name)));
	auto scan = make_uniq<TableFunctionRef>();
	scan->function = make_uniq<FunctionExpression>("sqlite_scan", std::move(arguments));
	// construct the `SELECT * FROM sqlite_scan(<file>, <table>)` statement
	auto node = make_uniq<SelectNode>();
	node->select_list.push_back(make_uniq<StarExpression>());
	node->from_table = std::move(scan);
	auto select = make_uniq<SelectStatement>();
	select->node = std::move(node);

	// construct the `CREATE [OR REPLACE] VIEW AS` statement using the select statement
	auto info = make_uniq<CreateViewInfo>();
	info->query = std::move(select);
	info->temporary = false;
	info->SetQualifiedName(QualifiedName(Identifier(), Identifier::InvalidSchema(), Identifier(table_name)));
	info->on_conflict = overwrite ? OnCreateConflict::REPLACE_ON_CONFLICT : OnCreateConflict::ERROR_ON_CONFLICT;
	auto statement = make_uniq<CreateStatement>();
	statement->info = std::move(info);
	// Execute the CREATE VIEW
	con.Query(std::move(statement))->ThrowIfError("Failed to create view '" + table_name + "': ");
}

static void AttachFunction(ClientContext &context, TableFunctionInput &data_p, DataChunk &output) {
	auto &data = data_p.bind_data->CastNoConst<AttachFunctionData>();
	if (data.finished) {
		return;
	}

	SQLiteOpenOptions options;
	options.access_mode = AccessMode::READ_ONLY;
	SQLiteDB db = SQLiteDB::Open(data.file_name, options, context);
	auto dconn = Connection(context.db->GetDatabase(context));
	{
		auto tables = db.GetTables();
		for (auto &table_name : tables) {
			CreateTableView(dconn, data.file_name, table_name, data.overwrite);
		}
	}
	{
		SQLiteStatement stmt = db.Prepare("SELECT sql FROM sqlite_master WHERE type='view'");
		while (stmt.Step()) {
			auto view_sql = stmt.GetValue<string>(0);
			dconn.Query(view_sql);
		}
	}
	data.finished = true;
}

static FunctionSignature SqliteAttachSignature() {
	FunctionSignature signature;
	signature.AddParameter("file_name", LogicalType::VARCHAR).WithTypedKwargs("options", [&](TypedKwargs &options) {
		options.Add("overwrite", LogicalType::BOOLEAN);
	});
	return signature;
}

SqliteAttachFunction::SqliteAttachFunction()
    : TableFunction("sqlite_attach", SqliteAttachSignature(), AttachFunction, AttachBind) {
}

} // namespace duckdb
