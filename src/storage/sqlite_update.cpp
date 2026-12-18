#include "storage/sqlite_update.hpp"
#include "storage/sqlite_table_entry.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "storage/sqlite_catalog.hpp"
#include "storage/sqlite_transaction.hpp"
#include "sqlite_db.hpp"
#include "sqlite_stmt.hpp"

namespace duckdb {

SQLiteUpdate::SQLiteUpdate(PhysicalPlan &physical_plan, LogicalOperator &op, TableCatalogEntry &table,
                           vector<PhysicalIndex> columns_p)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::EXTENSION, op.types, 1), table(table),
      columns(std::move(columns_p)) {
}

//===--------------------------------------------------------------------===//
// States
//===--------------------------------------------------------------------===//
class SQLiteUpdateGlobalState : public GlobalSinkState {
public:
	SQLiteUpdateGlobalState(SQLiteTableEntry &table, SQLiteTransaction &transaction)
	    : table(table), transaction(transaction), table_name(table.name.GetIdentifierName()), update_count(0) {
	}

	SQLiteTableEntry &table;
	SQLiteTransaction &transaction;
	string table_name;
	SQLiteStatement statement;
	idx_t update_count;
};

string GetUpdateSQL(SQLiteTableEntry &table, const vector<PhysicalIndex> &index, const string &rowid_name) {
	string result;
	result = "UPDATE " + SQLiteUtils::WriteOptionallyQuoted(table.name.GetIdentifierName());
	result += " SET ";
	for (idx_t i = 0; i < index.size(); i++) {
		if (i > 0) {
			result += ", ";
		}
		auto &col = table.GetColumn(LogicalIndex(index[i].index));
		result += SQLiteUtils::WriteOptionallyQuoted(col.GetName().GetIdentifierName());
		result += " = ?";
	}
	result += " WHERE " + rowid_name + " = ?";
	return result;
}

unique_ptr<GlobalSinkState> SQLiteUpdate::GetGlobalSinkState(ClientContext &context) const {
	auto &sqlite_table = table.Cast<SQLiteTableEntry>();

	auto &transaction = SQLiteTransaction::Get(context, sqlite_table.catalog);
	auto result = make_uniq<SQLiteUpdateGlobalState>(sqlite_table, transaction);
	auto &db = transaction.GetDB(context);
	auto rowid_name = sqlite_table.GetWriteRowIdName(db);
	result->statement = db.Prepare(GetUpdateSQL(sqlite_table, columns, rowid_name));
	return std::move(result);
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//
SinkResultType SQLiteUpdate::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	auto &gstate = input.global_state.Cast<SQLiteUpdateGlobalState>();

	chunk.Flatten();
	auto &row_identifiers = chunk.data[chunk.ColumnCount() - 1];
	auto row_data = FlatVector::GetData<row_t>(row_identifiers);
	auto &stmt = gstate.statement;
	auto update_columns = chunk.ColumnCount() - 1;
	for (idx_t r = 0; r < chunk.size(); r++) {
		// bind the SET values
		for (idx_t c = 0; c < update_columns; c++) {
			auto &col = chunk.data[c];
			stmt.BindValue(col, c, r);
		}
		// bind the row identifier
		stmt.Bind<int64_t>(update_columns, row_data[r]);
		stmt.Step();
		stmt.Reset();
	}
	gstate.update_count += chunk.size();
	return SinkResultType::NEED_MORE_INPUT;
}

//===--------------------------------------------------------------------===//
// GetData
//===--------------------------------------------------------------------===//
SourceResultType SQLiteUpdate::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                               OperatorSourceInput &input) const {
	auto &insert_gstate = sink_state->Cast<SQLiteUpdateGlobalState>();
	insert_gstate.transaction.ClearRowIdInfo(insert_gstate.table_name);
	chunk.SetChildCardinality(1);
	chunk.data[0].SetValue(0, Value::BIGINT(insert_gstate.update_count));
	FlatVector::SetSize(chunk.data[0], count_t(1));

	return SourceResultType::FINISHED;
}

//===--------------------------------------------------------------------===//
// Helpers
//===--------------------------------------------------------------------===//
string SQLiteUpdate::GetName() const {
	return "UPDATE";
}

InsertionOrderPreservingMap<string> SQLiteUpdate::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	result["Table Name"] = table.name.GetIdentifierName();
	return result;
}

//===--------------------------------------------------------------------===//
// Plan
//===--------------------------------------------------------------------===//
PhysicalOperator &AddCastToSQLiteTypes(ClientContext &context, PhysicalPlanGenerator &planner, PhysicalOperator &plan);

PhysicalOperator &SQLiteCatalog::PlanUpdate(ClientContext &context, PhysicalPlanGenerator &planner, LogicalUpdate &op,
                                            PhysicalOperator &plan) {
	if (op.return_chunk) {
		throw BinderException("RETURNING clause not yet supported for updates of a SQLite table");
	}
	for (auto &expr : op.expressions) {
		if (expr->GetExpressionType() == ExpressionType::VALUE_DEFAULT) {
			throw BinderException("SET DEFAULT is not yet supported for updates of a SQLite table");
		}
	}
	// the values are bound as the types SQLite stores (e.g. dates as strings)
	auto &inner_plan = AddCastToSQLiteTypes(context, planner, plan);
	auto &update = planner.Make<SQLiteUpdate>(op, op.table, std::move(op.columns));
	update.children.push_back(inner_plan);
	return update;
}

} // namespace duckdb
