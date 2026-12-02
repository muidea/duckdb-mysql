#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/execution/column_binding_resolver.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "mysql_scanner.hpp"
#include "storage/mysql_optimizer.hpp"
#include "storage/mysql_table_entry.hpp"

#include <iostream>
#include <stdexcept>

using namespace duckdb;

static void Require(bool cond, const string &msg) {
	if (!cond) {
		throw std::runtime_error(msg);
	}
}

static void VerifyPlan(LogicalOperator &op) {
	op.ResolveOperatorTypes();
	ColumnBindingResolver resolver(true);
	resolver.VisitOperator(op);
}

static AggregateFunction MakeAggFunc(const string &name, const LogicalType &arg_type, const LogicalType &ret_type) {
	vector<LogicalType> args;
	if (arg_type.IsValid()) {
		args.push_back(arg_type);
	}
	return AggregateFunction(name, args, ret_type, nullptr, nullptr, nullptr, nullptr, nullptr,
	                         FunctionNullHandling::DEFAULT_NULL_HANDLING);
}

struct TestFixture {
	DuckDB db;
	Connection con;
	unique_ptr<MySQLTableEntry> table;
	vector<string> col_names;
	vector<LogicalType> col_types;

	explicit TestFixture(bool include_agg0_col = false) : db(nullptr), con(db) {
		con.BeginTransaction();
		auto &sys_catalog = Catalog::GetSystemCatalog(*db.instance);
		auto &sys_schema = Catalog::GetSchema(*con.context, SYSTEM_CATALOG, DEFAULT_SCHEMA);

		col_names = {"id", "work_order_no", "quantity", "category_id"};
		col_types = {LogicalType::VARCHAR, LogicalType::VARCHAR, LogicalType::INTEGER, LogicalType::INTEGER};
		if (include_agg0_col) {
			col_names.push_back("_agg_0");
			col_types.push_back(LogicalType::INTEGER);
		}

		MySQLTableInfo table_info(sys_schema, "mes_aps_work_order_operation");
		for (idx_t i = 0; i < col_names.size(); i++) {
			table_info.create_info->columns.AddColumn(ColumnDefinition(col_names[i], col_types[i]));
		}
		table = make_uniq<MySQLTableEntry>(sys_catalog, sys_schema, table_info);
	}

	~TestFixture() {
		if (con.context) {
			try {
				con.Rollback();
			} catch (...) {
			}
		}
	}

	unique_ptr<LogicalGet> MakeMySQLGet(idx_t table_index, MySQLBindData *&bind_out) {
		auto bind_data = make_uniq<MySQLBindData>(*table);
		bind_data->names = col_names;
		bind_data->types = col_types;
		bind_out = bind_data.get();

		auto get = make_uniq<LogicalGet>(table_index, MySQLScanFunction(), std::move(bind_data), col_types, col_names);
		vector<ColumnIndex> cids;
		for (idx_t i = 0; i < col_types.size(); i++) {
			cids.emplace_back(i);
		}
		get->SetColumnIds(std::move(cids));
		get->ResolveOperatorTypes();
		return get;
	}
};

static unique_ptr<LogicalProjection> MakePassThroughProjection(idx_t proj_index, idx_t src_table_index,
                                                               const vector<idx_t> &col_indices,
                                                               const vector<string> &names,
                                                               const vector<LogicalType> &types,
                                                               unique_ptr<LogicalOperator> child) {
	vector<unique_ptr<Expression>> exprs;
	for (idx_t c : col_indices) {
		exprs.push_back(make_uniq<BoundColumnRefExpression>(names[c], types[c], ColumnBinding(src_table_index, c)));
	}
	auto proj = make_uniq<LogicalProjection>(proj_index, std::move(exprs));
	proj->children.push_back(std::move(child));
	proj->ResolveOperatorTypes();
	return proj;
}

static unique_ptr<LogicalOperator> MakeSingleAggSubqueryPlan(TestFixture &f, const string &agg_name, idx_t col_idx,
                                                             const LogicalType &ret_type, MySQLBindData *&bind_out) {
	auto get = f.MakeMySQLGet(0, bind_out);
	vector<idx_t> all_cols;
	for (idx_t i = 0; i < f.col_names.size(); i++) {
		all_cols.push_back(i);
	}
	auto subq_proj = MakePassThroughProjection(1, 0, all_cols, f.col_names, f.col_types, std::move(get));

	vector<unique_ptr<Expression>> aggs;
	if (agg_name == "count_star") {
		auto fn = MakeAggFunc("count_star", LogicalType::INVALID, ret_type);
		aggs.push_back(make_uniq<BoundAggregateExpression>(std::move(fn), vector<unique_ptr<Expression>> {}, nullptr,
		                                                   nullptr, AggregateType::NON_DISTINCT));
	} else {
		vector<unique_ptr<Expression>> args;
		args.push_back(make_uniq<BoundColumnRefExpression>(f.col_names[col_idx], f.col_types[col_idx],
		                                                   ColumnBinding(1, col_idx)));
		auto fn = MakeAggFunc(agg_name, f.col_types[col_idx], ret_type);
		aggs.push_back(make_uniq<BoundAggregateExpression>(std::move(fn), std::move(args), nullptr, nullptr,
		                                                   AggregateType::NON_DISTINCT));
	}

	auto aggr = make_uniq<LogicalAggregate>(2, 3, std::move(aggs));
	aggr->children.push_back(std::move(subq_proj));
	aggr->ResolveOperatorTypes();

	vector<unique_ptr<Expression>> top_exprs;
	top_exprs.push_back(make_uniq<BoundColumnRefExpression>(agg_name, ret_type, ColumnBinding(3, 0)));
	auto top_proj = make_uniq<LogicalProjection>(4, std::move(top_exprs));
	top_proj->children.push_back(std::move(aggr));
	top_proj->ResolveOperatorTypes();
	return std::move(top_proj);
}

int main() {
	TestFixture f;

	// Case 1: LogicalProjection -> LogicalAggregate(SUM(quantity)) -> LogicalProjection -> LogicalGet
	{
		MySQLBindData *bind_data = nullptr;
		auto plan = MakeSingleAggSubqueryPlan(f, "sum", 2, LogicalType::HUGEINT, bind_data);
		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(bind_data->has_aggregate_pushdown, "Case 1 expected aggregate pushdown");
		Require(bind_data->aggregate_select_list == "SUM(`quantity`) AS `_agg_0`",
		        "Case 1 unexpected select list: " + bind_data->aggregate_select_list);
		Require(plan->children.size() == 1 && plan->children[0]->type == LogicalOperatorType::LOGICAL_GET,
		        "Case 1 expected intermediate projection eliminated");
		VerifyPlan(*plan);
	}

	// Case 2: LogicalProjection -> LogicalAggregate(COUNT(id)) -> LogicalProjection -> LogicalGet
	{
		MySQLBindData *bind_data = nullptr;
		auto plan = MakeSingleAggSubqueryPlan(f, "count", 0, LogicalType::BIGINT, bind_data);
		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(bind_data->has_aggregate_pushdown, "Case 2 expected aggregate pushdown");
		Require(bind_data->aggregate_select_list == "COUNT(`id`) AS `_agg_0`",
		        "Case 2 unexpected select list: " + bind_data->aggregate_select_list);
		VerifyPlan(*plan);
	}

	// Case 3: LogicalProjection -> LogicalAggregate(COUNT(*)) -> LogicalProjection(constant 42) -> LogicalGet
	{
		MySQLBindData *bind_data = nullptr;
		auto get = f.MakeMySQLGet(0, bind_data);
		vector<unique_ptr<Expression>> const_exprs;
		const_exprs.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
		auto subq_proj = make_uniq<LogicalProjection>(1, std::move(const_exprs));
		subq_proj->children.push_back(std::move(get));
		subq_proj->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> aggs;
		auto fn = MakeAggFunc("count_star", LogicalType::INVALID, LogicalType::BIGINT);
		aggs.push_back(make_uniq<BoundAggregateExpression>(std::move(fn), vector<unique_ptr<Expression>> {}, nullptr,
		                                                   nullptr, AggregateType::NON_DISTINCT));
		auto aggr = make_uniq<LogicalAggregate>(2, 3, std::move(aggs));
		aggr->children.push_back(std::move(subq_proj));
		aggr->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> top_exprs;
		top_exprs.push_back(make_uniq<BoundColumnRefExpression>("count_star", LogicalType::BIGINT, ColumnBinding(3, 0)));
		unique_ptr<LogicalOperator> plan = make_uniq<LogicalProjection>(4, std::move(top_exprs));
		plan->children.push_back(std::move(aggr));
		plan->ResolveOperatorTypes();

		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(bind_data->has_aggregate_pushdown, "Case 3 expected aggregate pushdown");
		Require(bind_data->aggregate_select_list == "COUNT(*) AS `_agg_0`",
		        "Case 3 unexpected select list: " + bind_data->aggregate_select_list);
		VerifyPlan(*plan);
	}

	// Case 4: MIN(quantity), MAX(quantity) over intermediate projection
	{
		MySQLBindData *bind_data = nullptr;
		auto get = f.MakeMySQLGet(0, bind_data);
		auto subq_proj = MakePassThroughProjection(1, 0, {2}, f.col_names, f.col_types, std::move(get));

		vector<unique_ptr<Expression>> aggs;
		for (const string &agg_name : {string("min"), string("max")}) {
			vector<unique_ptr<Expression>> args;
			args.push_back(
			    make_uniq<BoundColumnRefExpression>("quantity", LogicalType::INTEGER, ColumnBinding(1, 0)));
			auto fn = MakeAggFunc(agg_name, LogicalType::INTEGER, LogicalType::INTEGER);
			aggs.push_back(make_uniq<BoundAggregateExpression>(std::move(fn), std::move(args), nullptr, nullptr,
			                                                   AggregateType::NON_DISTINCT));
		}
		auto aggr = make_uniq<LogicalAggregate>(2, 3, std::move(aggs));
		aggr->children.push_back(std::move(subq_proj));
		aggr->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> top_exprs;
		top_exprs.push_back(
		    make_uniq<BoundColumnRefExpression>("min_q", LogicalType::INTEGER, ColumnBinding(3, 0)));
		top_exprs.push_back(
		    make_uniq<BoundColumnRefExpression>("max_q", LogicalType::INTEGER, ColumnBinding(3, 1)));
		unique_ptr<LogicalOperator> plan = make_uniq<LogicalProjection>(4, std::move(top_exprs));
		plan->children.push_back(std::move(aggr));
		plan->ResolveOperatorTypes();

		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(bind_data->has_aggregate_pushdown, "Case 4 expected aggregate pushdown");
		Require(bind_data->aggregate_select_list == "MIN(`quantity`) AS `_agg_0`, MAX(`quantity`) AS `_agg_1`",
		        "Case 4 unexpected select list: " + bind_data->aggregate_select_list);
		VerifyPlan(*plan);
	}

	// Case 5: AVG(quantity) over intermediate projection
	{
		MySQLBindData *bind_data = nullptr;
		auto plan = MakeSingleAggSubqueryPlan(f, "avg", 2, LogicalType::DOUBLE, bind_data);
		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(bind_data->has_aggregate_pushdown, "Case 5 expected aggregate pushdown");
		Require(bind_data->aggregate_select_list == "CAST(AVG(`quantity`) AS DOUBLE) AS `_agg_0`",
		        "Case 5 unexpected select list: " + bind_data->aggregate_select_list);
		VerifyPlan(*plan);
	}

	// Case 6: Two-layer intermediate LogicalProjection -> LogicalProjection -> LogicalGet with GROUP BY
	{
		MySQLBindData *bind_data = nullptr;
		auto get = f.MakeMySQLGet(0, bind_data);
		auto inner_proj = MakePassThroughProjection(1, 0, {2, 3}, f.col_names, f.col_types, std::move(get));
		// outer_proj reverses order: [0]=category_id (from [1.1]), [1]=quantity (from [1.0])
		vector<unique_ptr<Expression>> outer_exprs;
		outer_exprs.push_back(
		    make_uniq<BoundColumnRefExpression>("category_id", LogicalType::INTEGER, ColumnBinding(1, 1)));
		outer_exprs.push_back(
		    make_uniq<BoundColumnRefExpression>("quantity", LogicalType::INTEGER, ColumnBinding(1, 0)));
		auto outer_proj = make_uniq<LogicalProjection>(2, std::move(outer_exprs));
		outer_proj->children.push_back(std::move(inner_proj));
		outer_proj->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> aggs;
		vector<unique_ptr<Expression>> args;
		args.push_back(make_uniq<BoundColumnRefExpression>("quantity", LogicalType::INTEGER, ColumnBinding(2, 1)));
		aggs.push_back(make_uniq<BoundAggregateExpression>(
		    MakeAggFunc("sum", LogicalType::INTEGER, LogicalType::HUGEINT), std::move(args), nullptr, nullptr,
		    AggregateType::NON_DISTINCT));
		auto aggr = make_uniq<LogicalAggregate>(3, 4, std::move(aggs));
		aggr->groups.push_back(
		    make_uniq<BoundColumnRefExpression>("category_id", LogicalType::INTEGER, ColumnBinding(2, 0)));
		aggr->children.push_back(std::move(outer_proj));
		aggr->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> top_exprs;
		top_exprs.push_back(
		    make_uniq<BoundColumnRefExpression>("category_id", LogicalType::INTEGER, ColumnBinding(3, 0)));
		top_exprs.push_back(
		    make_uniq<BoundColumnRefExpression>("sum_q", LogicalType::HUGEINT, ColumnBinding(4, 0)));
		unique_ptr<LogicalOperator> plan = make_uniq<LogicalProjection>(5, std::move(top_exprs));
		plan->children.push_back(std::move(aggr));
		plan->ResolveOperatorTypes();

		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(bind_data->has_aggregate_pushdown, "Case 6 expected aggregate pushdown");
		Require(plan->children[0]->type == LogicalOperatorType::LOGICAL_GET,
		        "Case 6 expected both intermediate projections eliminated");
		VerifyPlan(*plan);
	}

	// Case 7: LogicalComparisonJoin directly above LogicalAggregate -> LogicalProjection -> LogicalGet
	{
		MySQLBindData *bind_data = nullptr;
		auto get = f.MakeMySQLGet(0, bind_data);
		auto subq_proj = MakePassThroughProjection(1, 0, {3, 2}, f.col_names, f.col_types, std::move(get));

		vector<unique_ptr<Expression>> aggs;
		vector<unique_ptr<Expression>> args;
		args.push_back(make_uniq<BoundColumnRefExpression>("quantity", LogicalType::INTEGER, ColumnBinding(1, 1)));
		aggs.push_back(make_uniq<BoundAggregateExpression>(
		    MakeAggFunc("sum", LogicalType::INTEGER, LogicalType::HUGEINT), std::move(args), nullptr, nullptr,
		    AggregateType::NON_DISTINCT));
		auto aggr = make_uniq<LogicalAggregate>(2, 3, std::move(aggs));
		aggr->groups.push_back(
		    make_uniq<BoundColumnRefExpression>("category_id", LogicalType::INTEGER, ColumnBinding(1, 0)));
		aggr->children.push_back(std::move(subq_proj));
		aggr->ResolveOperatorTypes();

		auto rhs_dummy = make_uniq<LogicalDummyScan>(10);
		vector<unique_ptr<Expression>> rhs_exprs;
		rhs_exprs.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(1)));
		auto rhs_proj = make_uniq<LogicalProjection>(11, std::move(rhs_exprs));
		rhs_proj->children.push_back(std::move(rhs_dummy));
		rhs_proj->ResolveOperatorTypes();

		auto join = make_uniq<LogicalComparisonJoin>(JoinType::INNER);
		JoinCondition cond;
		cond.left = make_uniq<BoundColumnRefExpression>("category_id", LogicalType::INTEGER, ColumnBinding(2, 0));
		cond.right = make_uniq<BoundColumnRefExpression>("cat", LogicalType::INTEGER, ColumnBinding(11, 0));
		cond.comparison = ExpressionType::COMPARE_EQUAL;
		join->conditions.push_back(std::move(cond));
		join->children.push_back(std::move(aggr));
		join->children.push_back(std::move(rhs_proj));
		join->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> top_exprs;
		top_exprs.push_back(
		    make_uniq<BoundColumnRefExpression>("sum_q", LogicalType::HUGEINT, ColumnBinding(3, 0)));
		unique_ptr<LogicalOperator> plan = make_uniq<LogicalProjection>(12, std::move(top_exprs));
		plan->children.push_back(std::move(join));
		plan->ResolveOperatorTypes();

		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(bind_data->has_aggregate_pushdown, "Case 7 expected aggregate pushdown");
		VerifyPlan(*plan);
	}

	// Case 8: LogicalOrder with non-empty projection_map directly above LogicalAggregate -> LogicalProjection -> LogicalGet
	{
		MySQLBindData *bind_data = nullptr;
		auto get = f.MakeMySQLGet(0, bind_data);
		auto subq_proj = MakePassThroughProjection(1, 0, {3, 2}, f.col_names, f.col_types, std::move(get));

		vector<unique_ptr<Expression>> aggs;
		vector<unique_ptr<Expression>> args;
		args.push_back(make_uniq<BoundColumnRefExpression>("quantity", LogicalType::INTEGER, ColumnBinding(1, 1)));
		aggs.push_back(make_uniq<BoundAggregateExpression>(
		    MakeAggFunc("sum", LogicalType::INTEGER, LogicalType::HUGEINT), std::move(args), nullptr, nullptr,
		    AggregateType::NON_DISTINCT));
		auto aggr = make_uniq<LogicalAggregate>(2, 3, std::move(aggs));
		aggr->groups.push_back(
		    make_uniq<BoundColumnRefExpression>("category_id", LogicalType::INTEGER, ColumnBinding(1, 0)));
		aggr->children.push_back(std::move(subq_proj));
		aggr->ResolveOperatorTypes();

		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>("category_id", LogicalType::INTEGER,
		                                                        ColumnBinding(2, 0)));
		auto order = make_uniq<LogicalOrder>(std::move(orders));
		order->projection_map = {1}; // Keep only _agg_0, drop category_id
		order->children.push_back(std::move(aggr));
		order->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(order);
		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(bind_data->has_aggregate_pushdown, "Case 8 expected aggregate pushdown");
		Require(plan->type == LogicalOperatorType::LOGICAL_ORDER_BY,
		        "Case 8 expected LogicalOrder with projection_map retained above aggregate pushdown");
		auto &pushed_get = plan->children[0]->Cast<LogicalGet>();
		Require(pushed_get.GetColumnIds().size() == 2,
		        "Case 8 expected LogicalGet to keep both group and aggregate columns");
		VerifyPlan(*plan);
	}

	// Case 9: Real BoundCastExpression (quantity::DECIMAL(18,6)) inside intermediate projection -> NOT pushed down
	{
		MySQLBindData *bind_data = nullptr;
		auto get = f.MakeMySQLGet(0, bind_data);
		vector<unique_ptr<Expression>> cast_exprs;
		auto col_ref = make_uniq<BoundColumnRefExpression>("quantity", LogicalType::INTEGER, ColumnBinding(0, 2));
		cast_exprs.push_back(
		    BoundCastExpression::AddDefaultCastToType(std::move(col_ref), LogicalType::DECIMAL(18, 6)));
		auto subq_proj = make_uniq<LogicalProjection>(1, std::move(cast_exprs));
		subq_proj->children.push_back(std::move(get));
		subq_proj->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> aggs;
		vector<unique_ptr<Expression>> args;
		args.push_back(
		    make_uniq<BoundColumnRefExpression>("quantity", LogicalType::DECIMAL(18, 6), ColumnBinding(1, 0)));
		aggs.push_back(make_uniq<BoundAggregateExpression>(
		    MakeAggFunc("sum", LogicalType::DECIMAL(18, 6), LogicalType::DECIMAL(38, 6)), std::move(args), nullptr,
		    nullptr, AggregateType::NON_DISTINCT));
		auto aggr = make_uniq<LogicalAggregate>(2, 3, std::move(aggs));
		aggr->children.push_back(std::move(subq_proj));
		aggr->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> top_exprs;
		top_exprs.push_back(
		    make_uniq<BoundColumnRefExpression>("sum_q", LogicalType::DECIMAL(38, 6), ColumnBinding(3, 0)));
		unique_ptr<LogicalOperator> plan = make_uniq<LogicalProjection>(4, std::move(top_exprs));
		plan->children.push_back(std::move(aggr));
		plan->ResolveOperatorTypes();

		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(!bind_data->has_aggregate_pushdown, "Case 9 expected cast subquery NOT pushed down");
		VerifyPlan(*plan);
	}

	// Case 10: Throwing expression (VARCHAR -> INTEGER cast) in intermediate projection under COUNT(*) -> NOT pushed down
	{
		MySQLBindData *bind_data = nullptr;
		auto get = f.MakeMySQLGet(0, bind_data);
		vector<unique_ptr<Expression>> proj_exprs;
		auto id_ref = make_uniq<BoundColumnRefExpression>("id", LogicalType::VARCHAR, ColumnBinding(0, 0));
		auto throwing_cast = BoundCastExpression::AddDefaultCastToType(std::move(id_ref), LogicalType::INTEGER);
		Require(throwing_cast->CanThrow(), "Case 10 expected throwing cast expression");
		proj_exprs.push_back(std::move(throwing_cast));
		auto subq_proj = make_uniq<LogicalProjection>(1, std::move(proj_exprs));
		subq_proj->children.push_back(std::move(get));
		subq_proj->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> aggs;
		aggs.push_back(make_uniq<BoundAggregateExpression>(
		    MakeAggFunc("count_star", LogicalType::INVALID, LogicalType::BIGINT), vector<unique_ptr<Expression>> {},
		    nullptr, nullptr, AggregateType::NON_DISTINCT));
		auto aggr = make_uniq<LogicalAggregate>(2, 3, std::move(aggs));
		aggr->children.push_back(std::move(subq_proj));
		aggr->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> top_exprs;
		top_exprs.push_back(make_uniq<BoundColumnRefExpression>("cnt", LogicalType::BIGINT, ColumnBinding(3, 0)));
		unique_ptr<LogicalOperator> plan = make_uniq<LogicalProjection>(4, std::move(top_exprs));
		plan->children.push_back(std::move(aggr));
		plan->ResolveOperatorTypes();

		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(!bind_data->has_aggregate_pushdown,
		        "Case 10 expected throwing intermediate projection NOT pushed down");
		VerifyPlan(*plan);
	}

	TestFixture f_coll(true);

	// Case 11: Group column literally named '_agg_0' + COUNT(*) -> aggregate alias avoids collision ('_agg_1')
	{
		MySQLBindData *bind_data = nullptr;
		auto get = f_coll.MakeMySQLGet(0, bind_data);
		auto subq_proj =
		    MakePassThroughProjection(1, 0, {4}, f_coll.col_names, f_coll.col_types, std::move(get));

		vector<unique_ptr<Expression>> aggs;
		aggs.push_back(make_uniq<BoundAggregateExpression>(
		    MakeAggFunc("count_star", LogicalType::INVALID, LogicalType::BIGINT), vector<unique_ptr<Expression>> {},
		    nullptr, nullptr, AggregateType::NON_DISTINCT));
		auto aggr = make_uniq<LogicalAggregate>(2, 3, std::move(aggs));
		aggr->groups.push_back(
		    make_uniq<BoundColumnRefExpression>("_agg_0", LogicalType::INTEGER, ColumnBinding(1, 0)));
		aggr->children.push_back(std::move(subq_proj));
		aggr->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> top_exprs;
		top_exprs.push_back(
		    make_uniq<BoundColumnRefExpression>("_agg_0", LogicalType::INTEGER, ColumnBinding(2, 0)));
		top_exprs.push_back(make_uniq<BoundColumnRefExpression>("cnt", LogicalType::BIGINT, ColumnBinding(3, 0)));
		unique_ptr<LogicalOperator> plan = make_uniq<LogicalProjection>(4, std::move(top_exprs));
		plan->children.push_back(std::move(aggr));
		plan->ResolveOperatorTypes();

		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(bind_data->has_aggregate_pushdown, "Case 11 expected aggregate pushdown");
		Require(bind_data->aggregate_select_list == "`_agg_0`, COUNT(*) AS `_agg_1`",
		        "Case 11 expected collision-free alias _agg_1, got: " + bind_data->aggregate_select_list);
		VerifyPlan(*plan);
	}

	// Case 12: Non-grouped physical column literally named '_agg_0' on the table -> aggregate alias skips '_agg_0' ('_agg_1')
	{
		MySQLBindData *bind_data = nullptr;
		auto get = f_coll.MakeMySQLGet(0, bind_data);
		auto subq_proj =
		    MakePassThroughProjection(1, 0, {3}, f_coll.col_names, f_coll.col_types, std::move(get));

		vector<unique_ptr<Expression>> aggs;
		aggs.push_back(make_uniq<BoundAggregateExpression>(
		    MakeAggFunc("count_star", LogicalType::INVALID, LogicalType::BIGINT), vector<unique_ptr<Expression>> {},
		    nullptr, nullptr, AggregateType::NON_DISTINCT));
		auto aggr = make_uniq<LogicalAggregate>(2, 3, std::move(aggs));
		aggr->groups.push_back(
		    make_uniq<BoundColumnRefExpression>("category_id", LogicalType::INTEGER, ColumnBinding(1, 0)));
		aggr->children.push_back(std::move(subq_proj));
		aggr->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> top_exprs;
		top_exprs.push_back(
		    make_uniq<BoundColumnRefExpression>("category_id", LogicalType::INTEGER, ColumnBinding(2, 0)));
		top_exprs.push_back(make_uniq<BoundColumnRefExpression>("cnt", LogicalType::BIGINT, ColumnBinding(3, 0)));
		unique_ptr<LogicalOperator> plan = make_uniq<LogicalProjection>(4, std::move(top_exprs));
		plan->children.push_back(std::move(aggr));
		plan->ResolveOperatorTypes();

		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(bind_data->has_aggregate_pushdown, "Case 12 expected aggregate pushdown");
		Require(bind_data->aggregate_select_list == "`category_id`, COUNT(*) AS `_agg_1`",
		        "Case 12 expected collision-free alias _agg_1, got: " + bind_data->aggregate_select_list);
		VerifyPlan(*plan);
	}

	// Case 13: Root operator itself is LogicalAggregate -> pushed down and root becomes LogicalGet
	{
		MySQLBindData *bind_data = nullptr;
		auto get = f.MakeMySQLGet(0, bind_data);
		auto subq_proj = MakePassThroughProjection(1, 0, {2}, f.col_names, f.col_types, std::move(get));

		vector<unique_ptr<Expression>> aggs;
		vector<unique_ptr<Expression>> args;
		args.push_back(make_uniq<BoundColumnRefExpression>("quantity", LogicalType::INTEGER, ColumnBinding(1, 0)));
		aggs.push_back(make_uniq<BoundAggregateExpression>(
		    MakeAggFunc("sum", LogicalType::INTEGER, LogicalType::HUGEINT), std::move(args), nullptr, nullptr,
		    AggregateType::NON_DISTINCT));
		auto aggr = make_uniq<LogicalAggregate>(2, 3, std::move(aggs));
		aggr->children.push_back(std::move(subq_proj));
		aggr->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(aggr);
		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(bind_data->has_aggregate_pushdown, "Case 13 expected aggregate pushdown");
		Require(plan->type == LogicalOperatorType::LOGICAL_GET,
		        "Case 13 expected root operator to become LogicalGet");
		Require(bind_data->aggregate_select_list == "SUM(`quantity`) AS `_agg_0`",
		        "Case 13 unexpected select list: " + bind_data->aggregate_select_list);
		VerifyPlan(*plan);
	}

	// Case 14: Unpushable ExpressionFilter in get->table_filters -> returns false and leaves bind_data clean
	{
		MySQLBindData *bind_data = nullptr;
		auto get = f.MakeMySQLGet(0, bind_data);
		get->table_filters.filters[0] =
		    make_uniq<ExpressionFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		auto subq_proj = MakePassThroughProjection(1, 0, {3, 2}, f.col_names, f.col_types, std::move(get));

		vector<unique_ptr<Expression>> aggs;
		vector<unique_ptr<Expression>> args;
		args.push_back(make_uniq<BoundColumnRefExpression>("quantity", LogicalType::INTEGER, ColumnBinding(1, 1)));
		aggs.push_back(make_uniq<BoundAggregateExpression>(
		    MakeAggFunc("sum", LogicalType::INTEGER, LogicalType::HUGEINT), std::move(args), nullptr, nullptr,
		    AggregateType::NON_DISTINCT));
		auto aggr = make_uniq<LogicalAggregate>(2, 3, std::move(aggs));
		aggr->groups.push_back(
		    make_uniq<BoundColumnRefExpression>("category_id", LogicalType::INTEGER, ColumnBinding(1, 0)));
		aggr->children.push_back(std::move(subq_proj));
		aggr->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> top_exprs;
		top_exprs.push_back(
		    make_uniq<BoundColumnRefExpression>("category_id", LogicalType::INTEGER, ColumnBinding(2, 0)));
		top_exprs.push_back(make_uniq<BoundColumnRefExpression>("sum_q", LogicalType::HUGEINT, ColumnBinding(3, 0)));
		unique_ptr<LogicalOperator> plan = make_uniq<LogicalProjection>(4, std::move(top_exprs));
		plan->children.push_back(std::move(aggr));
		plan->ResolveOperatorTypes();

		MySQLOptimizer::OptimizeAggregatesWithoutCostModel(plan);
		Require(!bind_data->has_aggregate_pushdown,
		        "Case 14 expected unpushable ExpressionFilter to reject pushdown");
		Require(bind_data->aggregate_select_list.empty(), "Case 14 expected clean aggregate_select_list");
		Require(bind_data->group_by_clause.empty(), "Case 14 expected clean group_by_clause");
		Require(bind_data->aggregate_where_clause.empty(), "Case 14 expected clean aggregate_where_clause");
		VerifyPlan(*plan);
	}

	std::cout << "ALL 14 MYSQL AGGREGATE PUSHDOWN OPTIMIZER TESTS PASSED" << std::endl;
	return 0;
}
