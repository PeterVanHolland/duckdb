//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/subquery/delim_join_cte_rewriter.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {
class LogicalComparisonJoin;

//! Rewrites fully decorrelated DelimJoins into materialized CTEs.
class DelimJoinCTERewriter {
public:
	static void Rewrite(Binder &binder, unique_ptr<LogicalOperator> &plan);
	//! Whether a projection or filter between the delim join and the join with its delimiter domain reads the domain
	//! column of one of the given delim join conditions besides passing it on. The walk has those operators from the
	//! top, each with the domain column of every delim join condition below it.
	static bool ReadsDomainColumns(const LogicalComparisonJoin &delim_join,
	                               const vector<pair<reference<LogicalOperator>, vector<ColumnBinding>>> &walk,
	                               const vector<idx_t> &condition_indexes);

private:
	explicit DelimJoinCTERewriter(Binder &binder);

	void Rewrite(unique_ptr<LogicalOperator> &plan);
	BindingReplacementGraph RewriteDelimJoinsToCTEs(unique_ptr<LogicalOperator> &plan, LogicalOperator &rewrite_root,
	                                                bool null_rejecting_filter_above = false,
	                                                bool preserve_evidence_side = false);
	BindingReplacementGraph MaterializeDelimJoinAsCTE(unique_ptr<LogicalOperator> &plan, LogicalOperator &rewrite_root,
	                                                  bool null_rejecting_filter_above, bool preserve_evidence_side,
	                                                  bool preserve_nested_evidence_side);

private:
	Binder &binder;
	bool cte_deliminator_enabled;
	vector<TableIndex> generated_dedup_cte_indexes;
	set<TableIndex> marker_indexes;
	set<TableIndex> preserve_marker_indexes;
	set<TableIndex> preserve_nested_marker_indexes;
};

} // namespace duckdb
