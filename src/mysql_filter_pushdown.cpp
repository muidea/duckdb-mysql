#include "mysql_filter_pushdown.hpp"
#include "mysql_utils.hpp"
#include "duckdb/planner/filter/optional_filter.hpp"
#include "duckdb/planner/filter/in_filter.hpp"

namespace duckdb {

bool MySQLFilterPushdown::TryCreateExpression(const string &column_name, vector<unique_ptr<TableFilter>> &filters,
                                               const string &op, string &out) {
	vector<string> filter_entries;
	for (auto &filter : filters) {
		string new_filter;
		if (!TryTransformFilter(column_name, *filter, new_filter)) {
			out.clear();
			return false;
		}
		if (new_filter.empty()) {
			if (op == "OR") {
				// Dropping one branch of an OR would falsely discard rows matching the omitted branch.
				out.clear();
				return false;
			}
			continue;
		}
		filter_entries.push_back(std::move(new_filter));
	}
	if (filter_entries.empty()) {
		out.clear();
		return true;
	}
	out = "(" + StringUtil::Join(filter_entries, " " + op + " ") + ")";
	return true;
}

string MySQLFilterPushdown::TransformComparison(ExpressionType type) {
	switch (type) {
	case ExpressionType::COMPARE_EQUAL:
		return "=";
	case ExpressionType::COMPARE_NOTEQUAL:
		return "!=";
	case ExpressionType::COMPARE_LESSTHAN:
		return "<";
	case ExpressionType::COMPARE_GREATERTHAN:
		return ">";
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return "<=";
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return ">=";
	default:
		throw NotImplementedException("Unsupported expression type");
	}
}

bool MySQLFilterPushdown::TryTransformFilter(const string &column_name, TableFilter &filter, string &out) {
	switch (filter.filter_type) {
	case TableFilterType::IS_NULL:
		out = column_name + " IS NULL";
		return true;
	case TableFilterType::IS_NOT_NULL:
		out = column_name + " IS NOT NULL";
		return true;
	case TableFilterType::CONJUNCTION_AND: {
		auto &conjunction_filter = filter.Cast<ConjunctionAndFilter>();
		return TryCreateExpression(column_name, conjunction_filter.child_filters, "AND", out);
	}
	case TableFilterType::CONJUNCTION_OR: {
		auto &conjunction_filter = filter.Cast<ConjunctionOrFilter>();
		return TryCreateExpression(column_name, conjunction_filter.child_filters, "OR", out);
	}
	case TableFilterType::CONSTANT_COMPARISON: {
		auto &constant_filter = filter.Cast<ConstantFilter>();
		string constant_string;
		if (!MySQLUtils::TryTransformConstant(constant_filter.constant, constant_string)) {
			out.clear();
			return false;
		}
		auto operator_string = TransformComparison(constant_filter.comparison_type);
		out = StringUtil::Format("%s %s %s", column_name, operator_string, constant_string);
		return true;
	}
	case TableFilterType::OPTIONAL_FILTER: {
		auto &optional_filter = filter.Cast<OptionalFilter>();
		if (!optional_filter.child_filter) {
			out.clear();
			return true;
		}
		if (!TryTransformFilter(column_name, *optional_filter.child_filter, out)) {
			// Optional pushdown hints (such as TopN dynamic filters) may be safely omitted.
			out.clear();
		}
		return true;
	}
	case TableFilterType::DYNAMIC_FILTER: {
		out.clear();
		return true;
	}
	case TableFilterType::IN_FILTER: {
		auto &in_filter = filter.Cast<InFilter>();
		if (in_filter.values.empty()) {
			out.clear();
			return false;
		}
		string in_list;
		for (auto &val : in_filter.values) {
			string constant_string;
			if (!MySQLUtils::TryTransformConstant(val, constant_string)) {
				out.clear();
				return false;
			}
			if (!in_list.empty()) {
				in_list += ", ";
			}
			in_list += constant_string;
		}
		out = column_name + " IN (" + in_list + ")";
		return true;
	}
	default:
		out.clear();
		return false;
	}
}

string MySQLFilterPushdown::TransformFilter(string &column_name, TableFilter &filter) {
	string out;
	if (!TryTransformFilter(column_name, filter, out)) {
		return string();
	}
	return out;
}

string MySQLFilterPushdown::TransformFilters(const vector<column_t> &column_ids, optional_ptr<TableFilterSet> filters,
                                             const vector<string> &names, vector<column_t> *unpushed_columns) {
	if (!filters || filters->filters.empty()) {
		// no filters
		return string();
	}
	string result;
	for (auto &entry : filters->filters) {
		if (entry.first >= column_ids.size()) {
			if (unpushed_columns) {
				unpushed_columns->push_back(entry.first);
			}
			continue;
		}
		auto col_idx = column_ids[entry.first];
		if (col_idx == COLUMN_IDENTIFIER_ROW_ID || col_idx >= names.size()) {
			if (unpushed_columns) {
				unpushed_columns->push_back(entry.first);
			}
			continue;
		}
		auto column_name = MySQLUtils::WriteIdentifier(names[col_idx]);
		auto &filter = *entry.second;
		string new_filter;
		if (!TryTransformFilter(column_name, filter, new_filter)) {
			if (unpushed_columns) {
				unpushed_columns->push_back(entry.first);
			}
			continue;
		}
		if (new_filter.empty()) {
			continue;
		}
		if (!result.empty()) {
			result += " AND ";
		}
		result += new_filter;
	}
	return result;
}

} // namespace duckdb
