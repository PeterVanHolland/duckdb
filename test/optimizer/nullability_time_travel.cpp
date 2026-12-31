#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_nullability.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"

using namespace duckdb;

static bool ScanColumnIsNotNull(Connection &con, bool time_travel) {
	Parser parser(*con.context);
	parser.ParseQuery("SELECT c FROM versions");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	optional_ptr<LogicalOperator> op = planner.plan.get();
	while (op->type != LogicalOperatorType::LOGICAL_GET) {
		REQUIRE(op->children.size() == 1);
		op = op->children[0].get();
	}
	auto &scan = op->Cast<LogicalGet>();
	if (time_travel) {
		// native tables reject time travel, so the clause an external catalog would bind is attached directly
		scan.at_clause = make_uniq<BoundAtClause>(Identifier("VERSION"), Value::BIGINT(3));
	}
	BoundColumnRefExpression column(LogicalType::INTEGER, scan.GetColumnBindings()[0]);
	NotNullExpressionAnalyzer analyzer(*con.context, *planner.plan);
	return analyzer.IsNotNull(scan, column);
}

TEST_CASE("Table statistics give no NOT NULL proof for a time travel scan", "[optimizer][nullability]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE versions(id INTEGER, c INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO versions VALUES (1, 10), (3, 30)"));
	con.BeginTransaction();
	REQUIRE(ScanColumnIsNotNull(con, false));
	REQUIRE(!ScanColumnIsNotNull(con, true));
	con.Rollback();
}
