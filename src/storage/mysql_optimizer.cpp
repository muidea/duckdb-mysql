#include "storage/mysql_optimizer.hpp"
#include "storage/mysql_catalog.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "mysql_filter_pushdown.hpp"
#include "mysql_scanner.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "storage/federation/cost_model.hpp"

namespace duckdb {

struct MySQLOperators {
	reference_map_t<MySQLCatalog, vector<reference<LogicalGet>>> scans;
};

void GatherMySQLScans(LogicalOperator &op, MySQLOperators &result) {
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = op.Cast<LogicalGet>();
		auto &table_scan = get.function;
		if (MySQLCatalog::IsMySQLScan(table_scan.GetName().GetIdentifierName())) {
			auto &bind_data = get.bind_data->Cast<MySQLBindData>();
			auto &catalog = bind_data.table.ParentCatalog().Cast<MySQLCatalog>();
			result.scans[catalog].push_back(get);
		}
		if (MySQLCatalog::IsMySQLQuery(table_scan.GetName().GetIdentifierName())) {
			auto &bind_data = get.bind_data->Cast<MySQLQueryBindData>();
			auto &catalog = bind_data.catalog.Cast<MySQLCatalog>();
			result.scans[catalog].push_back(get);
		}
	}
	for (auto &child : op.children) {
		GatherMySQLScans(*child, result);
	}
}

static bool TraceColumnToGet(Expression &expr, LogicalOperator &child, LogicalGet &get, MySQLBindData &bind_data,
                             string &out) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return false;
	}
	auto &col_ref = expr.Cast<BoundColumnRefExpression>();
	if (col_ref.Depth() > 0) {
		return false;
	}
	auto binding = col_ref.Binding();

	reference<LogicalOperator> current = child;
	while (current.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto &proj = current.get().Cast<LogicalProjection>();
		if (binding.table_index != proj.table_index) {
			break;
		}
		if (current.get().children.empty() || binding.column_index.GetIndexUnsafe() >= proj.expressions.size()) {
			return false;
		}
		auto &proj_expr = *proj.expressions[binding.column_index.GetIndexUnsafe()];
		if (proj_expr.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return false;
		}
		auto &inner_ref = proj_expr.Cast<BoundColumnRefExpression>();
		if (inner_ref.Depth() > 0) {
			return false;
		}
		binding = inner_ref.Binding();
		current = *current.get().children[0];
	}

	if (binding.table_index != get.table_index) {
		return false;
	}
	auto &column_ids = get.GetColumnIds();
	if (binding.column_index.GetIndexUnsafe() >= column_ids.size()) {
		return false;
	}
	auto &col_index = column_ids[binding.column_index.GetIndexUnsafe()];
	if (col_index.IsVirtualColumn() || col_index.IsRowIdColumn()) {
		return false;
	}

	if (bind_data.has_aggregate_pushdown) {
		auto agg_idx = col_index.GetPrimaryIndex();
		if (agg_idx >= get.names.size()) {
			return false;
		}
		out = MySQLUtils::WriteIdentifier(get.names[agg_idx].GetIdentifierName());
		return true;
	}

	auto actual_col_idx = col_index.GetPrimaryIndex();
	if (actual_col_idx >= bind_data.names.size()) {
		return false;
	}
	out = MySQLUtils::WriteIdentifier(bind_data.names[actual_col_idx]);
	return true;
}

static bool TryBuildOrderByClause(vector<BoundOrderByNode> &orders, LogicalOperator &child, LogicalGet &get,
                                  MySQLBindData &bind_data, string &out) {
	vector<string> fragments;
	for (auto &order : orders) {
		if (order.expression && order.expression->GetReturnType().id() == LogicalTypeId::VARCHAR) {
			// Preserve PostgreSQL/DuckDB binary/codepoint string ordering over MySQL collation.
			return false;
		}
		string col_name;
		if (!TraceColumnToGet(*order.expression, child, get, bind_data, col_name)) {
			return false;
		}

		OrderType direction = order.type;
		OrderByNullType null_order = order.null_order;

		if (direction == OrderType::ORDER_DEFAULT) {
			direction = OrderType::ASCENDING;
		}
		if (null_order == OrderByNullType::ORDER_DEFAULT) {
			null_order =
			    (direction == OrderType::ASCENDING) ? OrderByNullType::NULLS_LAST : OrderByNullType::NULLS_FIRST;
		}

		if (direction == OrderType::ASCENDING) {
			if (null_order == OrderByNullType::NULLS_FIRST) {
				fragments.push_back(col_name + " ASC");
			} else {
				fragments.push_back(col_name + " IS NULL, " + col_name + " ASC");
			}
		} else {
			if (null_order == OrderByNullType::NULLS_FIRST) {
				fragments.push_back(col_name + " IS NOT NULL, " + col_name + " DESC");
			} else {
				fragments.push_back(col_name + " DESC");
			}
		}
	}
	out = " ORDER BY " + StringUtil::Join(fragments, ", ");
	return true;
}

static bool FindMySQLGet(LogicalOperator &start, LogicalGet *&get_out, MySQLBindData *&bind_out) {
	reference<LogicalOperator> current = start;
	while (current.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		if (current.get().children.empty()) {
			return false;
		}
		current = *current.get().children[0];
	}
	if (current.get().type != LogicalOperatorType::LOGICAL_GET) {
		return false;
	}
	auto &get = current.get().Cast<LogicalGet>();
	if (!MySQLCatalog::IsMySQLScan(get.function.GetName().GetIdentifierName())) {
		return false;
	}
	get_out = &get;
	bind_out = &get.bind_data->Cast<MySQLBindData>();
	return true;
}

static const unordered_set<string> PUSHABLE_AGGREGATES = {"count_star", "count", "sum", "avg", "min", "max"};

static bool HasSafeIntermediateProjections(LogicalOperator &start) {
	reference<LogicalOperator> current = start;
	while (current.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		if (current.get().children.empty()) {
			return false;
		}
		auto &proj = current.get().Cast<LogicalProjection>();
		for (auto &expr : proj.expressions) {
			if (expr->IsVolatile() || expr->CanThrow()) {
				return false;
			}
		}
		current = *current.get().children[0];
	}
	return current.get().type == LogicalOperatorType::LOGICAL_GET;
}

static unique_ptr<LogicalOperator> ExtractMySQLGet(unique_ptr<LogicalOperator> &start) {
	unique_ptr<LogicalOperator> *current = &start;
	while ((*current)->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		D_ASSERT(!(*current)->children.empty());
		current = &(*current)->children[0];
	}
	D_ASSERT((*current)->type == LogicalOperatorType::LOGICAL_GET);
	return std::move(*current);
}

static bool CanPushAggregate(LogicalAggregate &aggr) {
	if (aggr.groups.empty() && aggr.expressions.empty()) {
		return false;
	}
	if (!aggr.grouping_sets.empty() &&
	    (aggr.grouping_sets.size() > 1 || aggr.grouping_sets[0].size() != aggr.groups.size())) {
		return false;
	}
	if (!aggr.grouping_functions.empty()) {
		return false;
	}
	for (auto &group : aggr.groups) {
		if (group->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return false;
		}
		if (group->Cast<BoundColumnRefExpression>().Depth() > 0) {
			return false;
		}
	}
	for (auto &expr : aggr.expressions) {
		if (expr->GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE) {
			return false;
		}
		auto &agg_expr = expr->Cast<BoundAggregateExpression>();
		if (agg_expr.IsDistinct()) {
			return false;
		}
		if (agg_expr.GetFilter()) {
			return false;
		}
		if (agg_expr.GetOrderBys() && !agg_expr.GetOrderBys()->orders.empty()) {
			return false;
		}
		const auto &agg_name = agg_expr.Function().GetName().GetIdentifierName();
		if (PUSHABLE_AGGREGATES.find(agg_name) == PUSHABLE_AGGREGATES.end()) {
			return false;
		}
		if (agg_name == "count_star") {
			if (!agg_expr.GetChildren().empty()) {
				return false;
			}
		} else {
			if (agg_expr.GetChildren().size() != 1) {
				return false;
			}
			if (agg_expr.GetChildren()[0]->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				return false;
			}
			if (agg_expr.GetChildren()[0]->Cast<BoundColumnRefExpression>().Depth() > 0) {
				return false;
			}
		}
	}
	return true;
}

static bool TraceBindingToMySQLColumn(ColumnBinding binding, LogicalOperator &child, LogicalGet &get,
                                      MySQLBindData &bind_data, string &col_name, LogicalType &col_type) {
	reference<LogicalOperator> current = child;
	while (current.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto &proj = current.get().Cast<LogicalProjection>();
		if (binding.table_index != proj.table_index) {
			break;
		}
		if (current.get().children.empty() || binding.column_index.GetIndexUnsafe() >= proj.expressions.size()) {
			return false;
		}
		auto &proj_expr = *proj.expressions[binding.column_index.GetIndexUnsafe()];
		if (proj_expr.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return false;
		}
		auto &inner_ref = proj_expr.Cast<BoundColumnRefExpression>();
		if (inner_ref.Depth() > 0) {
			return false;
		}
		binding = inner_ref.Binding();
		current = *current.get().children[0];
	}

	if (binding.table_index != get.table_index) {
		return false;
	}
	auto &column_ids = get.GetColumnIds();
	if (binding.column_index.GetIndexUnsafe() >= column_ids.size()) {
		return false;
	}
	auto &col_index = column_ids[binding.column_index.GetIndexUnsafe()];
	if (col_index.IsVirtualColumn() || col_index.IsRowIdColumn() || col_index.HasType()) {
		return false;
	}
	auto actual_col_idx = col_index.GetPrimaryIndex();
	if (actual_col_idx >= bind_data.names.size() || actual_col_idx >= bind_data.types.size()) {
		return false;
	}
	col_name = bind_data.names[actual_col_idx];
	col_type = bind_data.types[actual_col_idx];
	return true;
}

static bool TryPushAggregateToMySQL(LogicalAggregate &aggr, LogicalOperator &aggr_child, LogicalGet &get,
                                    MySQLBindData &bind_data) {
	if (bind_data.has_aggregate_pushdown || !bind_data.limit.empty() || !bind_data.order_by_clause.empty()) {
		return false;
	}
	if (!CanPushAggregate(aggr) || !HasSafeIntermediateProjections(aggr_child)) {
		return false;
	}

	vector<string> select_fragments;
	vector<string> group_names;
	vector<LogicalType> new_types;
	vector<Identifier> new_names;
	unordered_set<string> used_names_lower;
	for (const auto &name : bind_data.names) {
		used_names_lower.insert(StringUtil::Lower(name));
	}

	for (auto &group : aggr.groups) {
		auto &col_ref = group->Cast<BoundColumnRefExpression>();
		string col_name;
		LogicalType col_type;
		if (!TraceBindingToMySQLColumn(col_ref.Binding(), aggr_child, get, bind_data, col_name, col_type)) {
			return false;
		}
		if (col_type != col_ref.GetReturnType() || col_type.id() == LogicalTypeId::VARCHAR) {
			return false;
		}
		string quoted = MySQLUtils::WriteIdentifier(col_name);
		select_fragments.push_back(quoted);
		group_names.push_back(quoted);
		new_types.push_back(col_type);
		new_names.emplace_back(col_name);
		used_names_lower.insert(StringUtil::Lower(col_name));
	}

	idx_t agg_idx = 0;
	for (auto &expr : aggr.expressions) {
		auto &agg_expr = expr->Cast<BoundAggregateExpression>();
		string alias = "_agg_" + to_string(agg_idx++);
		while (used_names_lower.count(StringUtil::Lower(alias)) > 0) {
			alias = "_agg_" + to_string(agg_idx++);
		}
		used_names_lower.insert(StringUtil::Lower(alias));

		string fragment;
		const auto &agg_name = agg_expr.Function().GetName().GetIdentifierName();

		if (agg_name == "count_star") {
			fragment = "COUNT(*) AS " + MySQLUtils::WriteIdentifier(alias);
		} else {
			auto &child_ref = agg_expr.GetChildren()[0]->Cast<BoundColumnRefExpression>();
			string col_name;
			LogicalType col_type;
			if (!TraceBindingToMySQLColumn(child_ref.Binding(), aggr_child, get, bind_data, col_name, col_type)) {
				return false;
			}
			if (col_type != child_ref.GetReturnType()) {
				return false;
			}
			string quoted_col = MySQLUtils::WriteIdentifier(col_name);
			string func_upper;
			if (agg_name == "count") {
				func_upper = "COUNT";
			} else if (agg_name == "sum") {
				func_upper = "SUM";
			} else if (agg_name == "avg") {
				func_upper = "AVG";
			} else if (agg_name == "min") {
				func_upper = "MIN";
			} else if (agg_name == "max") {
				func_upper = "MAX";
			} else {
				return false;
			}
			if ((func_upper == "SUM" || func_upper == "AVG") && col_type.id() == LogicalTypeId::DECIMAL) {
				return false;
			}
			if ((func_upper == "MIN" || func_upper == "MAX") && col_type.id() == LogicalTypeId::VARCHAR) {
				return false;
			}
			string agg_sql = func_upper + "(" + quoted_col + ")";
			if (func_upper == "AVG") {
				agg_sql = "CAST(" + agg_sql + " AS DOUBLE)";
			}
			fragment = agg_sql + " AS " + MySQLUtils::WriteIdentifier(alias);
		}

		select_fragments.push_back(fragment);
		new_types.push_back(agg_expr.GetReturnType());
		new_names.emplace_back(alias);
	}

	if (select_fragments.empty()) {
		return false;
	}

	if (get.table_filters.HasMultiColumnFilters()) {
		return false;
	}
	string where_clause;
	if (get.table_filters.HasFilters()) {
		auto &column_ids = get.GetColumnIds();
		for (auto &entry : get.table_filters) {
			auto proj_idx = entry.GetIndex().GetIndexUnsafe();
			if (proj_idx >= column_ids.size()) {
				return false;
			}
			auto &col_index = column_ids[proj_idx];
			if (col_index.IsVirtualColumn() || col_index.IsRowIdColumn() || col_index.HasType()) {
				return false;
			}
			auto table_col_idx = col_index.GetPrimaryIndex();
			if (table_col_idx == COLUMN_IDENTIFIER_ROW_ID || table_col_idx >= bind_data.names.size()) {
				return false;
			}
			auto column_name = MySQLUtils::WriteIdentifier(bind_data.names[table_col_idx]);
			string new_filter;
			if (!MySQLFilterPushdown::TryTransformFilter(column_name, const_cast<TableFilter &>(entry.Filter()),
			                                             new_filter)) {
				return false;
			}
			if (new_filter.empty()) {
				continue;
			}
			if (!where_clause.empty()) {
				where_clause += " AND ";
			}
			where_clause += new_filter;
		}
	}

	bind_data.aggregate_select_list = StringUtil::Join(select_fragments, ", ");
	bind_data.group_by_clause =
	    group_names.empty() ? string() : (" GROUP BY " + StringUtil::Join(group_names, ", "));
	bind_data.aggregate_where_clause = std::move(where_clause);

	get.returned_types = std::move(new_types);
	get.names = std::move(new_names);
	vector<ColumnIndex> new_column_ids;
	new_column_ids.reserve(get.returned_types.size());
	for (idx_t i = 0; i < get.returned_types.size(); i++) {
		new_column_ids.push_back(ColumnIndex(i));
	}
	get.SetColumnIds(std::move(new_column_ids));
	get.projection_ids.clear();
	get.table_filters.ClearFilters();

	bind_data.has_aggregate_pushdown = true;

	return true;
}

struct AggregateRewriteInfo {
	TableIndex group_index;
	TableIndex aggregate_index;
	TableIndex scan_table_index;
	idx_t num_groups;
	idx_t num_aggregates;
};

static void ApplyAggregateBindingRewrites(LogicalOperator &plan, const vector<AggregateRewriteInfo> &rewrites) {
	if (rewrites.empty()) {
		return;
	}
	ColumnBindingReplacer replacer;
	for (const auto &info : rewrites) {
		for (idx_t g = 0; g < info.num_groups; g++) {
			replacer.replacement_bindings.emplace_back(ColumnBinding(info.group_index, ProjectionIndex(g)),
			                                           ColumnBinding(info.scan_table_index, ProjectionIndex(g)));
		}
		for (idx_t a = 0; a < info.num_aggregates; a++) {
			replacer.replacement_bindings.emplace_back(
			    ColumnBinding(info.aggregate_index, ProjectionIndex(a)),
			    ColumnBinding(info.scan_table_index, ProjectionIndex(info.num_groups + a)));
		}
	}
	replacer.VisitOperator(plan);
}

static void OptimizeAggregates(ClientContext *context, unique_ptr<LogicalOperator> &op,
                               vector<AggregateRewriteInfo> &rewrites, bool use_cost_model) {
	if (op->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		auto &aggr = op->Cast<LogicalAggregate>();
		LogicalGet *get = nullptr;
		MySQLBindData *bind_data = nullptr;
		if (!aggr.children.empty() && FindMySQLGet(*aggr.children[0], get, bind_data)) {
			bool should_push = true;
			if (use_cost_model && context) {
				auto &catalog = bind_data->table.ParentCatalog().Cast<MySQLCatalog>();
				MySQLTableStats table_stats;
				bool have_stats = catalog.GetStatsCache().GetTableStats(bind_data->table.schema.name.GetIdentifierName(),
				                                                        bind_data->table.name.GetIdentifierName(), table_stats);

				if (have_stats) {
					CachedCostConstants cached_costs;
					CostModelParameters cost_params;
					if (catalog.GetStatsCache().GetCostConstants(cached_costs) && cached_costs.loaded) {
						cost_params.cpu_cost_per_row = cached_costs.row_evaluate_cost;
						double effective_block_cost = cached_costs.io_block_read_cost;
						double bpr;
						if (catalog.GetStatsCache().GetBufferPoolHitRate(bpr) && bpr >= 0) {
							effective_block_cost = (bpr * cached_costs.memory_block_read_cost) +
							                       ((1.0 - bpr) * cached_costs.io_block_read_cost);
						}
						cost_params.io_cost_per_byte =
						    effective_block_cost / static_cast<double>(CostModelParameters::INNODB_PAGE_SIZE);
					}
					DefaultCostModel cost_model(cost_params);
					cost_model.SetNetworkCalibration(catalog.GetConnectionPool().GetNetworkCalibration());
					Value compression_aware_val, compression_ratio_val;
					if (context->TryGetCurrentSetting("mysql_compression_aware_costs", compression_aware_val)) {
						cost_model.SetCompressionAwareCosts(BooleanValue::Get(compression_aware_val));
					}
					if (context->TryGetCurrentSetting("mysql_compression_ratio", compression_ratio_val)) {
						cost_model.SetCompressionRatio(compression_ratio_val.GetValue<double>());
					}

					double filter_selectivity = 1.0;
					if (get->table_filters.HasFilters()) {
						MySQLTableStats cached_filter_stats;
						if (catalog.GetStatsCache().GetTableStats(bind_data->table.schema.name.GetIdentifierName(),
						                                          bind_data->table.name.GetIdentifierName(),
						                                          cached_filter_stats)) {
							auto &column_ids = get->GetColumnIds();
							for (const auto &entry : get->table_filters) {
								auto proj_idx = entry.GetIndex().GetIndexUnsafe();
								if (proj_idx >= column_ids.size() || column_ids[proj_idx].IsRowIdColumn()) {
									continue;
								}
								column_t col_idx = column_ids[proj_idx].GetPrimaryIndex();
								if (col_idx == COLUMN_IDENTIFIER_ROW_ID || col_idx >= bind_data->names.size()) {
									continue;
								}
								const string &col_name = bind_data->names[col_idx];
								auto it = cached_filter_stats.column_distinct_count.find(col_name);
								if (it != cached_filter_stats.column_distinct_count.end() && it->second > 0 &&
								    cached_filter_stats.estimated_row_count > 0) {
									double col_sel = 1.0 / static_cast<double>(std::min(
									                           it->second, cached_filter_stats.estimated_row_count));
									filter_selectivity *= col_sel;
								} else {
									filter_selectivity *= 0.3;
								}
							}
						} else {
							filter_selectivity = 0.3;
						}
					}
					idx_t effective_row_count =
					    static_cast<idx_t>(static_cast<double>(table_stats.estimated_row_count) * filter_selectivity);
					effective_row_count = std::max(effective_row_count, static_cast<idx_t>(1));

					vector<string> columns;
					for (auto &name : bind_data->names) {
						columns.push_back(name);
					}

					idx_t num_groups = 0;
					for (auto &group : aggr.groups) {
						if (group->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
							auto &col_ref = group->Cast<BoundColumnRefExpression>();
							string col_name;
							LogicalType col_type;
							if (TraceBindingToMySQLColumn(col_ref.Binding(), *aggr.children[0], *get, *bind_data,
							                              col_name, col_type)) {
								auto it = table_stats.column_distinct_count.find(col_name);
								if (it != table_stats.column_distinct_count.end() && it->second > 0) {
									num_groups = std::max(num_groups, it->second);
								}
							}
						}
					}
					if (num_groups == 0) {
						num_groups = effective_row_count / 10;
					}
					num_groups = std::min(num_groups, effective_row_count);
					idx_t num_aggregates = aggr.expressions.size();

					if (!cost_model.ShouldPushAggregate(table_stats, columns, effective_row_count, num_groups,
					                                    num_aggregates)) {
						should_push = false;
					}
				}
			}

			if (should_push && TryPushAggregateToMySQL(aggr, *aggr.children[0], *get, *bind_data)) {
				AggregateRewriteInfo info;
				info.group_index = aggr.group_index;
				info.aggregate_index = aggr.aggregate_index;
				info.scan_table_index = get->table_index;
				info.num_groups = aggr.groups.size();
				info.num_aggregates = aggr.expressions.size();
				rewrites.push_back(info);
				auto get_op = ExtractMySQLGet(aggr.children[0]);
				get_op->ResolveOperatorTypes();
				op = std::move(get_op);
				return;
			}
		}
	}

	for (auto &child : op->children) {
		OptimizeAggregates(context, child, rewrites, use_cost_model);
	}
}

static void CollectBindingRefs(Expression &expr, TableIndex target_table_index, unordered_set<idx_t> &referenced) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		auto &ref = expr.Cast<BoundColumnRefExpression>();
		if (ref.Binding().table_index == target_table_index) {
			referenced.insert(ref.Binding().column_index.GetIndexUnsafe());
		}
	}
	ExpressionIterator::EnumerateChildren(
	    expr, [&](unique_ptr<Expression> &child) { CollectBindingRefs(*child, target_table_index, referenced); });
}

static void RewriteBindingRefs(Expression &expr, TableIndex target_table_index,
                               unordered_map<idx_t, idx_t> &old_to_new) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		auto &ref = expr.Cast<BoundColumnRefExpression>();
		if (ref.Binding().table_index == target_table_index) {
			auto it = old_to_new.find(ref.Binding().column_index.GetIndexUnsafe());
			if (it != old_to_new.end()) {
				ref.BindingMutable().column_index = ProjectionIndex(it->second);
			}
		}
	}
	ExpressionIterator::EnumerateChildren(
	    expr, [&](unique_ptr<Expression> &child) { RewriteBindingRefs(*child, target_table_index, old_to_new); });
}

static void PruneProjectionLayer(LogicalProjection &proj, const unordered_set<idx_t> &keep_indices,
                                 vector<LogicalProjection *> &above_projs) {
	vector<unique_ptr<Expression>> new_exprs;
	unordered_map<idx_t, idx_t> old_to_new;
	for (idx_t i = 0; i < proj.expressions.size(); i++) {
		if (keep_indices.count(i)) {
			old_to_new[i] = new_exprs.size();
			new_exprs.push_back(std::move(proj.expressions[i]));
		}
	}
	proj.expressions = std::move(new_exprs);

	for (auto *above : above_projs) {
		for (auto &expr : above->expressions) {
			RewriteBindingRefs(*expr, proj.table_index, old_to_new);
		}
	}
}

static bool PruneColumnsAfterOrderByRemoval(LogicalOperator &child, LogicalGet &get,
                                            const vector<ProjectionIndex> &projection_map) {
	if (child.type == LogicalOperatorType::LOGICAL_GET) {
		if (!get.projection_ids.empty() || get.table_filters.HasMultiColumnFilters()) {
			return false;
		}
		auto &column_ids = get.GetColumnIds();
		unordered_map<idx_t, idx_t> old_to_new;
		vector<ColumnIndex> new_ids;
		new_ids.reserve(projection_map.size());
		for (auto idx : projection_map) {
			auto idx_u = idx.GetIndexUnsafe();
			if (idx_u >= column_ids.size()) {
				return false;
			}
			old_to_new.emplace(idx_u, new_ids.size());
			new_ids.push_back(column_ids[idx_u]);
		}
		for (const auto &entry : get.table_filters) {
			if (old_to_new.find(entry.GetIndex().GetIndexUnsafe()) == old_to_new.end()) {
				return false;
			}
		}
		if (get.table_filters.HasFilters()) {
			TableFilterSet remapped_filters;
			for (auto &entry : get.table_filters) {
				auto new_idx = old_to_new[entry.GetIndex().GetIndexUnsafe()];
				remapped_filters.PushFilter(ProjectionIndex(new_idx), entry.TakeFilter());
			}
			get.table_filters = std::move(remapped_filters);
		}
		get.SetColumnIds(std::move(new_ids));
		get.projection_ids.clear();
		return true;
	}

	if (child.type != LogicalOperatorType::LOGICAL_PROJECTION) {
		return false;
	}

	vector<LogicalProjection *> proj_chain;
	reference<LogicalOperator> current = child;
	while (current.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		proj_chain.push_back(&current.get().Cast<LogicalProjection>());
		if (current.get().children.empty()) {
			break;
		}
		current = *current.get().children[0];
	}

	auto &top_proj = *proj_chain[0];
	if (!projection_map.empty()) {
		vector<unique_ptr<Expression>> projected;
		projected.reserve(projection_map.size());
		for (auto idx : projection_map) {
			auto idx_u = idx.GetIndexUnsafe();
			if (idx_u >= top_proj.expressions.size()) {
				return false;
			}
			projected.push_back(top_proj.expressions[idx_u]->Copy());
		}
		top_proj.expressions = std::move(projected);
	}

	vector<LogicalProjection *> above_projs;
	above_projs.push_back(&top_proj);

	for (idx_t layer = 1; layer < proj_chain.size(); layer++) {
		auto &prev_proj = *proj_chain[layer - 1];
		auto &curr_proj = *proj_chain[layer];

		unordered_set<idx_t> needed;
		for (auto &expr : prev_proj.expressions) {
			CollectBindingRefs(*expr, curr_proj.table_index, needed);
		}

		if (needed.size() < curr_proj.expressions.size()) {
			PruneProjectionLayer(curr_proj, needed, above_projs);
		}
		above_projs.push_back(&curr_proj);
	}

	if (!get.projection_ids.empty() || get.table_filters.HasMultiColumnFilters()) {
		return true;
	}

	auto &bottom_proj = *proj_chain.back();
	unordered_set<idx_t> get_referenced;
	for (auto &expr : bottom_proj.expressions) {
		CollectBindingRefs(*expr, get.table_index, get_referenced);
	}

	auto &column_ids = get.GetColumnIds();
	for (const auto &entry : get.table_filters) {
		auto proj_idx = entry.GetIndex().GetIndexUnsafe();
		if (proj_idx < column_ids.size()) {
			get_referenced.insert(proj_idx);
		}
	}
	if (get_referenced.size() < column_ids.size()) {
		vector<ColumnIndex> new_ids;
		unordered_map<idx_t, idx_t> get_old_to_new;
		for (idx_t i = 0; i < column_ids.size(); i++) {
			if (get_referenced.count(i)) {
				get_old_to_new[i] = new_ids.size();
				new_ids.push_back(column_ids[i]);
			}
		}
		if (get.table_filters.HasFilters()) {
			TableFilterSet remapped_filters;
			for (auto &entry : get.table_filters) {
				auto it = get_old_to_new.find(entry.GetIndex().GetIndexUnsafe());
				if (it != get_old_to_new.end()) {
					remapped_filters.PushFilter(ProjectionIndex(it->second), entry.TakeFilter());
				}
			}
			get.table_filters = std::move(remapped_filters);
		}
		get.SetColumnIds(std::move(new_ids));
		get.projection_ids.clear();

		for (auto *proj : proj_chain) {
			for (auto &expr : proj->expressions) {
				RewriteBindingRefs(*expr, get.table_index, get_old_to_new);
			}
		}
	}
	return true;
}

static bool CanPushAllMySQLFilters(LogicalGet &get, const MySQLBindData &bind_data) {
	if (get.table_filters.HasMultiColumnFilters()) {
		return false;
	}
	auto &column_ids = get.GetColumnIds();
	for (auto &entry : get.table_filters) {
		auto proj_idx = entry.GetIndex().GetIndexUnsafe();
		if (proj_idx >= column_ids.size()) {
			return false;
		}
		auto &col_index = column_ids[proj_idx];
		if (col_index.IsVirtualColumn() || col_index.IsRowIdColumn() || col_index.HasType()) {
			return false;
		}
		auto table_col_idx = col_index.GetPrimaryIndex();
		if (table_col_idx == COLUMN_IDENTIFIER_ROW_ID || table_col_idx >= bind_data.names.size()) {
			return false;
		}
		string predicate;
		if (!MySQLFilterPushdown::TryTransformFilter(MySQLUtils::WriteIdentifier(bind_data.names[table_col_idx]),
		                                             const_cast<TableFilter &>(entry.Filter()), predicate)) {
			return false;
		}
	}
	return true;
}

void OptimizeOrderByAndLimit(ClientContext *context, unique_ptr<LogicalOperator> &op, bool is_root = true) {
	Value order_enabled_val;
	if (context && context->TryGetCurrentSetting("mysql_order_pushdown_enabled", order_enabled_val)) {
		if (!BooleanValue::Get(order_enabled_val)) {
			for (auto &child : op->children) {
				OptimizeOrderByAndLimit(context, child, false);
			}
			return;
		}
	}

	if (op->type == LogicalOperatorType::LOGICAL_TOP_N) {
		auto &topn = op->Cast<LogicalTopN>();
		LogicalGet *get = nullptr;
		MySQLBindData *bind_data = nullptr;
		if (FindMySQLGet(*op->children[0], get, bind_data) && HasSafeIntermediateProjections(*op->children[0]) &&
		    bind_data->limit.empty() && bind_data->order_by_clause.empty() &&
		    CanPushAllMySQLFilters(*get, *bind_data)) {
			string order_clause;
			if (TryBuildOrderByClause(topn.orders, *op->children[0], *get, *bind_data, order_clause)) {
				bind_data->order_by_clause = order_clause;
				bind_data->limit = " LIMIT " + to_string(topn.limit);
				if (topn.offset > 0) {
					bind_data->limit += " OFFSET " + to_string(topn.offset);
				}
				op = std::move(op->children[0]);
				return;
			}
		}
		for (auto &child : op->children) {
			OptimizeOrderByAndLimit(context, child, false);
		}
		return;
	}
	if (op->type == LogicalOperatorType::LOGICAL_ORDER_BY) {
		auto &order = op->Cast<LogicalOrder>();
		LogicalGet *get = nullptr;
		MySQLBindData *bind_data = nullptr;
		if (FindMySQLGet(*op->children[0], get, bind_data) && bind_data->order_by_clause.empty() &&
		    bind_data->limit.empty() && !(bind_data->has_aggregate_pushdown && !order.projection_map.empty()) &&
		    (is_root || order.projection_map.empty())) {
			string order_clause;
			if (TryBuildOrderByClause(order.orders, *op->children[0], *get, *bind_data, order_clause)) {
				if (!order.projection_map.empty() &&
				    !PruneColumnsAfterOrderByRemoval(*op->children[0], *get, order.projection_map)) {
					for (auto &child : op->children) {
						OptimizeOrderByAndLimit(context, child, false);
					}
					return;
				}
				bind_data->order_by_clause = order_clause;
				op = std::move(op->children[0]);
				return;
			}
		}
		for (auto &child : op->children) {
			OptimizeOrderByAndLimit(context, child, false);
		}
		return;
	}
	if (op->type == LogicalOperatorType::LOGICAL_LIMIT) {
		auto &limit = op->Cast<LogicalLimit>();
		if (!HasSafeIntermediateProjections(*op->children[0])) {
			OptimizeOrderByAndLimit(context, op->children[0], false);
			return;
		}
		reference<LogicalOperator> child = *op->children[0];
		while (child.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
			child = *child.get().children[0];
		}
		if (child.get().type != LogicalOperatorType::LOGICAL_GET) {
			OptimizeOrderByAndLimit(context, op->children[0], false);
			return;
		}
		auto &get = child.get().Cast<LogicalGet>();
		if (!MySQLCatalog::IsMySQLScan(get.function.GetName().GetIdentifierName())) {
			OptimizeOrderByAndLimit(context, op->children[0], false);
			return;
		}
		switch (limit.limit_val.Type()) {
		case LimitNodeType::CONSTANT_VALUE:
		case LimitNodeType::UNSET:
			break;
		default:
			OptimizeOrderByAndLimit(context, op->children[0], false);
			return;
		}
		switch (limit.offset_val.Type()) {
		case LimitNodeType::CONSTANT_VALUE:
		case LimitNodeType::UNSET:
			break;
		default:
			OptimizeOrderByAndLimit(context, op->children[0], false);
			return;
		}
		auto &bind_data = get.bind_data->Cast<MySQLBindData>();
		if (!bind_data.limit.empty() || !CanPushAllMySQLFilters(get, bind_data)) {
			OptimizeOrderByAndLimit(context, op->children[0], false);
			return;
		}
		bool has_limit = (limit.limit_val.Type() != LimitNodeType::UNSET);
		bool has_offset = (limit.offset_val.Type() != LimitNodeType::UNSET);
		if (!has_limit && has_offset) {
			OptimizeOrderByAndLimit(context, op->children[0], false);
			return;
		}
		if (has_limit) {
			bind_data.limit = " LIMIT " + to_string(limit.limit_val.GetConstantValue());
		}
		if (has_offset) {
			bind_data.limit += " OFFSET " + to_string(limit.offset_val.GetConstantValue());
		}
		op = std::move(op->children[0]);
		return;
	}
	for (auto &child : op->children) {
		OptimizeOrderByAndLimit(context, child, false);
	}
}

void MySQLOptimizer::Optimize(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	MySQLOperators operators;
	GatherMySQLScans(*plan, operators);
	for (auto &entry : operators.scans) {
		MySQLResultStreaming result_streaming = MySQLResultStreaming::FORCE_MATERIALIZATION;
		if (entry.second.size() == 1) {
			result_streaming = MySQLResultStreaming::ALLOW_STREAMING;
		}
		for (auto &logical_get : entry.second) {
			auto &get = logical_get.get();
			if (MySQLCatalog::IsMySQLScan(get.function.GetName().GetIdentifierName())) {
				auto &bind_data = get.bind_data->Cast<MySQLBindData>();
				if (bind_data.streaming == MySQLResultStreaming::UNINITIALIZED ||
				    result_streaming == MySQLResultStreaming::FORCE_MATERIALIZATION) {
					bind_data.streaming = result_streaming;
				}
			}
		}
	}

	bool aggregate_pushdown_enabled = true;
	Value agg_enabled_val;
	if (input.context.TryGetCurrentSetting("mysql_aggregate_pushdown_enabled", agg_enabled_val)) {
		aggregate_pushdown_enabled = BooleanValue::Get(agg_enabled_val);
	}
	if (aggregate_pushdown_enabled) {
		vector<AggregateRewriteInfo> rewrites;
		OptimizeAggregates(&input.context, plan, rewrites, true);
		ApplyAggregateBindingRewrites(*plan, rewrites);
	}

	OptimizeOrderByAndLimit(&input.context, plan);
}

void MySQLOptimizer::OptimizeAggregatesWithoutCostModel(unique_ptr<LogicalOperator> &plan) {
	if (!plan) {
		return;
	}
	vector<AggregateRewriteInfo> rewrites;
	OptimizeAggregates(nullptr, plan, rewrites, false);
	ApplyAggregateBindingRewrites(*plan, rewrites);
	OptimizeOrderByAndLimit(nullptr, plan);
}

} // namespace duckdb
