#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/query_node.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/remote_bind_analyzer.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

//! A local catalog that reports itself as remote, so that attaching it enables the RemoteBindAnalyzer
class TestRemoteCatalog : public DuckCatalog {
public:
	explicit TestRemoteCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

public:
	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::IS_REMOTE;
	}
};

//! A remote catalog that takes pushed down queries and answers each with one row that holds its text
class TestPushedTextCatalog : public TestRemoteCatalog {
public:
	explicit TestPushedTextCatalog(AttachedDatabase &db) : TestRemoteCatalog(db) {
	}

public:
	using DuckCatalog::RemoteExecute;

	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_QUERY_NODE;
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &, unique_ptr<QueryNode> node) override {
		auto result = make_uniq<ExpressionListRef>();
		result->alias = "pushed";
		result->values.emplace_back();
		result->values.back().push_back(ConstantExpression::String(node->ToString()));
		return std::move(result);
	}
};

template <class CATALOG>
struct TestRemoteStorageExtension : StorageExtension {
	TestRemoteStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, CATALOG>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

} // namespace

TEST_CASE("Constant-folded macro arguments stay positional with a remote catalog attached", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_remote_test",
	                           make_shared_ptr<TestRemoteStorageExtension<TestRemoteCatalog>>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_remote_test)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.macro_args_tbl AS SELECT [1, 2, 3] AS arr"));

	// built-in macro with a foldable positional argument followed by another positional argument
	auto result = con.Query("SELECT generate_subscripts([1, 2], 1)");
	REQUIRE(CHECK_COLUMN(result, 0, {1, 2}));
	result = con.Query("SELECT generate_subscripts([1, 2])");
	REQUIRE(CHECK_COLUMN(result, 0, {1, 2}));
	result = con.Query("SELECT generate_subscripts(arr := [1, 2], dim := 1)");
	REQUIRE(CHECK_COLUMN(result, 0, {1, 2}));
	result = con.Query("SELECT generate_subscripts(NULL, 1)");
	REQUIRE(CHECK_COLUMN(result, 0, {}));

	// folded argument that is itself a nested expression
	result = con.Query("SELECT generate_subscripts(list_value(1 + 1, 2 * 3, 4), 1)");
	REQUIRE(CHECK_COLUMN(result, 0, {1, 2, 3}));

	// user-defined macros
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO add_default(a, b := 5) AS a + b"));
	result = con.Query("SELECT add_default(1 + 1)");
	REQUIRE(CHECK_COLUMN(result, 0, {7}));
	result = con.Query("SELECT add_default(1 + 1, 2 * 3)");
	REQUIRE(CHECK_COLUMN(result, 0, {8}));
	result = con.Query("SELECT add_default(1 + 1, b := 2 * 3)");
	REQUIRE(CHECK_COLUMN(result, 0, {8}));

	REQUIRE_NO_FAIL(con.Query("CREATE MACRO list_first_plus(l, x) AS l[1] + x"));
	result = con.Query("SELECT list_first_plus([10, 20], 1)");
	REQUIRE(CHECK_COLUMN(result, 0, {11}));

	// folded arguments mixed with a column from a table in the remote catalog
	result = con.Query("SELECT list_first_plus([10, 20], arr[2]) FROM s.macro_args_tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {12}));
	result = con.Query("SELECT add_default(arr[1], 2 * 3) FROM s.macro_args_tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {7}));

	// the folded root expression keeps the name DuckDB would generate
	result = con.Query("SELECT column_name FROM (DESCRIBE SELECT [1, 2])");
	REQUIRE(CHECK_COLUMN(result, 0, {"list_value(1, 2)"}));

	REQUIRE_NO_FAIL(con.Query("DROP TABLE s.macro_args_tbl"));
}

TEST_CASE("WITH clause macros are not constant-folded away with a remote catalog attached", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_remote_test",
	                           make_shared_ptr<TestRemoteStorageExtension<TestRemoteCatalog>>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_remote_test)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.scoped_macro_tbl AS SELECT -1 AS i"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO catalog_wrapper(x) AS abs(x)"));

	// a scoped macro shadows the built-in in a direct call
	auto result = con.Query("WITH MACRO abs(x) AS 42 SELECT abs(-1)");
	REQUIRE(CHECK_COLUMN(result, 0, {42}));
	// and in the body of a catalog macro
	result = con.Query("WITH MACRO abs(x) AS 42 SELECT catalog_wrapper(-1)");
	REQUIRE(CHECK_COLUMN(result, 0, {42}));
	// and in a subquery below the WITH clause
	result = con.Query("WITH MACRO abs(x) AS 42 SELECT (SELECT abs(-1))");
	REQUIRE(CHECK_COLUMN(result, 0, {42}));
	// and over a table in the remote catalog
	result = con.Query("WITH MACRO abs(x) AS 42 SELECT abs(i) FROM s.scoped_macro_tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {42}));
	// a macro that is not a catalog function
	result = con.Query("WITH MACRO plus_one(x) AS x + 1 SELECT plus_one(1)");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));

	// without the WITH clause the built-in is used
	result = con.Query("SELECT abs(-1), catalog_wrapper(-1)");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE(CHECK_COLUMN(result, 1, {1}));

	REQUIRE_NO_FAIL(con.Query("DROP TABLE s.scoped_macro_tbl"));
}

TEST_CASE("Only the pushed down parts of a statement are constant-folded", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_remote_test",
	                           make_shared_ptr<TestRemoteStorageExtension<TestPushedTextCatalog>>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_remote_test)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.rt AS SELECT 'r' AS s"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE nt AS SELECT * FROM (VALUES ('a', 1), ('', 2)) t(s, i)"));

	// a statement on local tables reaches the binder as it was written, so its columns keep their names
	auto result = con.Query("SELECT i * (100 + 19) FROM nt");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->ColumnName(0) == "(i * (100 + 19))");
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW totals AS SELECT i * (100 + 19) FROM nt"));
	result = con.Query("SELECT count(*) FROM (SELECT i * (100 + 19) FROM nt) NATURAL JOIN totals");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	REQUIRE_NO_FAIL(con.Query("EXPLAIN SELECT \"(i * (100 + 19))\" FROM (SELECT i * (100 + 19) FROM nt)"));
	// a constant key of a grouping set matches the same expression in the result and in the HAVING clause
	result = con.Query("SELECT 1 + 1, count(*) FROM nt GROUP BY ROLLUP (1 + 1) ORDER BY ALL");
	REQUIRE(CHECK_COLUMN(result, 0, {2, Value()}));
	result = con.Query("SELECT count(*) FROM nt GROUP BY GROUPING SETS ((i), (i, 1 + 1)) HAVING (1 + 1) IS NULL");
	REQUIRE(CHECK_COLUMN(result, 0, {1, 1}));
	result =
	    con.Query("SELECT grouping(1 + 1, 2 + 0) FROM nt GROUP BY GROUPING SETS ((1 + 1), (2 + 0), ()) ORDER BY ALL");
	REQUIRE(CHECK_COLUMN(result, 0, {1, 2, 3}));
	result = con.Query("SELECT string_agg(s, ',' ORDER BY (1 BETWEEN 0 AND 2), s) FROM nt");
	REQUIRE(CHECK_COLUMN(result, 0, {",a"}));
	result = con.Query("SELECT a, \"b.c\" FROM (SELECT unnest({'a': 42, 'b': {'c': 88}}, recursive := true, "
	                   "keep_parent_names := true))");
	REQUIRE(CHECK_COLUMN(result, 0, {42}));
	REQUIRE(CHECK_COLUMN(result, 1, {88}));
	// also when the folded form of the statement would bind
	REQUIRE_FAIL(con.Query("SELECT 1::TINYINT + 1::VARCHAR"));
	REQUIRE_FAIL(con.Query("SELECT struct_pack('x'::VARCHAR, s) FROM nt"));

	// a statement with a folded now() needs a new plan for every execution
	auto folds_now = [&](const string &query) {
		auto statements = con.ExtractStatements(query);
		bool result = false;
		con.context->RunFunctionInTransaction([&]() {
			auto binder = Binder::CreateBinder(*con.context);
			RemoteBindAnalyzer analyzer(*binder);
			analyzer.PushdownStatement(*statements[0], analyzer.AnalyzeStatement(*statements[0]));
			result = binder->GetStatementProperties().always_require_rebind;
		});
		return result;
	};
	REQUIRE(folds_now("SELECT s FROM s.rt WHERE s < now()::VARCHAR"));
	REQUIRE(!folds_now("SELECT s FROM nt WHERE s < now()::VARCHAR"));
	REQUIRE(!folds_now("INSERT INTO nt VALUES (now()::VARCHAR, 1)"));
	REQUIRE(!folds_now("INSERT INTO nt SELECT * FROM nt RETURNING now()"));
	// these queries can be pushed down on their own
	REQUIRE(folds_now("INSERT INTO nt SELECT now()::VARCHAR, 1 FROM s.rt"));
	REQUIRE(folds_now("SELECT s FROM nt WHERE s IN (SELECT now()::VARCHAR FROM s.rt UNION ALL SELECT 'a')"));

	// the arguments of a table function are rewritten more than once
	auto rewrite = [&](const string &query) {
		auto statements = con.ExtractStatements(query);
		con.context->RunFunctionInTransaction([&]() {
			auto binder = Binder::CreateBinder(*con.context);
			RemoteBindAnalyzer analyzer(*binder);
			REQUIRE(!analyzer.PushdownStatement(*statements[0], analyzer.AnalyzeStatement(*statements[0])));
		});
		return statements[0]->ToString();
	};
	REQUIRE(rewrite("SELECT * FROM unnest([1 + 1, 2]), nt WHERE i < 1 + 1") ==
	        "SELECT * FROM unnest(list_value((1 + 1), 2)) , nt WHERE (i < (1 + 1))");
	// only the second time a child of the set operation is pushed down on its own
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO collated_list() AS ['a' COLLATE NOCASE]"));
	REQUIRE(
	    rewrite("SELECT * FROM unnest((SELECT ['p' || 'q'] FROM s.rt UNION ALL SELECT collated_list() FROM s.rt))") ==
	    "SELECT * FROM unnest(((SELECT * FROM (VALUES ('SELECT \"system\".main.list_value(''pq'') AS "
	    "\"list_value((''p'' || ''q''))\" FROM rt')) AS pushed) UNION ALL (SELECT collated_list() FROM s.rt)))");

	// a pushed down statement holds the folded constants
	result = con.Query("SELECT 'p' || 'q' AS c FROM s.rt");
	REQUIRE(CHECK_COLUMN(result, 0, {"SELECT 'pq' AS c FROM rt"}));

	// the children of a set operation around a pushed down child stay as they were written
	result = con.Query("SELECT * FROM (SELECT string_agg(s, ',' ORDER BY (1 BETWEEN 0 AND 2), s) FROM nt UNION ALL "
	                   "SELECT 'p' || 'q' FROM s.rt UNION ALL "
	                   "SELECT string_agg(s, ';' ORDER BY (1 BETWEEN 0 AND 2), s) FROM nt) ORDER BY 1");
	REQUIRE(CHECK_COLUMN(result, 0, {",a", ";a", "SELECT 'pq' AS \"('p' || 'q')\" FROM rt"}));
	// a CTE of the parent keeps the child from being pushed down
	result = con.Query("WITH c AS (SELECT 1) SELECT * FROM (SELECT string_agg(s, ',' ORDER BY (1 BETWEEN 0 AND 2), s) "
	                   "FROM nt UNION ALL SELECT 'p' || 'q' FROM s.rt) ORDER BY 1");
	REQUIRE(CHECK_COLUMN(result, 0, {",a", "pq"}));

	// the RETURNING list of an INSERT with a pushed down query
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE lt(v VARCHAR)"));
	result = con.Query("INSERT INTO lt SELECT 'p' || 'q' FROM s.rt RETURNING greatest('a'::VARCHAR, v)");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->ColumnName(0) == "greatest(CAST('a' AS VARCHAR), v)");
	result = con.Query("SELECT v FROM lt");
	REQUIRE(CHECK_COLUMN(result, 0, {"SELECT 'pq' AS \"('p' || 'q')\" FROM rt"}));

	// the query of a CREATE TABLE AS
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ct AS SELECT 'p' || 'q' AS v FROM s.rt"));
	result = con.Query("SELECT * FROM ct");
	REQUIRE(CHECK_COLUMN(result, 0, {"SELECT 'pq' AS v FROM rt"}));
}
