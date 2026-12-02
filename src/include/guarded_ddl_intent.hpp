#pragma once
#include "duckdb.hpp"
#include "duckdb/parser/keyword_helper.hpp"

// Typed v2/v3 execution contracts. No input contains native SQL. The source DDL is
// generated independently in each scanner after validating every represented
// field. This initial native surface intentionally excludes conditional DDL,
// ONLY/inheritance, implicit column attributes and non-equivalent conversions.
namespace duckdb {
struct DDLColumnSpec {
	string name, type;
	int32_t length = 0, precision = 0, scale = 0;
	bool not_null = false;
	string default_kind, default_value;
	bool primary_key = false;
	bool identity = false;
};

struct DDLUniqueSpec {
	string name;
	vector<string> keys;
};

struct DDLCheckNode {
	string kind, column_name, op, value_kind;
	vector<string> values;
	vector<int32_t> children;
};

struct GuardedDDLIntent {
	int32_t contract_version = 2;
	string database, schema, operation, action, name, index, owner, new_name, column_name, sql;
	vector<string> columns, keys;
	string default_kind, default_value, constraint_name, constraint_kind, check_column, check_operator, check_value,
	    reference_schema, reference_table, identity_mode;
	vector<string> constraint_keys, reference_keys;
	vector<DDLColumnSpec> column_specs;
	bool conditional = false;
	string primary_key_name;
	vector<string> primary_key_keys;
	vector<string> key_orders;
	vector<DDLUniqueSpec> unique_constraints;
	string fk_on_delete, fk_on_update;
	vector<DDLCheckNode> check_nodes;
	static GuardedDDLIntent BindV4(const vector<Value> &input, bool mysql);
	static GuardedDDLIntent BindV6(const vector<Value> &input, bool mysql);
	static string ColumnTypeV6(const string &type, int32_t length, int32_t precision, int32_t scale, bool mysql);
	static string ColumnTypeV5(const string &type, int32_t length, int32_t precision, int32_t scale, bool mysql) {
		if (type == "numeric") {
			if (length || precision < 1 || precision > (mysql ? 65 : 38) || scale < 0 || scale > precision ||
			    (mysql && scale > 30))
				throw BinderException("DDL numeric precision/scale is unsupported");
			return "DECIMAL(" + std::to_string(precision) + "," + std::to_string(scale) + ")";
		}
		if (type == "timestamp" || type == "time") {
			if (length || precision < 0 || precision > 6 || scale || (mysql && type == "time"))
				throw BinderException("DDL temporal precision is unsupported");
			return string(mysql            ? "DATETIME("
			              : type == "time" ? "TIME("
			                               : "TIMESTAMP(") +
			       std::to_string(precision) + ")" + (mysql ? "" : " WITHOUT TIME ZONE");
		}
		if (precision || scale)
			throw BinderException("DDL unexpected type modifiers");
		if (type == "varchar" && length >= 1 && length <= (mysql ? 16383 : 10485760))
			return "VARCHAR(" + std::to_string(length) + ")";
		if (length)
			throw BinderException("DDL unexpected length");
		if (type == "smallint" || type == "integer" || type == "bigint" || type == "text" || type == "date")
			return type;
		if (type == "real")
			return mysql ? "FLOAT" : "REAL";
		if (type == "double")
			return mysql ? "DOUBLE" : "DOUBLE PRECISION";
		if (!mysql && (type == "boolean" || type == "uuid" || type == "bytea"))
			return type;
		throw BinderException("DDL column type is unsupported");
	}

	static bool Name(const string &s) {
		return !s.empty() && s.size() <= 63 && s.find('\0') == string::npos;
	}
	static string Text(const Value &v) {
		if (v.IsNull() || v.type().id() != LogicalTypeId::VARCHAR)
			throw BinderException("DDL structured input is invalid");
		return v.GetValue<string>();
	}
	static GuardedDDLIntent Bind(const vector<Value> &input, bool mysql, int32_t contract = 2) {
		if (contract == 4)
			return BindV4(input, mysql);
		if (contract == 6)
			return BindV6(input, mysql);
		if (input.size() != 5)
			throw BinderException("DDL structured input is invalid");
		GuardedDDLIntent d;
		d.contract_version = contract;
		d.database = Text(input[1]);
		d.schema = Text(input[2]);
		d.operation = Text(input[3]);
		if (!Name(d.database) || !Name(d.schema) || d.operation.size() != 36)
			throw BinderException("DDL source scope is invalid");
		for (idx_t i = 0; i < d.operation.size(); i++) {
			auto c = d.operation[i];
			if ((i == 8 || i == 13 || i == 18 || i == 23) ? c != '-'
			                                              : !((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
				throw BinderException("DDL operation identity is invalid");
		}
		if (mysql && d.database != d.schema)
			throw BinderException("DDL source scope is invalid");
		const auto &v = input[4];
		if (v.IsNull() || v.type().id() != LogicalTypeId::STRUCT)
			throw BinderException("DDL structured input is invalid");
		const auto &types = StructType::GetChildTypes(v.type());
		const auto &fields = StructValue::GetChildren(v);
		vector<string> names = {"contract_version", "target_contract", "action", "name", "index_name", "owner"};
		if (contract == 3 || contract == 5) {
			names.push_back("new_name");
			names.push_back("column_name");
		}
		names.push_back("columns");
		names.push_back("keys");
		if (types.size() != names.size())
			throw BinderException("DDL fields are invalid");
		for (idx_t i = 0; i < names.size(); i++)
			if (types[i].first != names[i] || fields[i].IsNull())
				throw BinderException("DDL fields are invalid");
		if (fields[0].type().id() != LogicalTypeId::INTEGER || fields[0].GetValue<int32_t>() != contract ||
		    Text(fields[1]) != "EXECUTION_NAME")
			throw BinderException("DDL contract is unavailable");
		d.action = Text(fields[2]);
		d.name = Text(fields[3]);
		d.index = Text(fields[4]);
		d.owner = Text(fields[5]);
		if (!Name(d.name) || (!d.index.empty() && !Name(d.index)) || (!d.owner.empty() && !Name(d.owner)))
			throw BinderException("DDL target name is invalid");
		const idx_t offset = contract == 3 || contract == 5 ? 2 : 0;
		if (contract == 3 || contract == 5) {
			d.new_name = Text(fields[6]);
			d.column_name = Text(fields[7]);
			if ((!d.new_name.empty() && !Name(d.new_name)) || (!d.column_name.empty() && !Name(d.column_name)))
				throw BinderException("DDL altered name is invalid");
		}
		const bool extended_action = d.action == "rename_table" || d.action == "add_column" ||
		                             d.action == "rename_column" || d.action == "rename_index";
		if (contract == 5 ? (d.action != "create_table" && d.action != "add_column")
		                  : extended_action != (contract == 3))
			throw BinderException("DDL action requires a different contract");
		if (fields[6 + offset].type().id() != LogicalTypeId::LIST ||
		    fields[7 + offset].type().id() != LogicalTypeId::LIST)
			throw BinderException("DDL payload is invalid");
		const auto &cols = ListValue::GetChildren(fields[6 + offset]);
		const auto &keys = ListValue::GetChildren(fields[7 + offset]);
		if (cols.size() > 256 || keys.size() > 32)
			throw BinderException("DDL payload bound exceeded");
		auto quote = [&](const string &s) {
			return KeywordHelper::WriteQuoted(s, mysql ? '`' : '"');
		};
		vector<string> seen;
		for (auto &col : cols) {
			if (col.IsNull() || col.type().id() != LogicalTypeId::STRUCT)
				throw BinderException("DDL column definition is invalid");
			const auto &ct = StructType::GetChildTypes(col.type());
			const auto &cv = StructValue::GetChildren(col);
			if (ct.size() != (contract == 5 ? 5 : 3) || ct[0].first != "name" || ct[1].first != "type" ||
			    ct[2].first != "length" || cv[2].IsNull() || cv[2].type().id() != LogicalTypeId::INTEGER)
				throw BinderException("DDL column fields are invalid");
			string n = Text(cv[0]), type = Text(cv[1]);
			if (!Name(n) || std::find(seen.begin(), seen.end(), n) != seen.end())
				throw BinderException("DDL duplicate column is invalid");
			seen.push_back(n);
			auto length = cv[2].GetValue<int32_t>();
			string native;
			if (contract == 5) {
				if (ct[3].first != "precision" || ct[4].first != "scale" || cv[3].IsNull() || cv[4].IsNull() ||
				    cv[3].type().id() != LogicalTypeId::INTEGER || cv[4].type().id() != LogicalTypeId::INTEGER)
					throw BinderException("DDL numeric/time modifiers are invalid");
				native = ColumnTypeV5(type, length, cv[3].GetValue<int32_t>(), cv[4].GetValue<int32_t>(), mysql);
			} else if (type == "smallint" || type == "integer" || type == "bigint") {
				if (length)
					throw BinderException("DDL column length is invalid");
				native = type;
			} else if (type == "varchar" && length >= 1 && length <= (mysql ? 16383 : 10485760)) {
				native = "VARCHAR(" + std::to_string(length) + ")";
			} else if (type == "text" && !mysql && !length) {
				native = "TEXT";
			} else {
				throw BinderException("DDL column type is unsupported");
			}
			d.columns.push_back(quote(n) + " " + native);
		}
		for (auto &key : keys) {
			string n = Text(key);
			if (!Name(n) || std::find(d.keys.begin(), d.keys.end(), n) != d.keys.end())
				throw BinderException("DDL index key is invalid");
			d.keys.push_back(n);
		}
		const auto target = quote(d.schema) + "." + quote(d.name);
		if (d.action == "create_table") {
			if (d.columns.empty() || !d.keys.empty() || !d.index.empty() || !d.owner.empty() || !d.new_name.empty() ||
			    !d.column_name.empty())
				throw BinderException("DDL create table options are invalid");
			d.sql = "CREATE TABLE " + target + " (" + StringUtil::Join(d.columns, ",") + ")";
			if (mysql)
				d.sql += " ENGINE=InnoDB";
		} else if (d.action == "drop_table") {
			if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() || !d.owner.empty())
				throw BinderException("DDL drop table options are invalid");
			d.sql = "DROP TABLE " + target + (mysql ? "" : " RESTRICT");
		} else if (d.action == "create_index" || d.action == "create_unique_index") {
			if (!d.columns.empty() || d.keys.empty() || d.index.empty() || !d.owner.empty())
				throw BinderException("DDL create index options are invalid");
			vector<string> keySQL;
			for (auto &key : d.keys)
				keySQL.push_back(quote(key));
			d.sql = string(d.action == "create_unique_index" ? "CREATE UNIQUE INDEX " : "CREATE INDEX ") +
			        quote(d.index) + (mysql ? " USING BTREE ON " : " ON ") + target +
			        (mysql ? " (" : " USING btree (") + StringUtil::Join(keySQL, ",") + ")";
		} else if (d.action == "drop_index") {
			if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() ||
			    (mysql ? d.owner.empty() : !d.owner.empty()))
				throw BinderException("DDL drop index options are invalid");
			d.sql = "DROP INDEX " +
			        (mysql ? quote(d.name) + " ON " + quote(d.schema) + "." + quote(d.owner) : target + " RESTRICT");
		} else if (d.action == "rename_table") {
			if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() || !d.owner.empty() ||
			    !d.column_name.empty() || d.new_name.empty() || d.new_name == d.name)
				throw BinderException("DDL rename table options are invalid");
			d.sql = mysql ? "RENAME TABLE " + target + " TO " + quote(d.schema) + "." + quote(d.new_name)
			              : "ALTER TABLE " + target + " RENAME TO " + quote(d.new_name);
		} else if (d.action == "add_column") {
			if (d.columns.size() != 1 || !d.keys.empty() || !d.index.empty() || !d.owner.empty() ||
			    !d.column_name.empty() || !d.new_name.empty())
				throw BinderException("DDL add column options are invalid");
			// ONLY prevents implicit propagation into PG inheritance children.
			d.sql = "ALTER TABLE " + string(mysql ? "" : "ONLY ") + target + " ADD COLUMN " + d.columns[0];
		} else if (d.action == "rename_column") {
			if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() || !d.owner.empty() ||
			    d.column_name.empty() || d.new_name.empty() || d.new_name == d.column_name)
				throw BinderException("DDL rename column options are invalid");
			d.sql = "ALTER TABLE " + string(mysql ? "" : "ONLY ") + target + " RENAME COLUMN " + quote(d.column_name) +
			        " TO " + quote(d.new_name);
		} else if (d.action == "rename_index") {
			if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() || !d.column_name.empty() ||
			    d.new_name.empty() || d.new_name == d.name || (mysql ? d.owner.empty() : !d.owner.empty()))
				throw BinderException("DDL rename index options are invalid");
			d.sql = mysql ? "ALTER TABLE " + quote(d.schema) + "." + quote(d.owner) + " RENAME INDEX " + quote(d.name) +
			                    " TO " + quote(d.new_name)
			              : "ALTER INDEX " + target + " RENAME TO " + quote(d.new_name);
		} else {
			throw BinderException("DDL action is unsupported");
		}
		if (d.sql.size() > 65536)
			throw BinderException("DDL generated statement bound exceeded");
		return d;
	}
};
} // namespace duckdb

#include "guarded_ddl_v4.hpp"
#include "guarded_ddl_v6.hpp"
