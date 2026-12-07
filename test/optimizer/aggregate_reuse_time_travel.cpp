#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"

using namespace duckdb;

namespace {

static void CollectTableScans(LogicalOperator &op, const string &table_name, vector<reference<LogicalGet>> &scans) {
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = op.Cast<LogicalGet>();
		auto table = get.GetTable();
		if (table && table->name == Identifier(table_name)) {
			scans.push_back(get);
		}
	}
	for (auto &child : op.children) {
		CollectTableScans(*child, table_name, scans);
	}
}

static idx_t OptimizedTableScans(Connection &con, const string &query, const string &table_name,
                                 optional_idx time_travel_scan) {
	Parser parser(*con.context);
	parser.ParseQuery(query);
	REQUIRE(parser.statements.size() == 1);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	vector<reference<LogicalGet>> scans;
	CollectTableScans(*planner.plan, table_name, scans);
	REQUIRE(scans.size() == 2);
	if (time_travel_scan.IsValid()) {
		// native tables reject time travel, so the clause an external catalog would bind is attached directly
		scans[time_travel_scan.GetIndex()].get().at_clause =
		    make_uniq<BoundAtClause>(Identifier("VERSION"), Value::BIGINT(3));
	}
	Optimizer optimizer(*planner.binder, *con.context);
	auto plan = optimizer.Optimize(std::move(planner.plan));
	scans.clear();
	CollectTableScans(*plan, table_name, scans);
	return scans.size();
}

} // namespace

TEST_CASE("Aggregate reuse keeps a time travel scan apart from the scan of its table", "[optimizer][aggregate_reuse]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE reuse_dim(id INTEGER, label VARCHAR)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO reuse_dim VALUES (10, 'x'), (20, 'b'), (30, 'x'), (40, 'd')"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE reuse_owner(k INTEGER, dim_id INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO reuse_owner VALUES (1, 10), (2, 20), (3, 30), (4, 40)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE reuse_fact(k INTEGER, v INTEGER, w INTEGER)"));
	REQUIRE_NO_FAIL(con.Query(
	    "INSERT INTO reuse_fact VALUES (1, 10, 1), (1, 20, 2), (2, 5, 3), (3, 40, 4), (3, 50, 5), (4, NULL, 6)"));
	REQUIRE_NO_FAIL(con.Query("ANALYZE"));
	string query = "SELECT o.k, d.label, sum(f.v) "
	               "FROM reuse_owner o JOIN reuse_dim d ON o.dim_id = d.id JOIN reuse_fact f USING (k) "
	               "WHERE o.k IN (SELECT k FROM reuse_fact GROUP BY k HAVING sum(v) > 25) GROUP BY o.k, d.label";
	con.BeginTransaction();
	// two scans of the table read the same rows, so the grouped subquery stands in for the outer scan
	REQUIRE(OptimizedTableScans(con, query, "reuse_fact", optional_idx()) == 1);
	// a scan of another version reads other rows
	REQUIRE(OptimizedTableScans(con, query, "reuse_fact", optional_idx(0)) == 2);
	REQUIRE(OptimizedTableScans(con, query, "reuse_fact", optional_idx(1)) == 2);
	con.Rollback();
}

TEST_CASE("Materialized aggregate reuse keeps a time travel scan apart from the scan of its table",
          "[optimizer][aggregate_reuse]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE domain_dim(k INTEGER, tag INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE domain_fact(k INTEGER, v INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO domain_dim VALUES (1, 10), (2, NULL), (NULL, 30)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO domain_fact VALUES (1, 10), (1, 20), (2, 30), (NULL, 40)"));
	string query = "WITH payload AS MATERIALIZED ("
	               "SELECT f.v, d.tag, d.k FROM domain_dim d JOIN domain_fact f USING (k)), "
	               "minimum AS (SELECT k, min(v) AS v FROM domain_fact WHERE k IN ("
	               "SELECT k FROM (SELECT tag, k FROM payload WHERE k IS NOT NULL) GROUP BY k) GROUP BY k) "
	               "SELECT p.k, m.v FROM payload p LEFT JOIN minimum m USING (k)";
	con.BeginTransaction();
	REQUIRE(OptimizedTableScans(con, query, "domain_fact", optional_idx()) == 1);
	REQUIRE(OptimizedTableScans(con, query, "domain_fact", optional_idx(0)) == 2);
	REQUIRE(OptimizedTableScans(con, query, "domain_fact", optional_idx(1)) == 2);
	con.Rollback();
}
