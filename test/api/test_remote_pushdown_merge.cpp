#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/common/chrono.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

//! The query nodes pushed into the remote catalog
vector<string> pushed_nodes;
//! The local expressions the remote catalog was asked to accept
vector<string> checked_expressions;

//! A local catalog that accepts query node pushdown, rejects MAP values, and answers every pushed node with
//! a single "pushed" row
class TestPushdownCatalog : public DuckCatalog {
public:
	explicit TestPushdownCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

public:
	using DuckCatalog::RemoteExecute;
	using DuckCatalog::SupportsPushdown;

	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_QUERY_NODE;
	}

	bool SupportsPushdown(const ParsedExpression &expression) override {
		auto sql = expression.ToString();
		checked_expressions.push_back(sql);
		return !StringUtil::Contains(StringUtil::Lower(sql), "map");
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) override {
		pushed_nodes.push_back(node->ToString());
		auto result = make_uniq<SelectNode>();
		result->select_list.push_back(ConstantExpression::String("pushed"));
		result->from_table = make_uniq<EmptyTableRef>();
		auto select = make_uniq<SelectStatement>();
		select->node = std::move(result);
		return make_uniq<SubqueryRef>(std::move(select));
	}
};

struct TestPushdownStorageExtension : StorageExtension {
	TestPushdownStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, TestPushdownCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

string GenerateValuesQuery(idx_t rows) {
	string sql = "SELECT count(*) FROM (VALUES ";
	for (idx_t i = 0; i < rows; i++) {
		if (i > 0) {
			sql += ", ";
		}
		auto row = to_string(i);
		sql += "(" + row + ", NULL, 'v-" + row + "')";
	}
	sql += ") v(a, b, c)";
	return sql;
}

double PrepareSeconds(Connection &con, const string &sql) {
	auto start = steady_clock::now();
	auto prepared = con.Prepare(sql);
	auto end = steady_clock::now();
	REQUIRE(!prepared->HasError());
	return duration_cast<duration<double>>(end - start).count();
}

} // namespace

TEST_CASE("A SELECT of a set operation is pushed down on its own only when no query filters its rows", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_pushdown", make_shared_ptr<TestPushdownStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_pushdown)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl AS SELECT range AS i FROM range(5)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE loc AS SELECT 7 AS i"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE target (v VARCHAR)"));
	string set_operation = "SELECT i::VARCHAR AS v FROM loc UNION ALL SELECT i::VARCHAR FROM s.tbl";

	// the set operation is the query of the statement, its remote SELECT is pushed down
	pushed_nodes.clear();
	auto result = con.Query(set_operation + " WHERE i = 3");
	REQUIRE(CHECK_COLUMN(result, 0, {"7", "pushed"}));
	REQUIRE(pushed_nodes.size() == 1);
	REQUIRE(StringUtil::Contains(pushed_nodes[0], "i = 3"));

	// a set operation inside the set operation of the statement pushes its remote SELECT down as well
	pushed_nodes.clear();
	result = con.Query("(" + set_operation + ") UNION ALL SELECT 'x'");
	REQUIRE(CHECK_COLUMN(result, 0, {"7", "pushed", "x"}));
	REQUIRE(pushed_nodes.size() == 1);

	// the query of an INSERT and of a CREATE TABLE AS pushes the remote SELECT down
	pushed_nodes.clear();
	REQUIRE_NO_FAIL(con.Query("INSERT INTO target " + set_operation));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE created AS " + set_operation));
	REQUIRE(pushed_nodes.size() == 2);
	result = con.Query("SELECT (SELECT count(*) FROM target WHERE v = 'pushed'), count(*) FROM created "
	                   "WHERE v = 'pushed'");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE(CHECK_COLUMN(result, 1, {1}));

	// a subquery that no query around it filters pushes the remote SELECT down
	pushed_nodes.clear();
	result = con.Query("SELECT count(*) FROM (" + set_operation + ") q");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	REQUIRE(pushed_nodes.size() == 1);

	// a filter of the query around the subquery reaches the remote table first, nothing is pushed down
	pushed_nodes.clear();
	result = con.Query("SELECT v FROM (" + set_operation + ") q WHERE v = '3'");
	REQUIRE(CHECK_COLUMN(result, 0, {"3"}));
	// the filter is on another column than the cast, the row that cannot be cast is filtered first
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.txt AS SELECT * FROM (VALUES ('abc', 5), ('7', 1)) t(vc, i)"));
	pushed_nodes.clear();
	result = con.Query("SELECT z FROM (SELECT i AS z, 1 AS j FROM loc UNION ALL "
	                   "SELECT CAST(vc AS INTEGER), i FROM s.txt) q WHERE j = 1");
	REQUIRE(CHECK_COLUMN(result, 0, {7, 7}));
	result = con.Query("SELECT v, count(*) FROM (" + set_operation + ") q GROUP BY v HAVING v = '3'");
	REQUIRE(CHECK_COLUMN(result, 0, {"3"}));
	result = con.Query("SELECT v FROM (" + set_operation + ") q QUALIFY row_number() OVER (ORDER BY v) = 4");
	REQUIRE(CHECK_COLUMN(result, 0, {"3"}));
	result = con.Query("SELECT q.v FROM (" + set_operation + ") q JOIN loc ON q.v = (loc.i - 4)::VARCHAR");
	REQUIRE(CHECK_COLUMN(result, 0, {"3"}));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO target SELECT v FROM (" + set_operation + ") q WHERE v = '4'"));
	result = con.Query("SELECT count(*) FROM target WHERE v = '4'");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE(pushed_nodes.empty());

	// a filter further out, or around a set operation that holds the set operation, pushes nothing down
	result = con.Query("SELECT v FROM (SELECT v FROM (" + set_operation + ") q) r WHERE v = '3'");
	REQUIRE(CHECK_COLUMN(result, 0, {"3"}));
	result = con.Query("SELECT v FROM ((" + set_operation + ") UNION ALL SELECT 'x') r WHERE v = '3'");
	REQUIRE(CHECK_COLUMN(result, 0, {"3"}));
	REQUIRE(pushed_nodes.empty());

	// a filter of one SELECT of an INTERSECT or an EXCEPT can reach the other SELECT, nothing is pushed down
	result = con.Query("SELECT i::VARCHAR AS v FROM loc WHERE i = 7 INTERSECT SELECT (i + 4)::VARCHAR FROM s.tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {"7"}));
	result = con.Query("SELECT (i + 4)::VARCHAR AS v FROM s.tbl WHERE i > 2 EXCEPT SELECT i::VARCHAR FROM loc");
	REQUIRE(CHECK_COLUMN(result, 0, {"8"}));
	result = con.Query("(" + set_operation + ") INTERSECT SELECT '3'");
	REQUIRE(CHECK_COLUMN(result, 0, {"3"}));
	REQUIRE(pushed_nodes.empty());

	// a CTE and a subquery of an expression count as filtered
	result = con.Query("WITH c AS (" + set_operation + ") SELECT v FROM c WHERE v = '3'");
	REQUIRE(CHECK_COLUMN(result, 0, {"3"}));
	result = con.Query("SELECT '3' IN (" + set_operation + ")");
	REQUIRE(CHECK_COLUMN(result, 0, {true}));
	REQUIRE(pushed_nodes.empty());

	// the source of an UPDATE, a DELETE and a MERGE is joined to the target, nothing is pushed down
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.dml AS SELECT * FROM (VALUES ('2'), ('3'), ('4')) t(v)"));
	pushed_nodes.clear();
	REQUIRE_NO_FAIL(
	    con.Query("UPDATE s.dml SET v = 'u' FROM (" + set_operation + ") q WHERE dml.v = q.v AND q.v = '2'"));
	REQUIRE_NO_FAIL(con.Query("DELETE FROM s.dml USING (" + set_operation + ") q WHERE dml.v = q.v AND q.v = '3'"));
	string merge = "MERGE INTO s.dml USING (" + set_operation + ") q ON dml.v = q.v ";
	REQUIRE_NO_FAIL(con.Query(merge + "WHEN MATCHED THEN UPDATE SET v = 'm'"));
	result = con.Query("SELECT v FROM s.dml, loc ORDER BY v");
	REQUIRE(CHECK_COLUMN(result, 0, {"m", "u"}));
	REQUIRE(pushed_nodes.empty());

	// a set operation over the remote catalog alone is pushed down as a whole, with the filter around it
	result = con.Query("SELECT v FROM (SELECT i::VARCHAR AS v FROM s.tbl UNION ALL SELECT i::VARCHAR FROM s.tbl) q "
	                   "WHERE v = '3'");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_nodes.size() == 1);
	REQUIRE(StringUtil::Contains(pushed_nodes[0], "v = '3'"));
}

TEST_CASE("Every VALUES cell and select list entry is checked by the remote catalog", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_pushdown", make_shared_ptr<TestPushdownStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_pushdown)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl AS SELECT range AS i FROM range(5)"));

	// a MAP constant in any row of a VALUES list blocks pushdown
	pushed_nodes.clear();
	auto result =
	    con.Query("SELECT count(*) FROM s.tbl, (VALUES (1, NULL), (2, NULL), (3, NULL), (4, MAP {1: 2})) t(x, y)");
	REQUIRE(CHECK_COLUMN(result, 0, {20}));
	result = con.Query("SELECT count(*) FROM s.tbl, (VALUES (1, MAP {1: 2}), (2, NULL), (3, NULL), (4, NULL)) t(x, y)");
	REQUIRE(CHECK_COLUMN(result, 0, {20}));
	REQUIRE(pushed_nodes.empty());

	// without it the query is pushed, and every cell was offered to the remote catalog
	checked_expressions.clear();
	result = con.Query("SELECT count(*) FROM s.tbl, (VALUES (1, NULL), (2, NULL), (3, NULL), (4, 5)) t(x, y)");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_nodes.size() == 1);
	for (auto &cell : {"1", "2", "3", "4", "5"}) {
		REQUIRE(std::count(checked_expressions.begin(), checked_expressions.end(), cell) == 1);
	}
	REQUIRE(std::count(checked_expressions.begin(), checked_expressions.end(), "NULL") == 3);

	// the same holds for constants in a select list followed by a remote subquery
	pushed_nodes.clear();
	result = con.Query("SELECT 1, 2, MAP {1: 2}, (SELECT count(*) FROM s.tbl)");
	REQUIRE(CHECK_COLUMN(result, 3, {5}));
	REQUIRE(pushed_nodes.empty());

	pushed_nodes.clear();
	result = con.Query("SELECT 1, 2, 3, (SELECT count(*) FROM s.tbl)");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_nodes.size() == 1);

	// multi-row INSERT ... VALUES into a remote table
	pushed_nodes.clear();
	checked_expressions.clear();
	result = con.Query("INSERT INTO s.tbl VALUES (1), (2), (3), (4)");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_nodes.size() == 1);
	for (auto &cell : {"1", "2", "3", "4"}) {
		REQUIRE(std::count(checked_expressions.begin(), checked_expressions.end(), cell) == 1);
	}

	pushed_nodes.clear();
	REQUIRE_NO_FAIL(con.Query("DETACH s"));
	result = con.Query("SELECT count(*) FROM (VALUES (1), (2)) t(x)");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	REQUIRE(pushed_nodes.empty());
}

TEST_CASE("Planning a long VALUES list with a remote catalog attached is linear", "[api][.]") {
	DBConfig config;
	StorageExtension::Register(config, "test_pushdown", make_shared_ptr<TestPushdownStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	auto sql = GenerateValuesQuery(50000);
	auto local_time = PrepareSeconds(con, sql);
	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_pushdown)"));
	auto remote_time = PrepareSeconds(con, sql);
	// the pushdown analysis must not dominate planning
	REQUIRE(remote_time < local_time * 3 + 1);
}
