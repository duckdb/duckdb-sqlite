#include "sqlite_utils.hpp"

#include "duckdb/common/operator/cast_operators.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parser/keyword_helper.hpp"

namespace duckdb {

void SQLiteUtils::Check(int rc, sqlite3 *db) {
	if (rc != SQLITE_OK) {
		throw std::runtime_error(string(sqlite3_errmsg(db)));
	}
}

string SQLiteUtils::TypeToString(int sqlite_type) {
	switch (sqlite_type) {
	case SQLITE_ANY:
		return "any";
	case SQLITE_INTEGER:
		return "integer";
	case SQLITE_TEXT:
		return "text";
	case SQLITE_BLOB:
		return "blob";
	case SQLITE_FLOAT:
		return "float";
	default:
		return "unknown";
	}
}

string SQLiteUtils::SanitizeString(const string &table_name) {
	return StringUtil::Replace(table_name, "'", "''");
}

string SQLiteUtils::SanitizeIdentifier(const string &table_name) {
	return StringUtil::Replace(table_name, "\"", "\"\"");
}

LogicalType SQLiteUtils::ToSQLiteType(const LogicalType &input) {
	switch (input.id()) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::UTINYINT:
	case LogicalTypeId::USMALLINT:
	case LogicalTypeId::UINTEGER:
		return LogicalType::BIGINT;
	case LogicalTypeId::FLOAT:
	case LogicalTypeId::DOUBLE:
		return LogicalType::DOUBLE;
	case LogicalTypeId::BLOB:
		return LogicalType::BLOB;
	default:
		return LogicalType::VARCHAR;
	}
}

const char *SQLiteUtils::ToSQLiteOperator(const string &duckdb_operator) {
	if (duckdb_operator == "~~" || duckdb_operator == "~~*") {
		return "LIKE";
	}
	if (duckdb_operator == "!~~" || duckdb_operator == "!~~*") {
		return "NOT LIKE";
	}
	if (duckdb_operator == "~~~") {
		return "GLOB";
	}
	if (duckdb_operator == "!~~~") {
		return "NOT GLOB";
	}
	return nullptr;
}

//! Whether the (lower case) declared type is TIME or TIME(p)
static bool IsTimeType(const string &sqlite_type) {
	if (!StringUtil::StartsWith(sqlite_type, "time")) {
		return false;
	}
	auto precision = sqlite_type.substr(4);
	StringUtil::Trim(precision);
	return precision.empty() || (precision.front() == '(' && precision.back() == ')');
}

LogicalType SQLiteUtils::TypeToLogicalType(const string &sqlite_type) {
	// type affinity rules are taken from here:
	// https://www.sqlite.org/datatype3.html

	// If the declared type contains the string "INT" then it is assigned INTEGER
	// affinity.
	if (StringUtil::Contains(sqlite_type, "int")) {
		return LogicalType::BIGINT;
	}

	// boolean
	if (StringUtil::Contains(sqlite_type, "bool")) {
		return LogicalType::BIGINT;
	}

	// If the declared type of the column contains any of the strings "CHAR",
	// "CLOB", or "TEXT" then that column has TEXT affinity. Notice that the type
	// VARCHAR contains the string "CHAR" and is thus assigned TEXT affinity.
	if (StringUtil::Contains(sqlite_type, "char") || StringUtil::Contains(sqlite_type, "clob") ||
	    StringUtil::Contains(sqlite_type, "text")) {
		return LogicalType::VARCHAR;
	}

	// If the declared type for a column contains the string "BLOB" or if no type
	// is specified then the column has affinity BLOB.
	if (StringUtil::Contains(sqlite_type, "blob") || sqlite_type.empty()) {
		return LogicalType::BLOB;
	}

	// If the declared type for a column contains any of the strings "REAL",
	// "FLOA", or "DOUB" then the column has REAL affinity.
	if (StringUtil::Contains(sqlite_type, "real") || StringUtil::Contains(sqlite_type, "floa") ||
	    StringUtil::Contains(sqlite_type, "doub")) {
		return LogicalType::DOUBLE;
	}
	// Otherwise, the affinity is NUMERIC.
	// now numeric sounds simple, but it is rather complex:
	// A column with NUMERIC affinity may contain values using all five storage
	// classes.
	// ...
	// we add some more extra rules to try to be somewhat sane
	if (sqlite_type == "date") {
		return LogicalType::DATE;
	}

	// time, time(p) - a time of day
	if (IsTimeType(sqlite_type)) {
		return LogicalType::TIME;
	}

	// datetime, timestamp
	if (StringUtil::Contains(sqlite_type, "time")) {
		return LogicalType::TIMESTAMP;
	}

	// decimal, numeric
	if (StringUtil::Contains(sqlite_type, "dec") || StringUtil::Contains(sqlite_type, "num")) {
		return LogicalType::DOUBLE;
	}

	// alright, give up and fallback to varchar
	return LogicalType::VARCHAR;
}

bool SQLiteUtils::HasTextAffinity(const string &sqlite_type) {
	// the INT rule is applied before the TEXT rule
	if (StringUtil::Contains(sqlite_type, "int")) {
		return false;
	}
	return StringUtil::Contains(sqlite_type, "char") || StringUtil::Contains(sqlite_type, "clob") ||
	       StringUtil::Contains(sqlite_type, "text");
}

string SQLiteUtils::EscapeQuotes(const string &text, char quote) {
	return StringUtil::Replace(text, string(1, quote), string(2, quote));
}

string SQLiteUtils::WriteQuotedAndEscaped(const string &text, char quote) {
	string result;
	result.reserve(text.size() + 2);
	result += quote;
	for (auto c : text) {
		if (c == quote) {
			// character matches quote - escape by adding the quote again
			result += quote;
		}
		result += c;
	}
	result += quote;
	return result;
}

string SQLiteUtils::WriteOptionallyQuoted(const string &text, char quote, bool allow_caps) {
	// SQLite has keywords that DuckDB does not, such as autoincrement
	if (!KeywordHelper::RequiresQuotes(text, allow_caps) &&
	    !sqlite3_keyword_check(text.c_str(), UnsafeNumericCast<int>(text.size()))) {
		return text;
	}
	return SQLiteUtils::WriteQuotedAndEscaped(text, quote);
}

bool SQLiteUtils::AllVarchar(ClientContext &context) {
	Value all_varchar;
	if (!context.TryGetCurrentSetting("sqlite_all_varchar", all_varchar) || all_varchar.IsNull()) {
		return false;
	}
	return BooleanValue::Get(all_varchar);
}

SQLiteValue SQLiteUtils::ReadColumn(sqlite3_stmt *stmt, int col) {
	SQLiteValue result;
	result.type = sqlite3_column_type(stmt, col);
	switch (result.type) {
	case SQLITE_INTEGER:
		result.integer = sqlite3_column_int64(stmt, col);
		break;
	case SQLITE_FLOAT:
		result.real = sqlite3_column_double(stmt, col);
		break;
	case SQLITE_TEXT:
		result.data = const_char_ptr_cast(sqlite3_column_text(stmt, col));
		result.size = NumericCast<idx_t>(sqlite3_column_bytes(stmt, col));
		break;
	case SQLITE_BLOB:
		result.data = const_char_ptr_cast(sqlite3_column_blob(stmt, col));
		result.size = NumericCast<idx_t>(sqlite3_column_bytes(stmt, col));
		break;
	default:
		break;
	}
	return result;
}

SQLiteValue SQLiteUtils::ReadValue(sqlite3_value *value) {
	SQLiteValue result;
	result.type = sqlite3_value_type(value);
	switch (result.type) {
	case SQLITE_INTEGER:
		result.integer = sqlite3_value_int64(value);
		break;
	case SQLITE_FLOAT:
		result.real = sqlite3_value_double(value);
		break;
	case SQLITE_TEXT:
		result.data = const_char_ptr_cast(sqlite3_value_text(value));
		result.size = NumericCast<idx_t>(sqlite3_value_bytes(value));
		break;
	case SQLITE_BLOB:
		result.data = const_char_ptr_cast(sqlite3_value_blob(value));
		result.size = NumericCast<idx_t>(sqlite3_value_bytes(value));
		break;
	default:
		break;
	}
	return result;
}

static timestamp_t SQLiteEpochToTimestamp(const SQLiteValue &value) {
	if (value.type == SQLITE_INTEGER) {
		return Timestamp::FromEpochSeconds(value.integer);
	}
	return Timestamp::FromEpochMicroSeconds(Cast::Operation<double, int64_t>(value.real * 1000000.0));
}

//! The text representation of a value
static string SQLiteValueText(const SQLiteValue &value) {
	switch (value.type) {
	case SQLITE_INTEGER:
		return to_string(value.integer);
	case SQLITE_FLOAT:
		return Value::DOUBLE(value.real).ToString();
	default:
		return string(value.data ? value.data : "", value.size);
	}
}

dtime_t SQLiteUtils::ToTime(const SQLiteValue &value) {
	switch (value.type) {
	case SQLITE_INTEGER:
	case SQLITE_FLOAT: {
		// seconds since midnight
		auto seconds = value.type == SQLITE_INTEGER ? double(value.integer) : value.real;
		if (!(seconds >= 0 && seconds <= double(Interval::SECS_PER_DAY))) {
			throw ConversionException("time field value out of range: %s seconds, expected a value between 0 and 86400",
			                          SQLiteValueText(value));
		}
		return dtime_t(Cast::Operation<double, int64_t>(seconds * double(Interval::MICROS_PER_SEC)));
	}
	case SQLITE_TEXT:
		// HH:MM[:SS[.SSS]] - the time of day is read from a text with a date
		return Time::FromCString(value.data, value.size);
	default:
		throw ConversionException("Cannot convert a SQLite BLOB value to TIME");
	}
}

Value SQLiteUtils::ToDuckDBValue(const SQLiteValue &value, const LogicalType &type) {
	if (value.type == SQLITE_NULL) {
		return Value(type);
	}
	switch (type.id()) {
	case LogicalTypeId::TIME:
		return Value::TIME(ToTime(value));
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIMESTAMP: {
		bool is_date = type.id() == LogicalTypeId::DATE;
		switch (value.type) {
		case SQLITE_INTEGER:
		case SQLITE_FLOAT: {
			auto ts = SQLiteEpochToTimestamp(value);
			return is_date ? Value::DATE(Timestamp::GetDate(ts)) : Value::TIMESTAMP(ts);
		}
		case SQLITE_TEXT:
			if (is_date) {
				return Value::DATE(Date::FromCString(value.data, value.size));
			}
			return Value::TIMESTAMP(Timestamp::FromCString(value.data, value.size));
		default:
			throw ConversionException("Cannot convert a SQLite BLOB value to %s", type.ToString());
		}
	}
	case LogicalTypeId::VARCHAR:
		// text and blobs are read as their bytes
		return Value(SQLiteValueText(value));
	case LogicalTypeId::BLOB:
		return Value::BLOB_RAW(SQLiteValueText(value));
	default:
		break;
	}
	Value source;
	switch (value.type) {
	case SQLITE_INTEGER:
		source = Value::BIGINT(value.integer);
		break;
	case SQLITE_FLOAT:
		source = Value::DOUBLE(value.real);
		break;
	case SQLITE_TEXT:
		source = Value(string(value.data, value.size));
		break;
	default:
		source = Value::BLOB_RAW(string(value.data, value.size));
		break;
	}
	return source.DefaultCastAs(type);
}

} // namespace duckdb
