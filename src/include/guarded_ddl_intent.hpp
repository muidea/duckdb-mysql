#pragma once
#include "duckdb.hpp"
#include "duckdb/parser/keyword_helper.hpp"
#include <functional>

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
	bool unique = false;
	bool identity = false;
	string native_type;
};

struct DDLCheckNode {
	string kind, column_name, op, value_kind;
	vector<string> values;
	vector<int32_t> children;
};

struct GuardedDDLIntent {
	int32_t contract_version = 2;
	bool conditional = false;
	bool has_check_constraint = false;
	string database, schema, operation, action, name, index, owner, new_name, column_name, query_sql, sql;
	vector<string> columns, constraints, keys;
	vector<DDLColumnSpec> column_specs;
	string default_kind, default_value, constraint_name, constraint_kind, check_column, check_operator, check_value,
	    reference_schema, reference_table, identity_mode;
	vector<string> constraint_keys, reference_keys;
	vector<string> key_orders;
	string fk_on_delete, fk_on_update;
	vector<DDLCheckNode> check_nodes;
	static GuardedDDLIntent BindV4(const vector<Value> &input, bool mysql, bool conditional = false);
	static bool SimpleIntLiteral(const string &s) {
		if (s.empty() || s.size() > 38)
			return false;
		idx_t i = s[0] == '-' ? 1 : 0;
		if (i == s.size())
			return false;
		for (; i < s.size(); i++) {
			if (s[i] < '0' || s[i] > '9')
				return false;
		}
		return true;
	}
	static bool SimpleDecimalLiteral(const string &s) {
		if (s.empty() || s.size() > 67 || s.find('\0') != string::npos)
			return false;
		idx_t i = 0;
		if (s[0] == '-') {
			i = 1;
			if (i >= s.size())
				return false;
		}
		idx_t dot = s.find('.', i);
		if (dot == string::npos || dot == i || dot + 1 >= s.size() || s.find('.', dot + 1) != string::npos)
			return false;
		idx_t int_len = dot - i;
		idx_t frac_len = s.size() - dot - 1;
		if (int_len + frac_len > 65 || (int_len > 1 && s[i] == '0'))
			return false;
		for (idx_t k = i; k < dot; k++) {
			if (s[k] < '0' || s[k] > '9')
				return false;
		}
		for (idx_t k = dot + 1; k < s.size(); k++) {
			if (s[k] < '0' || s[k] > '9')
				return false;
		}
		return true;
	}
	static string DefaultLiteralSQL(const string &kind, const string &value, bool mysql) {
		if (kind == "null" && value.empty())
			return "NULL";
		if (kind == "integer" && SimpleIntLiteral(value))
			return value;
		if (kind == "decimal" && SimpleDecimalLiteral(value))
			return value;
		if (kind == "boolean" && (value == "true" || value == "false"))
			return mysql ? (value == "true" ? "1" : "0") : (value == "true" ? "TRUE" : "FALSE");
		if (kind == "string" && value.size() <= 4096 && value.find('\0') == string::npos)
			return "'" + StringUtil::Replace(value, "'", "''") + "'";
		throw BinderException("DDL default literal is invalid");
	}
	static string ColumnTypeV5(const string &type, int32_t length, int32_t precision, int32_t scale, bool mysql) {
		if (type == "numeric") {
			if (length || precision < 1 || precision > (mysql ? 65 : 38) || scale < 0 || scale > precision ||
			    (mysql && scale > 30))
				throw BinderException("DDL numeric precision/scale is unsupported");
			return "DECIMAL(" + std::to_string(precision) + "," + std::to_string(scale) + ")";
		}
		if (type == "timestamp" || type == "timestamptz" || type == "time") {
			if (length || precision < 0 || precision > 6 || scale)
				throw BinderException("DDL temporal precision is unsupported");
			if (mysql) {
				if (type == "timestamp")
					return "DATETIME(" + std::to_string(precision) + ")";
				if (type == "timestamptz")
					return "TIMESTAMP(" + std::to_string(precision) + ")";
				return "TIME(" + std::to_string(precision) + ")";
			}
			if (type == "timestamptz")
				return "TIMESTAMP(" + std::to_string(precision) + ") WITH TIME ZONE";
			return string(type == "time" ? "TIME(" : "TIMESTAMP(") + std::to_string(precision) +
			       ") WITHOUT TIME ZONE";
		}
		if (precision || scale)
			throw BinderException("DDL unexpected type modifiers");
		if (type == "varchar" && length >= 1 && length <= (mysql ? 16383 : 10485760))
			return "VARCHAR(" + std::to_string(length) + ")";
		if (type == "char" && length >= 1 && length <= (mysql ? 255 : 10485760))
			return "CHAR(" + std::to_string(length) + ")";
		if (length)
			throw BinderException("DDL unexpected length");
		if (type == "smallint" || type == "integer" || type == "bigint" || type == "text" || type == "date")
			return type;
		if (type == "real")
			return mysql ? "FLOAT" : "REAL";
		if (type == "double")
			return mysql ? "DOUBLE" : "DOUBLE PRECISION";
		if (mysql) {
			if (type == "boolean")
				return "TINYINT(1)";
			if (type == "bytea")
				return "LONGBLOB";
			if (type == "uuid")
				return "CHAR(36)";
		} else if (type == "boolean" || type == "uuid" || type == "bytea") {
			return type;
		}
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
	static GuardedDDLIntent Bind(const vector<Value> &input, bool mysql, int32_t contract = 2,
	                             bool conditional = false) {
		if (contract == 4)
			return BindV4(input, mysql, conditional);
		if (input.size() != 5)
			throw BinderException("DDL structured input is invalid");
		GuardedDDLIntent d;
		d.contract_version = contract;
		d.conditional = conditional;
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
		const auto &v = input[4];
		if (v.IsNull() || v.type().id() != LogicalTypeId::STRUCT)
			throw BinderException("DDL structured input is invalid");
		const auto &types = StructType::GetChildTypes(v.type());
		const auto &fields = StructValue::GetChildren(v);
		vector<string> names = {"contract_version", "target_contract", "action", "name", "index_name", "owner"};
		if (contract == 3 || contract == 5 || contract == 6) {
			names.push_back("new_name");
			names.push_back("column_name");
		}
		if (contract == 6) {
			names.push_back("query_sql");
			names.push_back("constraints");
		}
		names.push_back("columns");
		names.push_back("keys");
		const bool v6_with_key_orders = (contract == 6 && types.size() == 13);
		if (contract == 6 ? (types.size() != 12 && types.size() != 13) : (types.size() != names.size()))
			throw BinderException("DDL fields are invalid");
		for (idx_t i = 0; i < names.size(); i++)
			if (types[i].first != names[i] || fields[i].IsNull())
				throw BinderException("DDL fields are invalid");
		if (v6_with_key_orders) {
			if (types[12].first != "key_orders" || fields[12].IsNull() ||
			    fields[12].type().id() != LogicalTypeId::LIST)
				throw BinderException("DDL key orders list is invalid");
			const auto &order_items = ListValue::GetChildren(fields[12]);
			if (order_items.size() > 32)
				throw BinderException("DDL key order limit exceeded");
			for (const auto &item : order_items) {
				auto ord = Text(item);
				if (ord != "asc" && ord != "desc")
					throw BinderException("DDL index key order is invalid");
				d.key_orders.push_back(std::move(ord));
			}
		}
		if (fields[0].type().id() != LogicalTypeId::INTEGER || fields[0].GetValue<int32_t>() != contract ||
		    Text(fields[1]) != "EXECUTION_NAME")
			throw BinderException("DDL contract is unavailable");
		d.action = Text(fields[2]);
		if (mysql && d.database != d.schema && d.action != "create_schema" && d.action != "drop_schema")
			throw BinderException("DDL source scope is invalid");
		d.name = Text(fields[3]);
		d.index = Text(fields[4]);
		d.owner = Text(fields[5]);
		if (!Name(d.name) || (!d.index.empty() && !Name(d.index)) || (!d.owner.empty() && !Name(d.owner)))
			throw BinderException("DDL target name is invalid");
		const idx_t offset = (contract == 3 || contract == 5) ? 2 : (contract == 6 ? 4 : 0);
		if (contract == 3 || contract == 5 || contract == 6) {
			d.new_name = Text(fields[6]);
			d.column_name = Text(fields[7]);
			if ((!d.new_name.empty() && !Name(d.new_name)) || (!d.column_name.empty() && !Name(d.column_name)))
				throw BinderException("DDL altered name is invalid");
		}
		if (contract == 6) {
			d.query_sql = Text(fields[8]);
			if (d.query_sql.size() > 65536 || d.query_sql.find('\0') != string::npos)
				throw BinderException("DDL query payload is invalid");
		}
		const bool extended_action = d.action == "rename_table" || d.action == "add_column" ||
		                             d.action == "rename_column" || d.action == "rename_index";
		const bool v5_action = d.action == "create_table" || d.action == "add_column" || d.action == "drop_column" ||
		                       d.action == "alter_column_type" || d.action == "create_schema" ||
		                       d.action == "drop_schema";
		const bool v6_action = d.action == "create_table" || d.action == "add_column" ||
		                       d.action == "create_index" || d.action == "create_unique_index" ||
		                       d.action == "add_constraint" || d.action == "set_default";
		if (contract == 6 ? !v6_action : contract == 5 ? !v5_action : extended_action != (contract == 3))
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
		vector<string> inline_pk_keys;
		idx_t identity_count = 0;
		for (auto &col : cols) {
			if (col.IsNull() || col.type().id() != LogicalTypeId::STRUCT)
				throw BinderException("DDL column definition is invalid");
			const auto &ct = StructType::GetChildTypes(col.type());
			const auto &cv = StructValue::GetChildren(col);
			const bool valid_arity = contract == 6 ? (ct.size() == 10 || ct.size() == 11)
			                                       : (ct.size() == (contract == 5 ? 5 : 3));
			if (!valid_arity || ct[0].first != "name" || ct[1].first != "type" ||
			    ct[2].first != "length" || cv[2].IsNull() || cv[2].type().id() != LogicalTypeId::INTEGER)
				throw BinderException("DDL column fields are invalid");
			string n = Text(cv[0]), type = Text(cv[1]);
			if (!Name(n) || std::find(seen.begin(), seen.end(), n) != seen.end())
				throw BinderException("DDL duplicate column is invalid");
			seen.push_back(n);
			auto length = cv[2].GetValue<int32_t>();
			DDLColumnSpec spec;
			spec.name = n;
			spec.type = type;
			spec.length = length;
			string extra_col;
			if (contract == 5 || contract == 6) {
				if (ct[3].first != "precision" || ct[4].first != "scale" || cv[3].IsNull() || cv[4].IsNull() ||
				    cv[3].type().id() != LogicalTypeId::INTEGER || cv[4].type().id() != LogicalTypeId::INTEGER)
					throw BinderException("DDL numeric/time modifiers are invalid");
				spec.precision = cv[3].GetValue<int32_t>();
				spec.scale = cv[4].GetValue<int32_t>();
				if (!(contract == 6 && d.action == "set_default" && type.empty() && !length && !spec.precision &&
				      !spec.scale)) {
					spec.native_type = ColumnTypeV5(type, length, spec.precision, spec.scale, mysql);
				}
			} else if (type == "smallint" || type == "integer" || type == "bigint") {
				if (length)
					throw BinderException("DDL column length is invalid");
				spec.native_type = type;
			} else if (type == "varchar" && length >= 1 && length <= (mysql ? 16383 : 10485760)) {
				spec.native_type = "VARCHAR(" + std::to_string(length) + ")";
			} else if (type == "text" && !mysql && !length) {
				spec.native_type = "TEXT";
			} else {
				throw BinderException("DDL column type is unsupported");
			}
			if (contract == 6) {
				if (ct[5].first != "not_null" || ct[6].first != "default_kind" || ct[7].first != "default_value" ||
				    ct[8].first != "primary_key" || ct[9].first != "unique" || cv[5].IsNull() || cv[8].IsNull() ||
				    cv[9].IsNull() || cv[5].type().id() != LogicalTypeId::BOOLEAN ||
				    cv[8].type().id() != LogicalTypeId::BOOLEAN || cv[9].type().id() != LogicalTypeId::BOOLEAN)
					throw BinderException("DDL v6 column modifiers are invalid");
				if (ct.size() == 11) {
					if (ct[10].first != "identity" || cv[10].IsNull() ||
					    cv[10].type().id() != LogicalTypeId::BOOLEAN)
						throw BinderException("DDL v6 column modifiers are invalid");
					spec.identity = cv[10].GetValue<bool>();
				}
				spec.not_null = cv[5].GetValue<bool>();
				spec.default_kind = Text(cv[6]);
				spec.default_value = Text(cv[7]);
				spec.primary_key = cv[8].GetValue<bool>();
				spec.unique = cv[9].GetValue<bool>();
				if (spec.default_kind.empty() && !spec.default_value.empty())
					throw BinderException("DDL column default kind is missing");
				if ((spec.not_null || spec.primary_key) && spec.default_kind == "null")
					throw BinderException("DDL NOT NULL column cannot default to NULL");
				if (spec.primary_key) {
					inline_pk_keys.push_back(spec.name);
				}
				if (spec.identity) {
					if (d.action != "create_table" || !spec.default_kind.empty() ||
					    (spec.type != "smallint" && spec.type != "integer" && spec.type != "bigint"))
						throw BinderException("DDL identity column specification is invalid");
					identity_count++;
				}
				if (spec.identity) {
					extra_col += mysql ? " NOT NULL AUTO_INCREMENT" : " GENERATED BY DEFAULT AS IDENTITY";
				} else {
					if (spec.not_null)
						extra_col += " NOT NULL";
					if (!spec.default_kind.empty()) {
						if (spec.default_kind == "null") {
							extra_col += (mysql ? " NULL DEFAULT NULL" : " DEFAULT NULL");
						} else {
							if (mysql && spec.type == "timestamptz" && !spec.not_null && !spec.primary_key)
								extra_col += " NULL";
							extra_col += " DEFAULT " + DefaultLiteralSQL(spec.default_kind, spec.default_value, mysql);
						}
					} else if (mysql && spec.type == "timestamptz" && !spec.not_null && !spec.primary_key) {
						// Avoid MySQL 5.7 implicit NOT NULL DEFAULT CURRENT_TIMESTAMP promotion.
						extra_col += " NULL DEFAULT NULL";
					}
				}
				if (spec.primary_key)
					extra_col += " PRIMARY KEY";
				if (spec.unique)
					extra_col += " UNIQUE";
			} else if (mysql && spec.type == "timestamptz" &&
			           (d.action == "create_table" || d.action == "add_column")) {
				extra_col += " NULL DEFAULT NULL";
			}
			d.columns.push_back(quote(n) + " " + spec.native_type + extra_col);
			d.column_specs.push_back(std::move(spec));
		}
		if (identity_count > 1)
			throw BinderException("DDL multiple identity columns are invalid");
		if (d.action != "create_table" && !inline_pk_keys.empty())
			throw BinderException("DDL inline primary key is only valid on CREATE TABLE");
		vector<string> table_pk_keys;
		if (contract == 6) {
			if (fields[9].type().id() != LogicalTypeId::LIST)
				throw BinderException("DDL constraint list is invalid");
			const auto &cons = ListValue::GetChildren(fields[9]);
			if (cons.size() > 64)
				throw BinderException("DDL constraint bound exceeded");
			if (!cons.empty() && d.action != "create_table" && d.action != "add_constraint")
				throw BinderException("DDL constraint fields are invalid");
			if (d.action == "add_constraint" && cons.size() != 1)
				throw BinderException("DDL constraint fields are invalid");
			auto literal = [](const string &s) {
				return "'" + StringUtil::Replace(s, "'", "''") + "'";
			};
			auto map_fk_action = [](const string &act) -> string {
				if (act.empty() || act == "no_action")
					return "NO ACTION";
				if (act == "restrict")
					return "RESTRICT";
				if (act == "set_null")
					return "SET NULL";
				if (act == "cascade")
					return "CASCADE";
				throw BinderException("DDL foreign key action is invalid");
			};
			vector<string> seen_constraint_names;
			for (auto &c : cons) {
				if (c.IsNull() || c.type().id() != LogicalTypeId::STRUCT)
					throw BinderException("DDL constraint definition is invalid");
				const auto &ct = StructType::GetChildTypes(c.type());
				const auto &cv = StructValue::GetChildren(c);
				const vector<string> cnames = {"name",           "kind",          "columns",
				                               "reference_schema", "reference_table", "reference_columns",
				                               "check_column",   "check_operator", "check_value"};
				const vector<string> ext_cnames = {"on_delete", "on_update", "check_nodes"};
				if (ct.size() != 9 && ct.size() != 12)
					throw BinderException("DDL constraint fields are invalid");
				for (idx_t j = 0; j < cnames.size(); j++)
					if (ct[j].first != cnames[j] || cv[j].IsNull())
						throw BinderException("DDL constraint fields are invalid");
				if (ct.size() == 12) {
					for (idx_t j = 0; j < ext_cnames.size(); j++)
						if (ct[9 + j].first != ext_cnames[j] || cv[9 + j].IsNull())
							throw BinderException("DDL constraint fields are invalid");
				}
				string cname = Text(cv[0]), kind = Text(cv[1]);
				if (!cname.empty() && !Name(cname))
					throw BinderException("DDL constraint name is invalid");
				if (d.action == "add_constraint" && cname.empty())
					throw BinderException("DDL constraint name is invalid");
				if (!cname.empty()) {
					if (std::find(seen_constraint_names.begin(), seen_constraint_names.end(), cname) !=
					    seen_constraint_names.end())
						throw BinderException("DDL duplicate constraint name is invalid");
					seen_constraint_names.push_back(cname);
				}
				string on_delete = ct.size() == 12 ? Text(cv[9]) : string();
				string on_update = ct.size() == 12 ? Text(cv[10]) : string();
				vector<DDLCheckNode> node_list;
				if (ct.size() == 12) {
					if (cv[11].type().id() != LogicalTypeId::LIST)
						throw BinderException("DDL check nodes list is invalid");
					const auto &cn_items = ListValue::GetChildren(cv[11]);
					if (cn_items.size() > 32)
						throw BinderException("DDL check nodes limit exceeded");
					for (const auto &item : cn_items) {
						if (item.IsNull() || item.type().id() != LogicalTypeId::STRUCT)
							throw BinderException("DDL check node entry is invalid");
						const auto &nt = StructType::GetChildTypes(item.type());
						const auto &nv = StructValue::GetChildren(item);
						const vector<string> node_fields = {"kind",       "column_name", "op",
						                                    "value_kind", "values",      "children"};
						if (nt.size() != node_fields.size())
							throw BinderException("DDL check node fields are invalid");
						for (idx_t j = 0; j < node_fields.size(); j++)
							if (nt[j].first != node_fields[j] || nv[j].IsNull())
								throw BinderException("DDL check node fields are invalid");
						DDLCheckNode nd;
						nd.kind = Text(nv[0]);
						nd.column_name = Text(nv[1]);
						nd.op = Text(nv[2]);
						nd.value_kind = Text(nv[3]);
						if (nv[4].type().id() != LogicalTypeId::LIST || nv[5].type().id() != LogicalTypeId::LIST)
							throw BinderException("DDL check node arrays are invalid");
						const auto &vitems = ListValue::GetChildren(nv[4]);
						if (vitems.size() > 32)
							throw BinderException("DDL check node values limit exceeded");
						for (const auto &vi : vitems) {
							auto vs = Text(vi);
							if (vs.size() > 4096)
								throw BinderException("DDL check literal length exceeded");
							nd.values.push_back(std::move(vs));
						}
						const auto &citems = ListValue::GetChildren(nv[5]);
						if (citems.size() > 16)
							throw BinderException("DDL check node children limit exceeded");
						for (const auto &ci : citems) {
							if (ci.IsNull() || ci.type().id() != LogicalTypeId::INTEGER)
								throw BinderException("DDL check child index is invalid");
							nd.children.push_back(ci.GetValue<int32_t>());
						}
						node_list.push_back(std::move(nd));
					}
				}
				if (kind != "foreign_key" && (!on_delete.empty() || !on_update.empty()))
					throw BinderException("DDL foreign key action fields are invalid");
				if (kind != "check" && !node_list.empty())
					throw BinderException("DDL check nodes are invalid for this constraint kind");
				auto extract_ckeys = [&](const Value &lv, vector<string> *keys_out = nullptr) {
					if (lv.type().id() != LogicalTypeId::LIST)
						throw BinderException("DDL constraint keys are invalid");
					auto &items = ListValue::GetChildren(lv);
					if (items.empty() || items.size() > 32)
						throw BinderException("DDL constraint keys bound exceeded");
					vector<string> out;
					for (auto &item : items) {
						auto kn = Text(item);
						if (!Name(kn))
							throw BinderException("DDL constraint key name is invalid");
						if (keys_out)
							keys_out->push_back(kn);
						out.push_back(quote(kn));
					}
					return "(" + StringUtil::Join(out, ",") + ")";
				};
				string rs = Text(cv[3]), rt = Text(cv[4]);
				string ccol = Text(cv[6]), cop = Text(cv[7]), cval = Text(cv[8]);
				string def;
				if (kind == "primary_key") {
					if (!rs.empty() || !rt.empty() || !ListValue::GetChildren(cv[5]).empty() || !ccol.empty() ||
					    !cop.empty() || !cval.empty())
						throw BinderException("DDL constraint keys are invalid");
					if (d.action == "add_constraint" && mysql && cname != "PRIMARY")
						throw BinderException("DDL primary key name cannot be preserved");
					vector<string> pk_keys;
					def = "PRIMARY KEY " + extract_ckeys(cv[2], &pk_keys);
					if (d.action == "create_table") {
						if (!table_pk_keys.empty() || !inline_pk_keys.empty())
							throw BinderException("DDL multiple primary keys are invalid");
						table_pk_keys = std::move(pk_keys);
					}
				} else if (kind == "unique") {
					if (!rs.empty() || !rt.empty() || !ListValue::GetChildren(cv[5]).empty() || !ccol.empty() ||
					    !cop.empty() || !cval.empty())
						throw BinderException("DDL constraint keys are invalid");
					if (mysql && !cname.empty() && StringUtil::CIEquals(cname, "PRIMARY"))
						throw BinderException("DDL MySQL UNIQUE constraint cannot be named PRIMARY");
					def = "UNIQUE " + extract_ckeys(cv[2]);
				} else if (kind == "foreign_key") {
					if (!ccol.empty() || !cop.empty() || !cval.empty())
						throw BinderException("DDL constraint keys are invalid");
					if (rs != d.schema || !Name(rt))
						throw BinderException("DDL foreign key target is invalid");
					auto ck = extract_ckeys(cv[2]), rk = extract_ckeys(cv[5]);
					if (ListValue::GetChildren(cv[2]).size() != ListValue::GetChildren(cv[5]).size())
						throw BinderException("DDL foreign key arity mismatch");
					string upd_sql = map_fk_action(on_update);
					string del_sql = map_fk_action(on_delete);
					def = "FOREIGN KEY " + ck + " REFERENCES " + quote(rs) + "." + quote(rt) + " " + rk +
					      " ON UPDATE " + upd_sql + " ON DELETE " + del_sql;
				} else if (kind == "check") {
					if (!ListValue::GetChildren(cv[2]).empty() || !rs.empty() || !rt.empty() ||
					    !ListValue::GetChildren(cv[5]).empty())
						throw BinderException("DDL CHECK fields are invalid");
					if (node_list.empty()) {
						if (!Name(ccol) || !SimpleIntLiteral(cval) ||
						    (cop != "=" && cop != "<>" && cop != "<" && cop != ">" && cop != "<=" && cop != ">="))
							throw BinderException("DDL CHECK constraint is invalid");
						def = "CHECK (" + quote(ccol) + " " + cop + " " + cval + ")";
					} else {
						if (!ccol.empty() || !cop.empty() || !cval.empty())
							throw BinderException("DDL CHECK legacy and extended fields cannot both be set");
						const idx_t total = node_list.size();
						vector<int> parents(total, 0);
						idx_t leaves = 0;
						auto fmt_val = [&](const string &vk, const string &val) -> string {
							if (vk == "integer") {
								if (!SimpleIntLiteral(val))
									throw BinderException("DDL CHECK integer literal is invalid");
								return val;
							}
							if (vk == "decimal") {
								if (!SimpleDecimalLiteral(val))
									throw BinderException("DDL CHECK decimal literal is invalid");
								return val;
							}
							if (vk == "boolean") {
								if (val != "true" && val != "false")
									throw BinderException("DDL CHECK boolean literal is invalid");
								return mysql ? (val == "true" ? "1" : "0") : (val == "true" ? "TRUE" : "FALSE");
							}
							if (vk == "string") {
								if (val.size() > 4096 || val.find('\0') != string::npos)
									throw BinderException("DDL CHECK string literal is invalid");
								return literal(val);
							}
							throw BinderException("DDL CHECK value kind is invalid");
						};
						std::function<string(idx_t, int)> build_check = [&](idx_t idx, int depth) -> string {
							if (depth > 4 || idx >= total)
								throw BinderException("DDL CHECK node depth or index exceeded");
							const auto &nd = node_list[idx];
							if (nd.kind == "comparison") {
								leaves++;
								if (leaves > 16 || !Name(nd.column_name) || !nd.children.empty() ||
								    nd.values.size() != 1)
									throw BinderException("DDL CHECK comparison node is invalid");
								if (nd.value_kind == "integer" || nd.value_kind == "decimal") {
									if (nd.op != "=" && nd.op != "<>" && nd.op != "<" && nd.op != ">" &&
									    nd.op != "<=" && nd.op != ">=")
										throw BinderException("DDL CHECK numeric operator is invalid");
								} else if (nd.value_kind == "string" || nd.value_kind == "boolean") {
									if (nd.op != "=" && nd.op != "<>")
										throw BinderException("DDL CHECK literal operator is invalid");
								} else {
									throw BinderException("DDL CHECK value kind is invalid");
								}
								return quote(nd.column_name) + " " + nd.op + " " +
								       fmt_val(nd.value_kind, nd.values[0]);
							}
							if (nd.kind == "in") {
								leaves++;
								if (leaves > 16 || !Name(nd.column_name) || !nd.op.empty() || !nd.children.empty() ||
								    (nd.value_kind != "integer" && nd.value_kind != "decimal" &&
								     nd.value_kind != "string") ||
								    nd.values.empty() || nd.values.size() > 32)
									throw BinderException("DDL CHECK IN node is invalid");
								vector<string> vals;
								vals.reserve(nd.values.size());
								for (const auto &v : nd.values)
									vals.push_back(fmt_val(nd.value_kind, v));
								return quote(nd.column_name) + " IN (" + StringUtil::Join(vals, ",") + ")";
							}
							if (nd.kind == "between") {
								leaves++;
								if (leaves > 16 || !Name(nd.column_name) || !nd.op.empty() || !nd.children.empty() ||
								    (nd.value_kind != "integer" && nd.value_kind != "decimal") ||
								    nd.values.size() != 2)
									throw BinderException("DDL CHECK BETWEEN node is invalid");
								return quote(nd.column_name) + " BETWEEN " +
								       fmt_val(nd.value_kind, nd.values[0]) + " AND " +
								       fmt_val(nd.value_kind, nd.values[1]);
							}
							if (nd.kind == "and" || nd.kind == "or") {
								if (!nd.column_name.empty() || !nd.op.empty() || !nd.value_kind.empty() ||
								    !nd.values.empty() || nd.children.size() < 2 || nd.children.size() > 16)
									throw BinderException("DDL CHECK boolean node is invalid");
								vector<string> parts;
								parts.reserve(nd.children.size());
								string joiner = nd.kind == "and" ? " AND " : " OR ";
								for (int32_t ch : nd.children) {
									if (ch <= static_cast<int32_t>(idx) || static_cast<idx_t>(ch) >= total)
										throw BinderException("DDL CHECK child index out of order");
									if (parents[ch] != 0)
										throw BinderException("DDL CHECK DAG/cycle is invalid");
									parents[ch] = 1;
									parts.push_back("(" + build_check(static_cast<idx_t>(ch), depth + 1) + ")");
								}
								return StringUtil::Join(parts, joiner);
							}
							throw BinderException("DDL CHECK node kind is invalid");
						};
						string expr = build_check(0, 1);
						if (leaves == 0 || parents[0] != 0)
							throw BinderException("DDL CHECK tree invalid");
						for (idx_t k = 1; k < total; k++)
							if (parents[k] != 1)
								throw BinderException("DDL CHECK orphan node");
						def = "CHECK (" + expr + ")";
					}
					d.has_check_constraint = true;
				} else {
					throw BinderException("DDL constraint kind is unsupported");
				}
				if (d.action == "add_constraint") {
					d.constraint_name = cname;
					d.constraint_kind = kind;
					d.fk_on_delete = std::move(on_delete);
					d.fk_on_update = std::move(on_update);
					d.check_nodes = std::move(node_list);
				}
				if (!cname.empty() && !(mysql && kind == "primary_key"))
					d.constraints.push_back("CONSTRAINT " + quote(cname) + " " + def);
				else
					d.constraints.push_back(def);
			}
			if (mysql && d.action == "create_table") {
				const auto &effective_pk = !table_pk_keys.empty() ? table_pk_keys : inline_pk_keys;
				for (const auto &spec : d.column_specs) {
					if (spec.identity && (effective_pk.size() != 1 || effective_pk[0] != spec.name))
						throw BinderException("DDL MySQL AUTO_INCREMENT column must be the single-column PRIMARY KEY");
				}
			}
		}
		for (auto &key : keys) {
			string n = Text(key);
			if (!Name(n) || std::find(d.keys.begin(), d.keys.end(), n) != d.keys.end())
				throw BinderException("DDL index key is invalid");
			d.keys.push_back(n);
		}
		if (d.action != "create_index" && d.action != "create_unique_index") {
			if (!d.key_orders.empty())
				throw BinderException("DDL key orders are invalid for this action");
		} else if (!d.key_orders.empty() && d.key_orders.size() != d.keys.size()) {
			throw BinderException("DDL key orders length mismatch");
		}
		const auto target = quote(d.schema) + "." + quote(d.name);
		if (d.action == "create_table") {
			if (d.columns.empty() || !d.keys.empty() || !d.index.empty() || !d.owner.empty() || !d.new_name.empty() ||
			    !d.column_name.empty())
				throw BinderException("DDL create table options are invalid");
			vector<string> defs = d.columns;
			defs.insert(defs.end(), d.constraints.begin(), d.constraints.end());
			d.sql = "CREATE TABLE " + string(conditional ? "IF NOT EXISTS " : "") + target + " (" +
			        StringUtil::Join(defs, ",") + ")";
			if (mysql)
				d.sql += " ENGINE=InnoDB";
		} else if (d.action == "drop_table") {
			if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() || !d.owner.empty())
				throw BinderException("DDL drop table options are invalid");
			d.sql = "DROP TABLE " + string(conditional ? "IF EXISTS " : "") + target + (mysql ? "" : " RESTRICT");
		} else if (d.action == "create_index" || d.action == "create_unique_index") {
			if (!d.columns.empty() || !d.constraints.empty() || d.keys.empty() || d.index.empty() || !d.owner.empty() ||
			    !d.new_name.empty() || !d.column_name.empty())
				throw BinderException("DDL create index options are invalid");
			vector<string> keySQL;
			for (idx_t idx = 0; idx < d.keys.size(); idx++) {
				string part = quote(d.keys[idx]);
				if (idx < d.key_orders.size() && d.key_orders[idx] == "desc") {
					part += " DESC";
				}
				keySQL.push_back(std::move(part));
			}
			d.sql = string(d.action == "create_unique_index" ? "CREATE UNIQUE INDEX " : "CREATE INDEX ") +
			        string(conditional && !mysql ? "IF NOT EXISTS " : "") + quote(d.index) +
			        (mysql ? " USING BTREE ON " : " ON ") + target + (mysql ? " (" : " USING btree (") +
			        StringUtil::Join(keySQL, ",") + ")";
		} else if (d.action == "drop_index") {
			if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() ||
			    (mysql ? (d.owner.empty() && !conditional) : !d.owner.empty()))
				throw BinderException("DDL drop index options are invalid");
			d.sql = "DROP INDEX " + (mysql ? quote(d.name) + " ON " + quote(d.schema) + "." + quote(d.owner)
			                               : string(conditional ? "IF EXISTS " : "") + target + " RESTRICT");
		} else if (d.action == "rename_table") {
			if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() || !d.owner.empty() ||
			    !d.column_name.empty() || d.new_name.empty() || d.new_name == d.name)
				throw BinderException("DDL rename table options are invalid");
			d.sql = mysql ? "RENAME TABLE " + target + " TO " + quote(d.schema) + "." + quote(d.new_name)
			              : "ALTER TABLE " + target + " RENAME TO " + quote(d.new_name);
		} else if (d.action == "add_column") {
			if (d.columns.size() != 1 || !d.keys.empty() || !d.index.empty() || !d.owner.empty() ||
			    !d.column_name.empty() || !d.new_name.empty() || !d.constraints.empty())
				throw BinderException("DDL add column options are invalid");
			// ONLY prevents implicit propagation into PG inheritance children.
			d.sql = "ALTER TABLE " + string(mysql ? "" : "ONLY ") + target + " ADD COLUMN " +
			        string(conditional && !mysql ? "IF NOT EXISTS " : "") + d.columns[0];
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
		} else if (d.action == "drop_column") {
			if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() || !d.owner.empty() ||
			    !d.new_name.empty() || d.column_name.empty())
				throw BinderException("DDL drop column options are invalid");
			d.sql = "ALTER TABLE " + string(mysql ? "" : "ONLY ") + target + " DROP COLUMN " +
			        string(conditional && !mysql ? "IF EXISTS " : "") + quote(d.column_name) +
			        (mysql ? "" : " RESTRICT");
		} else if (d.action == "alter_column_type") {
			if (d.columns.size() != 1 || d.column_specs.size() != 1 || !d.keys.empty() || !d.index.empty() ||
			    !d.owner.empty() || !d.new_name.empty() || d.column_name.empty() ||
			    d.column_specs[0].name != d.column_name)
				throw BinderException("DDL alter column type options are invalid");
			d.sql = mysql
			            ? ("ALTER TABLE " + target + " MODIFY COLUMN " + d.columns[0])
			            : ("ALTER TABLE ONLY " + target + " ALTER COLUMN " + quote(d.column_name) + " TYPE " +
			               d.column_specs[0].native_type);
		} else if (d.action == "add_constraint") {
			if (!d.columns.empty() || d.constraints.size() != 1 || !d.keys.empty() || !d.index.empty() ||
			    !d.owner.empty() || !d.new_name.empty() || !d.column_name.empty())
				throw BinderException("DDL constraint fields are invalid");
			d.sql = "ALTER TABLE " + string(mysql ? "" : "ONLY ") + target + " ADD " + d.constraints[0];
		} else if (d.action == "set_default") {
			if (d.column_specs.size() != 1 || !d.keys.empty() || !d.index.empty() || !d.owner.empty() ||
			    !d.new_name.empty() || !d.constraints.empty() || !d.key_orders.empty())
				throw BinderException("DDL default fields are invalid");
			const auto &spec = d.column_specs[0];
			if ((!d.column_name.empty() && spec.name != d.column_name) || spec.not_null || spec.primary_key ||
			    spec.unique || spec.identity || spec.default_kind.empty())
				throw BinderException("DDL default fields are invalid");
			const string col = d.column_name.empty() ? spec.name : d.column_name;
			d.sql = "ALTER TABLE " + string(mysql ? "" : "ONLY ") + target + " ALTER COLUMN " + quote(col) +
			        " SET DEFAULT " + DefaultLiteralSQL(spec.default_kind, spec.default_value, mysql);
		} else if (d.action == "create_schema") {
			if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() || !d.owner.empty() ||
			    !d.new_name.empty() || !d.column_name.empty() || d.name != d.schema)
				throw BinderException("DDL create schema options are invalid");
			d.sql = "CREATE SCHEMA " + string(conditional ? "IF NOT EXISTS " : "") + quote(d.name);
		} else if (d.action == "drop_schema") {
			if (!d.columns.empty() || !d.keys.empty() || !d.index.empty() || !d.owner.empty() ||
			    !d.new_name.empty() || !d.column_name.empty() || d.name != d.schema)
				throw BinderException("DDL drop schema options are invalid");
			d.sql = "DROP SCHEMA " + string(conditional ? "IF EXISTS " : "") + quote(d.name) + (mysql ? "" : " RESTRICT");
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
