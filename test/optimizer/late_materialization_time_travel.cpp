#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"

using namespace duckdb;

static void CollectTimeTravelScans(LogicalOperator &op, vector<reference<LogicalGet>> &scans) {
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		scans.emplace_back(op.Cast<LogicalGet>());
	}
	for (auto &child : op.children) {
		CollectTimeTravelScans(*child, scans);
	}
}

TEST_CASE("The scan that late materialization adds keeps the AT clause", "[optimizer][late_materialization]") {
	const string query = GENERATE("SELECT * FROM versions ORDER BY v LIMIT 2",
	                              "SELECT * FROM versions QUALIFY row_number() OVER (ORDER BY v) <= 2");
	INFO(query);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE versions AS SELECT i AS k, i % 7 AS v, i AS w FROM range(10000) t(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(query);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	optional_ptr<LogicalOperator> op = planner.plan.get();
	while (op->type != LogicalOperatorType::LOGICAL_GET) {
		REQUIRE(op->children.size() == 1);
		op = op->children[0].get();
	}
	// native tables reject time travel, so the clause an external catalog would bind is attached directly
	op->Cast<LogicalGet>().at_clause = make_uniq<BoundAtClause>(Identifier("VERSION"), Value::BIGINT(3));
	Optimizer optimizer(*planner.binder, *con.context);
	auto plan = optimizer.Optimize(std::move(planner.plan));
	vector<reference<LogicalGet>> scans;
	CollectTimeTravelScans(*plan, scans);
	REQUIRE(scans.size() == 2);
	for (auto &scan : scans) {
		REQUIRE(scan.get().at_clause);
		REQUIRE(scan.get().at_clause->Unit() == Identifier("VERSION"));
		REQUIRE(scan.get().at_clause->GetValue() == Value::BIGINT(3));
	}
	con.Rollback();
}
