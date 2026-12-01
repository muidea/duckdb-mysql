//===----------------------------------------------------------------------===//
//                         DuckDB
//
// mysql_filter_pushdown.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/table_filter.hpp"
#include "duckdb/planner/filter/conjunction_filter.hpp"
#include "duckdb/planner/filter/constant_filter.hpp"

namespace duckdb {

class MySQLFilterPushdown {
public:
	static string TransformFilters(const vector<column_t> &column_ids, optional_ptr<TableFilterSet> filters,
	                               const vector<string> &names,
	                               vector<column_t> *unpushed_columns = nullptr);

	static string TransformFilter(string &column_name, TableFilter &filter);
	static bool TryTransformFilter(const string &column_name, TableFilter &filter, string &out);

private:
	static string TransformComparison(ExpressionType type);
	static bool TryCreateExpression(const string &column_name, vector<unique_ptr<TableFilter>> &filters,
	                                const string &op, string &out);
};

} // namespace duckdb
