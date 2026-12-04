#include "mysql_filter_pushdown.hpp"
#include "mysql_utils.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"

namespace duckdb {

static bool TryTransformFilterExpr(const string &column_name, const Expression &expr, string &out);

static bool TryCreateConjunctionExpr(const string &column_name, const vector<unique_ptr<Expression>> &children,
                                     const string &op, string &out) {
	vector<string> parts;
	for (auto &child : children) {
		string part;
		if (!TryTransformFilterExpr(column_name, *child, part)) {
			out.clear();
			return false;
		}
		if (part.empty()) {
			if (op == "OR") {
				// Dropping one branch of an OR would falsely discard rows matching the omitted branch.
				out.clear();
				return false;
			}
			continue;
		}
		parts.push_back(std::move(part));
	}
	if (parts.empty()) {
		out.clear();
		return true;
	}
	out = "(" + StringUtil::Join(parts, " " + op + " ") + ")";
	return true;
}

static bool IsDirectColumnRef(const Expression &expr) {
	return expr.GetExpressionClass() == ExpressionClass::BOUND_REF ||
	       expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
}

static bool TryTransformFilterExpr(const string &column_name, const Expression &expr, string &out) {
	if (BoundComparisonExpression::IsComparison(expr)) {
		auto &cmp = expr.Cast<BoundFunctionExpression>();
		auto cmp_type = cmp.GetExpressionType();
		auto &left = BoundComparisonExpression::Left(cmp);
		auto &right = BoundComparisonExpression::Right(cmp);
		const Value *constant = nullptr;
		if (IsDirectColumnRef(left) && right.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			constant = &right.Cast<BoundConstantExpression>().GetValue();
		} else if (left.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT && IsDirectColumnRef(right)) {
			constant = &left.Cast<BoundConstantExpression>().GetValue();
			cmp_type = FlipComparisonExpression(cmp_type);
		} else {
			out.clear();
			return false;
		}
		if (cmp_type != ExpressionType::COMPARE_EQUAL && cmp_type != ExpressionType::COMPARE_NOTEQUAL &&
		    cmp_type != ExpressionType::COMPARE_LESSTHAN && cmp_type != ExpressionType::COMPARE_GREATERTHAN &&
		    cmp_type != ExpressionType::COMPARE_LESSTHANOREQUALTO &&
		    cmp_type != ExpressionType::COMPARE_GREATERTHANOREQUALTO) {
			out.clear();
			return false;
		}
		string constant_string;
		if (!MySQLUtils::TryTransformConstant(*constant, constant_string)) {
			out.clear();
			return false;
		}
		auto operator_string = MySQLFilterPushdown::TransformComparison(cmp_type);
		out = StringUtil::Format("%s %s %s", column_name, operator_string, constant_string);
		return true;
	}
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_CONJUNCTION: {
		auto &conj = expr.Cast<BoundConjunctionExpression>();
		auto op = conj.GetExpressionType() == ExpressionType::CONJUNCTION_AND ? "AND" : "OR";
		return TryCreateConjunctionExpr(column_name, conj.GetChildren(), op, out);
	}
	case ExpressionClass::BOUND_OPERATOR: {
		auto &op = expr.Cast<BoundOperatorExpression>();
		auto &children = op.GetChildren();
		if (children.empty() || !IsDirectColumnRef(*children[0])) {
			out.clear();
			return false;
		}
		switch (op.GetExpressionType()) {
		case ExpressionType::OPERATOR_IS_NULL:
			out = column_name + " IS NULL";
			return true;
		case ExpressionType::OPERATOR_IS_NOT_NULL:
			out = column_name + " IS NOT NULL";
			return true;
		case ExpressionType::COMPARE_IN: {
			if (children.size() <= 1) {
				out.clear();
				return false;
			}
			string in_list;
			for (idx_t i = 1; i < children.size(); i++) {
				if (children[i]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
					out.clear();
					return false;
				}
				string constant_string;
				if (!MySQLUtils::TryTransformConstant(children[i]->Cast<BoundConstantExpression>().GetValue(),
				                                      constant_string)) {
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
	case ExpressionClass::BOUND_FUNCTION: {
		auto &func = expr.Cast<BoundFunctionExpression>();
		if (func.Function().GetName() == OptionalFilterScalarFun::NAME && func.BindInfo()) {
			auto &data = func.BindInfo()->Cast<OptionalFilterFunctionData>();
			if (!data.child_filter_expr) {
				out.clear();
				return true;
			}
			if (!TryTransformFilterExpr(column_name, *data.child_filter_expr, out)) {
				// Optional pushdown hints (such as TopN dynamic filters) may be safely omitted.
				out.clear();
			}
			return true;
		}
		if (func.Function().GetName() == SelectivityOptionalFilterScalarFun::NAME && func.BindInfo()) {
			auto &data = func.BindInfo()->Cast<SelectivityOptionalFilterFunctionData>();
			if (!data.child_filter_expr) {
				out.clear();
				return true;
			}
			if (!TryTransformFilterExpr(column_name, *data.child_filter_expr, out)) {
				out.clear();
			}
			return true;
		}
		if (func.Function().GetName() == DynamicFilterScalarFun::NAME) {
			out.clear();
			return true;
		}
		out.clear();
		return false;
	}
	default:
		out.clear();
		return false;
	}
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
	if (filter.filter_type == TableFilterType::EXPRESSION_FILTER) {
		auto &expr_filter = filter.Cast<ExpressionFilter>();
		if (!expr_filter.expr) {
			out.clear();
			return false;
		}
		return TryTransformFilterExpr(column_name, *expr_filter.expr, out);
	}
	out.clear();
	return false;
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
	if (!filters || !filters->HasFilters()) {
		// no filters
		return string();
	}
	string result;
	for (auto &entry : *filters) {
		auto filter_col_idx = entry.GetIndex().GetIndexUnsafe();
		if (filter_col_idx >= column_ids.size()) {
			if (unpushed_columns) {
				unpushed_columns->push_back(filter_col_idx);
			}
			continue;
		}
		auto col_idx = column_ids[filter_col_idx];
		if (col_idx == COLUMN_IDENTIFIER_ROW_ID || col_idx >= names.size()) {
			if (unpushed_columns) {
				unpushed_columns->push_back(filter_col_idx);
			}
			continue;
		}
		auto column_name = MySQLUtils::WriteIdentifier(names[col_idx]);
		auto &filter = entry.Filter();
		string new_filter;
		if (!TryTransformFilter(column_name, const_cast<TableFilter &>(filter), new_filter)) {
			if (unpushed_columns) {
				unpushed_columns->push_back(filter_col_idx);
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
