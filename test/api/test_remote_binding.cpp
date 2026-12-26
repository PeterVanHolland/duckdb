#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/optimizer/column_origin.hpp"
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
vector<string> binding_pushed_nodes;
idx_t binding_schema_lookups;

//! A local catalog that accepts query node pushdown, rejects MAP values, and answers every pushed node with
//! a single "pushed" row
class BindingTestCatalog : public DuckCatalog {
public:
	explicit BindingTestCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

public:
	using DuckCatalog::RemoteExecute;
	using DuckCatalog::SupportsPushdown;

	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_QUERY_NODE ||
		       capability == RemoteCapability::EXECUTE_STATEMENT;
	}

	bool SupportsPushdown(const ParsedExpression &expression) override {
		return !StringUtil::Contains(StringUtil::Lower(expression.ToString()), "map");
	}

	bool SupportsPushdown(const SQLStatement &statement) override {
		return !StringUtil::Contains(statement.ToString(), "not_pushed");
	}

	optional_ptr<SchemaCatalogEntry> LookupSchema(CatalogTransaction transaction, const EntryLookupInfo &schema_lookup,
	                                              OnEntryNotFound if_not_found) override {
		binding_schema_lookups++;
		return DuckCatalog::LookupSchema(transaction, schema_lookup, if_not_found);
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<SQLStatement> statement) override {
		binding_pushed_nodes.push_back("STATEMENT: " + statement->ToString());
		return PushedResult();
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) override {
		binding_pushed_nodes.push_back(node->ToString());
		return PushedResult();
	}

	static unique_ptr<TableRef> PushedResult() {
		auto result = make_uniq<SelectNode>();
		result->select_list.push_back(ConstantExpression::String("pushed"));
		result->from_table = make_uniq<EmptyTableRef>();
		auto select = make_uniq<SelectStatement>();
		select->node = std::move(result);
		return make_uniq<SubqueryRef>(std::move(select));
	}
};

struct BindingTestStorageExtension : StorageExtension {
	BindingTestStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, BindingTestCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

//! A local catalog that accepts time travel and ignores the requested version
class TimeTravelTestCatalog : public DuckCatalog {
public:
	explicit TimeTravelTestCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

	bool SupportsTimeTravel() const override {
		return true;
	}
};

struct TimeTravelTestStorageExtension : StorageExtension {
	TimeTravelTestStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, TimeTravelTestCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

struct QueryOutcome {
	string result;
	vector<string> pushed;
};

QueryOutcome RunQuery(Connection &con, const string &sql) {
	binding_pushed_nodes.clear();
	auto result = con.Query(sql);
	QueryOutcome outcome;
	outcome.result = result->HasError() ? "ERROR: " + result->GetError() : result->ToString();
	outcome.pushed = binding_pushed_nodes;
	return outcome;
}

//! Runs a statement in a transaction that is rolled back
void CheckStatement(Connection &con, const string &sql, idx_t pushed, const string &error) {
	REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
	auto outcome = RunQuery(con, sql);
	con.Query("ROLLBACK");
	INFO(sql << "\n" << outcome.result);
	REQUIRE(outcome.pushed.size() == pushed);
	REQUIRE(StringUtil::StartsWith(outcome.result, "ERROR") == !error.empty());
	REQUIRE(StringUtil::Contains(outcome.result, error));
}

//! A statement together with the remote queries that are expected to be pushed down for it
struct ExpectedPushdown {
	string sql;
	vector<string> pushed;
	bool error;
};

} // namespace

// The expectations below are the statements pushed down before the pushdown moved from an optimizer pre-pass into the
// binder. Statements that mix remote and local tables must stay local, so nothing is pushed for them
static const vector<ExpectedPushdown> EXPECTED_PUSHDOWN = {
    {R"SQL(SELECT * FROM s.tbl)SQL",
     {
         R"SQL(SELECT * FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT i + 1 FROM s.tbl WHERE i > 1 ORDER BY i LIMIT 2)SQL",
     {
         R"SQL(SELECT (i + 1) FROM tbl WHERE (i > 1) ORDER BY i LIMIT 2)SQL",
     },
     false},
    {R"SQL(SELECT a.i FROM s.tbl a JOIN s.tbl2 b ON a.i = b.i)SQL",
     {
         R"SQL(SELECT a.i FROM (tbl AS a INNER JOIN tbl2 AS b ON ((a.i = b.i))))SQL",
     },
     false},
    {R"SQL(SELECT a.i FROM s.tbl a, s.tbl2 b WHERE a.i = b.i)SQL",
     {
         R"SQL(SELECT a.i FROM tbl AS a , tbl2 AS b WHERE (a.i = b.i))SQL",
     },
     false},
    {R"SQL(SELECT * FROM (SELECT i FROM s.tbl) t WHERE i > 1)SQL",
     {
         R"SQL(SELECT * FROM (SELECT i FROM tbl) AS t WHERE (i > 1))SQL",
     },
     false},
    {R"SQL(SELECT i, count(*) FROM s.tbl GROUP BY i HAVING count(*) > 0)SQL",
     {
         R"SQL(SELECT i, count_star() FROM tbl GROUP BY i HAVING (count_star() > 0))SQL",
     },
     false},
    {R"SQL(SELECT DISTINCT i FROM s.tbl)SQL",
     {
         R"SQL(SELECT DISTINCT i FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl WHERE i = 1 + 1)SQL",
     {
         R"SQL(SELECT * FROM tbl WHERE (i = 2))SQL",
     },
     false},
    {R"SQL(SELECT i, 1 + 1, now() IS NOT NULL FROM s.tbl)SQL",
     {
         R"SQL(SELECT i, 2 AS "(1 + 1)", true AS "(now() IS NOT NULL)" FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT 1, (SELECT 2) FROM s.tbl)SQL",
     {
         R"SQL(SELECT 1, (SELECT 2) FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl, local_tbl)SQL", {}, false},
    {R"SQL(SELECT * FROM s.tbl a JOIN local_tbl b ON a.i = b.i)SQL", {}, false},
    {R"SQL(SELECT * FROM (SELECT i FROM s.tbl) t, local_tbl)SQL", {}, false},
    {R"SQL(SELECT MAP {1: 2} FROM s.tbl)SQL", {}, false},
    {R"SQL(SELECT * FROM s.tbl WHERE i IN (SELECT i FROM s.tbl2))SQL",
     {
         R"SQL(SELECT * FROM tbl WHERE (i = ANY(SELECT i FROM tbl2)))SQL",
     },
     false},
    {R"SQL(SELECT 1)SQL", {}, false},
    {R"SQL(SELECT * FROM local_tbl WHERE i > 0)SQL", {}, false},
    {R"SQL(WITH c AS (SELECT * FROM s.tbl) SELECT * FROM c)SQL",
     {
         R"SQL(WITH c AS (SELECT * FROM tbl) SELECT * FROM c)SQL",
     },
     false},
    {R"SQL(WITH c AS (SELECT * FROM s.tbl) SELECT * FROM c, local_tbl)SQL", {}, false},
    {R"SQL(WITH c AS (SELECT * FROM local_tbl) SELECT * FROM c, s.tbl)SQL", {}, false},
    {R"SQL(WITH c AS MATERIALIZED (SELECT * FROM s.tbl) SELECT * FROM c a JOIN c b USING (i))SQL",
     {
         R"SQL(WITH c AS MATERIALIZED (SELECT * FROM tbl) SELECT * FROM (c AS a INNER JOIN c AS b USING (i)))SQL",
     },
     false},
    {R"SQL(WITH RECURSIVE r(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM r WHERE x < 3) SELECT * FROM r, s.tbl)SQL",
     {
         R"SQL(WITH RECURSIVE r (x) AS ((SELECT 1) UNION ALL (SELECT (x + 1) FROM r WHERE (x < 3))) SELECT * FROM r , tbl)SQL",
     },
     false},
    // without a schema, the pushed reference would bind to a CTE of the same name on the remote
    {R"SQL(WITH tbl AS (SELECT 99 AS i) SELECT i FROM s.tbl)SQL", {}, false},
    {R"SQL(WITH tbl AS (SELECT * FROM s.tbl WHERE i > 2) SELECT count(*) FROM s.tbl)SQL", {}, false},
    {R"SQL(WITH tbl AS (SELECT 99 AS i) SELECT (SELECT max(i) FROM s.tbl))SQL", {}, false},
    // a written schema is kept, so the CTE does not capture it
    {R"SQL(WITH tbl AS (SELECT 99 AS i) SELECT i FROM s.main.tbl)SQL",
     {
         R"SQL(WITH tbl AS (SELECT 99 AS i) SELECT i FROM main.tbl)SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl UNION ALL SELECT * FROM s.tbl2)SQL",
     {
         R"SQL((SELECT * FROM tbl) UNION ALL (SELECT * FROM tbl2))SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl UNION ALL SELECT * FROM local_tbl)SQL",
     {
         R"SQL(SELECT * FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT * FROM local_tbl UNION SELECT * FROM s.tbl ORDER BY 1)SQL", {}, false},
    {R"SQL(SELECT i + 1 FROM s.tbl UNION ALL SELECT i FROM local_tbl ORDER BY 1)SQL", {}, false},
    {R"SQL(SELECT * FROM (SELECT * FROM s.tbl UNION ALL SELECT * FROM s.tbl2) t)SQL",
     {
         R"SQL(SELECT * FROM ((SELECT * FROM tbl) UNION ALL (SELECT * FROM tbl2)) AS t)SQL",
     },
     false},
    {R"SQL(SELECT * FROM (SELECT * FROM s.tbl EXCEPT SELECT * FROM s.tbl2) t, local_tbl)SQL", {}, false},
    {R"SQL(SELECT i, row_number() OVER (ORDER BY i) FROM s.tbl)SQL",
     {
         R"SQL(SELECT i, row_number() OVER (ORDER BY i) FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT i, sum(i) OVER (PARTITION BY i % 2 ORDER BY i) FROM s.tbl QUALIFY i > 1)SQL",
     {
         R"SQL(SELECT i, sum(i) OVER (PARTITION BY (i % 2) ORDER BY i) FROM tbl QUALIFY (i > 1))SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl, range(3))SQL",
     {
         R"SQL(SELECT * FROM tbl , "range"(3))SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl a, LATERAL (SELECT a.i + 1) t(x))SQL",
     {
         R"SQL(SELECT * FROM tbl AS a , LATERAL (SELECT (a.i + 1)) AS t(x))SQL",
     },
     false},
    {R"SQL(SELECT * FROM (VALUES (1), (2)) t(x), s.tbl)SQL",
     {
         R"SQL(SELECT * FROM (SELECT * FROM (VALUES (1), (2)) AS valueslist) AS t(x) , tbl)SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl WHERE i IN (SELECT i FROM local_tbl))SQL", {}, false},
    {R"SQL(SELECT * FROM local_tbl WHERE i IN (SELECT i FROM s.tbl))SQL", {}, false},
    {R"SQL(SELECT * FROM s.tbl a WHERE EXISTS (SELECT 1 FROM s.tbl2 b WHERE b.i = a.i))SQL",
     {
         R"SQL(SELECT * FROM tbl AS a WHERE EXISTS(SELECT 1 FROM tbl2 AS b WHERE (b.i = a.i)))SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl a WHERE EXISTS (SELECT 1 FROM local_tbl b WHERE b.i = a.i))SQL", {}, false},
    {R"SQL(SELECT * FROM local_tbl a WHERE EXISTS (SELECT 1 FROM s.tbl b WHERE b.i = a.i))SQL", {}, false},
    // a branch that is correlated with a local table is not pushed alone
    {R"SQL(SELECT a.i FROM local_tbl a WHERE EXISTS (SELECT b.i FROM s.tbl b WHERE b.i = a.i + 100 UNION ALL SELECT i FROM local_tbl WHERE false))SQL",
     {},
     false},
    {R"SQL(SELECT l.i, t.i AS j FROM local_tbl l, LATERAL (SELECT i FROM s.tbl2 WHERE tbl2.i = l.i + 1 UNION ALL SELECT i FROM local_tbl WHERE false) t)SQL",
     {},
     false},
    // every subquery and join side has its own CTE scope
    {R"SQL(SELECT * FROM (WITH a AS (SELECT 1 AS x) SELECT * FROM a) s1, (WITH b AS (SELECT 2 AS y) SELECT * FROM b) s2)SQL",
     {},
     false},
    {R"SQL(SELECT (SELECT count(*) FROM local_tbl) AS n FROM (WITH local_tbl AS (SELECT * FROM s.tbl) SELECT * FROM local_tbl) r)SQL",
     {},
     false},
    {R"SQL(SELECT (SELECT max(i) FROM s.tbl2 b WHERE b.i <= a.i) FROM s.tbl a)SQL",
     {
         R"SQL(SELECT (SELECT max(i) FROM tbl2 AS b WHERE (b.i <= a.i)) FROM tbl AS a)SQL",
     },
     false},
    {R"SQL(SELECT (SELECT max(i) FROM s.tbl2 b WHERE b.i <= a.i) FROM local_tbl a)SQL", {}, false},
    {R"SQL(SELECT * FROM s.tbl TABLESAMPLE (50 PERCENT))SQL",
     {
         R"SQL(SELECT * FROM tbl TABLESAMPLE System(50.0 PERCENT))SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl a ASOF JOIN s.tbl2 b ON a.i >= b.i)SQL",
     {
         R"SQL(SELECT * FROM (tbl AS a ASOF INNER JOIN tbl2 AS b ON ((a.i >= b.i))))SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl a POSITIONAL JOIN s.tbl2 b)SQL",
     {
         R"SQL(SELECT * FROM (tbl AS a POSITIONAL JOIN tbl2 AS b))SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl a LEFT JOIN s.tbl2 b ON a.i = b.i AND b.i > 1)SQL",
     {
         R"SQL(SELECT * FROM (tbl AS a LEFT JOIN tbl2 AS b ON (((a.i = b.i) AND (b.i > 1)))))SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl a SEMI JOIN s.tbl2 b ON a.i = b.i)SQL",
     {
         R"SQL(SELECT * FROM (tbl AS a SEMI JOIN tbl2 AS b ON ((a.i = b.i))))SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl a NATURAL JOIN s.tbl2 b)SQL",
     {
         R"SQL(SELECT * FROM (tbl AS a NATURAL INNER JOIN tbl2 AS b))SQL",
     },
     false},
    {R"SQL(SELECT * EXCLUDE (i) , 1 AS one FROM s.tbl)SQL",
     {
         R"SQL(SELECT * EXCLUDE (i), 1 AS one FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT t.* FROM s.tbl AS t(j))SQL",
     {
         R"SQL(SELECT t.* FROM tbl AS t(j))SQL",
     },
     false},
    {R"SQL(PIVOT s.tbl ON i USING count(*))SQL", {}, false},
    {R"SQL(SELECT unnest([1, 2, 3]) FROM s.tbl)SQL",
     {
         R"SQL(SELECT unnest("system".main.list_value(1, 2, 3)) FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT i FROM s.tbl ORDER BY i DESC NULLS LAST LIMIT 2 OFFSET 1)SQL",
     {
         R"SQL(SELECT i FROM tbl ORDER BY i DESC NULLS LAST LIMIT 2 OFFSET 1)SQL",
     },
     false},
    {R"SQL(SELECT DISTINCT ON (i % 2) i FROM s.tbl ORDER BY i % 2, i)SQL",
     {
         R"SQL(SELECT DISTINCT ON ((i % 2)) i FROM tbl ORDER BY (i % 2), i)SQL",
     },
     false},
    {R"SQL(SELECT i, count(*) FROM s.tbl GROUP BY ALL ORDER BY ALL)SQL",
     {
         R"SQL(SELECT i, count_star() FROM tbl GROUP BY ALL ORDER BY COLUMNS(*))SQL",
     },
     false},
    {R"SQL(SELECT i, count(*) FROM s.tbl GROUP BY GROUPING SETS ((i), ()))SQL",
     {
         R"SQL(SELECT i, count_star() FROM tbl GROUP BY GROUPING SETS ((i),()))SQL",
     },
     false},
    {R"SQL(SELECT now() - now(), current_setting('threads') > 0, random() < 2 FROM s.tbl)SQL",
     {
         R"SQL(SELECT "system".main."add"("system".main."add"("system".main.to_months(0), "system".main.to_days(0)), "system".main.to_microseconds(CAST(0 AS BIGINT))) AS "(now() - now())", true AS "(current_setting('threads') > 0)", (random() < 2) FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT list_transform([1, 2], x -> x + i) FROM s.tbl)SQL",
     {
         R"SQL(SELECT list_transform("system".main.list_value(1, 2), (x -> (x + i))) FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT i::VARCHAR, CAST(i AS BIGINT), TRY_CAST(i AS TINYINT) FROM s.tbl)SQL",
     {
         R"SQL(SELECT CAST(i AS VARCHAR), CAST(i AS BIGINT), TRY_CAST(i AS TINYINT) FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT CASE WHEN i > 1 THEN 'a' ELSE 'b' END, i BETWEEN 1 AND 2, i IS NULL, i IN (1, 2) FROM s.tbl)SQL",
     {
         R"SQL(SELECT CASE  WHEN ((i > 1)) THEN ('a') ELSE 'b' END, (i BETWEEN 1 AND 2), (i IS NULL), (i IN (1, 2)) FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.tbl WHERE i > 1 AND i < 4 OR i = 0)SQL",
     {
         R"SQL(SELECT * FROM tbl WHERE (((i > 1) AND (i < 4)) OR (i = 0)))SQL",
     },
     false},
    {R"SQL(SELECT s.tbl.i FROM s.tbl)SQL",
     {
         R"SQL(SELECT tbl.i FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT tbl.i FROM s.tbl)SQL",
     {
         R"SQL(SELECT tbl.i FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT s.tbl.* FROM s.tbl)SQL", {}, true},
    {R"SQL(SELECT memory.main.local_tbl.i FROM memory.main.local_tbl, s.tbl)SQL", {}, false},
    {R"SQL(SELECT * FROM s.main.tbl)SQL",
     {
         R"SQL(SELECT * FROM main.tbl)SQL",
     },
     false},
    {R"SQL(SELECT * FROM memory.main.local_tbl)SQL", {}, false},
    {R"SQL(SELECT * FROM local_view)SQL", {}, false},
    {R"SQL(SELECT * FROM s.remote_view)SQL",
     {
         R"SQL(SELECT * FROM remote_view)SQL",
     },
     false},
    {R"SQL(SELECT m(i), m2(i), mt.x FROM s.tbl, mt(3))SQL", {}, true},
    {R"SQL(SELECT * FROM mt(3), s.tbl)SQL", {}, false},
    {R"SQL(SELECT * FROM s.tbl WHERE i > $1)SQL", {}, true},
    {R"SQL(SELECT * FROM s.tbl AT (VERSION => 1))SQL",
     {
         R"SQL(SELECT * FROM tbl AT (VERSION => 1))SQL",
     },
     false},
    {R"SQL(SELECT * FROM 'does_not_exist.csv', s.tbl)SQL", {}, true},
    {R"SQL(SELECT * FROM s.tbl a, s.tbl2 b, local_tbl c WHERE a.i = b.i AND b.i = c.i)SQL", {}, false},
    {R"SQL(SELECT * FROM (SELECT * FROM s.tbl) a JOIN (SELECT * FROM local_tbl) b USING (i))SQL", {}, false},
    {R"SQL(SELECT * FROM (SELECT * FROM s.tbl) a JOIN (SELECT * FROM s.tbl2) b USING (i))SQL",
     {
         R"SQL(SELECT * FROM ((SELECT * FROM tbl) AS a INNER JOIN (SELECT * FROM tbl2) AS b USING (i)))SQL",
     },
     false},
    {R"SQL(SELECT summary FROM (SUMMARIZE s.tbl))SQL", {}, true},
    {R"SQL(SELECT * FROM s.tbl; )SQL",
     {
         R"SQL(SELECT * FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT * FROM s.does_not_exist)SQL", {}, true},
    {R"SQL(SELECT nope FROM s.tbl)SQL",
     {
         R"SQL(SELECT nope FROM tbl)SQL",
     },
     false},
    // DML, DDL and EXPLAIN
    {R"SQL(INSERT INTO s.tbl VALUES (1))SQL",
     {
         R"SQL(INSERT INTO tbl (VALUES (1)))SQL",
     },
     false},
    {R"SQL(INSERT INTO s.tbl SELECT i FROM local_tbl)SQL", {}, false},
    {R"SQL(UPDATE s.tbl SET i = i + 1 WHERE i > 2)SQL",
     {
         R"SQL(UPDATE tbl SET i = (i + 1) WHERE (i > 2))SQL",
     },
     false},
    {R"SQL(DELETE FROM s.tbl WHERE i = 1)SQL",
     {
         R"SQL(DELETE FROM tbl WHERE (i = 1))SQL",
     },
     false},
    {R"SQL(CREATE TABLE s.new_tbl AS SELECT * FROM s.tbl)SQL",
     {
         R"SQL(STATEMENT: CREATE TABLE new_tbl AS SELECT * FROM tbl)SQL",
     },
     false},
    {R"SQL(EXPLAIN SELECT * FROM s.tbl)SQL",
     {
         R"SQL(SELECT * FROM tbl)SQL",
     },
     false},
    // an INSERT nested in a CTE loses the catalog alias as well
    {R"SQL(WITH ins AS (INSERT INTO s.tbl VALUES (42) RETURNING i) SELECT * FROM ins)SQL",
     {
         R"SQL(WITH ins AS (INSERT INTO tbl (VALUES (42)) RETURNING i) SELECT * FROM ins)SQL",
     },
     false},
    {R"SQL(WITH ins AS (INSERT INTO s.main.tbl VALUES (42) RETURNING i) SELECT * FROM ins)SQL",
     {
         R"SQL(WITH ins AS (INSERT INTO main.tbl (VALUES (42)) RETURNING i) SELECT * FROM ins)SQL",
     },
     false},
};

// resolved through the search path of the remote database
static const vector<ExpectedPushdown> EXPECTED_UNQUALIFIED_PUSHDOWN = {
    {R"SQL(SELECT * FROM tbl)SQL",
     {
         R"SQL(SELECT * FROM tbl)SQL",
     },
     false},
    {R"SQL(SELECT * FROM tbl a JOIN tbl2 b USING (i))SQL",
     {
         R"SQL(SELECT * FROM (tbl AS a INNER JOIN tbl2 AS b USING (i)))SQL",
     },
     false},
    {R"SQL(SELECT * FROM tbl, local_tbl)SQL", {}, true},
};

TEST_CASE("The binder pushes down remote statements", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_binding", make_shared_ptr<BindingTestStorageExtension>());
	StorageExtension::Register(config, "test_time_travel", make_shared_ptr<TimeTravelTestStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("CREATE TABLE local_tbl AS SELECT range AS i FROM range(3)"));
	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_binding)"));
	// the setup statements must run on the attached database instead of being pushed down
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl AS SELECT range AS i FROM range(5)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl2 AS SELECT range AS i FROM range(5)"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW local_view AS SELECT * FROM local_tbl"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW s.remote_view AS SELECT * FROM s.tbl"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO m(x) AS x + 1"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO m2(x) AS (SELECT max(i) FROM s.tbl2) + x"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO mt(n) AS TABLE SELECT range AS x FROM range(n)"));
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));

	auto check = [&](const ExpectedPushdown &expected) {
		INFO(expected.sql);
		// every statement runs in a transaction that is rolled back, so all statements see the same data
		REQUIRE_NO_FAIL(con.Query("BEGIN TRANSACTION"));
		auto outcome = RunQuery(con, expected.sql);
		con.Query("ROLLBACK");
		REQUIRE(outcome.pushed == expected.pushed);
		REQUIRE(StringUtil::StartsWith(outcome.result, "ERROR") == expected.error);
	};
	idx_t pushed_statements = 0;
	for (auto &expected : EXPECTED_PUSHDOWN) {
		check(expected);
		pushed_statements += !expected.pushed.empty();
	}
	// guard against the expectations silently degrading to "nothing is pushed"
	REQUIRE(pushed_statements > 30);

	// the pushed statements are really executed by the remote catalog instead of locally
	auto result = con.Query("SELECT * FROM s.tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	result = con.Query("SELECT * FROM s.tbl, local_tbl");
	REQUIRE(result->RowCount() == 15);

	// unqualified names resolve through the search path
	REQUIRE_NO_FAIL(con.Query("USE s"));
	for (auto &expected : EXPECTED_UNQUALIFIED_PUSHDOWN) {
		check(expected);
	}
	// a table found outside the default schema of the remote is not pushed as an unqualified reference
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA s.myschema"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.myschema.t3 AS SELECT 42 AS k"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.main.both_t AS SELECT 1 AS k"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.myschema.both_t AS SELECT 2 AS k"));
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	REQUIRE_NO_FAIL(con.Query("USE s.myschema"));
	check({"SELECT * FROM t3", {}, false});
	// "s.t3" names the catalog and no schema: the pushed "t3" would resolve in the default schema of the remote
	check({"SELECT * FROM s.t3", {}, false});
	check({"SELECT * FROM s.both_t", {}, false});
	check({"INSERT INTO s.t3 VALUES (1)", {}, false});
	check({"UPDATE s.t3 SET k = 1", {}, false});
	check({"DELETE FROM s.t3", {}, false});
	// a schema that is written is pushed along
	check({"SELECT * FROM s.myschema.t3", {"SELECT * FROM myschema.t3"}, false});
	REQUIRE_NO_FAIL(con.Query("USE s"));

	// the default table of a catalog, referenced by the name of the catalog, is not pushed as a table of that name
	REQUIRE_NO_FAIL(con.Query("ATTACH 'test3' AS r (TYPE test_binding, DEFAULT_TABLE 'actual')"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE r.actual AS SELECT 7 AS k"));
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	check({"SELECT * FROM r", {}, false});
	check({"SELECT * FROM r.actual", {"SELECT * FROM actual"}, false});

	// the remote catalog can be bypassed by disabling the optimizer
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	result = con.Query("SELECT count(*) FROM tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {5}));
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));

	// prepared statements
	binding_pushed_nodes.clear();
	auto prepared = con.Prepare("SELECT * FROM s.tbl WHERE i > ?");
	REQUIRE(!prepared->HasError());
	// the remote receives the parameter as a placeholder, at prepare time
	REQUIRE(binding_pushed_nodes == vector<string> {"SELECT * FROM tbl WHERE (i > $1)"});
	for (int32_t value : {1, 3}) {
		result = prepared->Execute(value);
		REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	}

	// a nested schema named like the default schema is not pushed as an unqualified reference
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA s.parent"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA s.parent.main"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.main.both_n AS SELECT 'top-level main' AS k"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.parent.main.both_n AS SELECT 'nested parent.main' AS k"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.parent.main.only_nested AS SELECT 42 AS k"));
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	REQUIRE_NO_FAIL(con.Query("USE s.parent.main"));
	check({"SELECT * FROM only_nested", {}, false});
	check({"SELECT * FROM both_n", {}, false});
	check({"UPDATE both_n SET k = 'updated'", {}, false});
	REQUIRE_NO_FAIL(con.Query("USE s"));

	// an unqualified remote macro is only pushed into the catalog that defines it
	REQUIRE_NO_FAIL(con.Query("ATTACH 'r1' AS r1 (TYPE test_binding)"));
	REQUIRE_NO_FAIL(con.Query("ATTACH 'r2' AS r2 (TYPE test_binding)"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE r1.main.t AS SELECT 1 AS i"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO r1.main.m(x) AS x + 1"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO r2.main.m(x) AS x + 100"));
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	REQUIRE_NO_FAIL(con.Query("SET search_path = 'r2.main,r1.main'"));
	check({"SELECT m(i) AS v FROM t", {}, false});
	check({"SELECT r2.main.m(i) AS v FROM t", {}, false});
	REQUIRE_NO_FAIL(con.Query("SET search_path = 'r1.main,r2.main'"));
	check({"SELECT m(i) AS v FROM t", {"SELECT m(i) AS v FROM t"}, false});
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	REQUIRE_NO_FAIL(con.Query("DROP MACRO r1.main.m"));
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	REQUIRE_NO_FAIL(con.Query("SET search_path = 'r2.main,r1.main'"));
	check({"SELECT m(i) AS v FROM t", {}, false});

	// an unqualified table resolves to the first match in the search path
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE memory.main.tbl AS SELECT range + 10 AS i FROM range(2)"));
	REQUIRE_NO_FAIL(con.Query("SET search_path = 's.main,memory.main'"));
	check({"SELECT * FROM tbl ORDER BY i", {"SELECT * FROM tbl ORDER BY i"}, false});
	REQUIRE_NO_FAIL(con.Query("SET search_path = 'memory.main,s.main'"));
	check({"SELECT * FROM tbl ORDER BY i", {}, false});
	result = con.Query("SELECT * FROM tbl ORDER BY i");
	REQUIRE(CHECK_COLUMN(result, 0, {10, 11}));

	// an unqualified remote macro is only pushed when the remote resolves it in its default schema
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA s.alt"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO s.main.mm(x) AS x + 100"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO s.alt.mm(x) AS x + 1"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO s.alt.only_alt(x) AS x"));
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	REQUIRE_NO_FAIL(con.Query("USE s.alt"));
	check({"SELECT mm(i) AS v FROM (VALUES (1)) AS t(i)", {}, false});
	check({"SELECT only_alt(i) AS v FROM (VALUES (1)) AS t(i)", {}, false});
	REQUIRE_NO_FAIL(con.Query("USE s"));
	check({"SELECT mm(i) AS v FROM (VALUES (1)) AS t(i)",
	       {"SELECT mm(i) AS v FROM (SELECT * FROM (VALUES (1)) AS valueslist) AS t(i)"},
	       false});

	// the AT clause is pushed as written, and binds with the casts of the macros it calls
	REQUIRE_NO_FAIL(con.Query("ATTACH 'tt' AS tt (TYPE test_time_travel)"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE tt.att AS SELECT 1 AS k"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO memory.main.narrow() RETURNS SMALLINT AS 100000"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO s.main.cutoff() RETURNS DATE AS TIMESTAMP '2024-01-02 15:00:00'"));
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	check({"SELECT * FROM tt.att AT (VERSION => memory.main.narrow())", {}, true});
	check({"SELECT * FROM s.tbl AT (TIMESTAMP => s.main.cutoff())",
	       {"SELECT * FROM tbl AT (TIMESTAMP => main.cutoff())"},
	       false});
}

TEST_CASE("A stored query of a remote catalog only names tables of that catalog", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_binding", make_shared_ptr<BindingTestStorageExtension>());
	StorageExtension::Register(config, "test_time_travel", make_shared_ptr<TimeTravelTestStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_binding)"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA s.app"));
	for (auto &table : {"s.tbl", "s.tmp_view", "s.local_tbl", "s.app.orders"}) {
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + string(table) + " AS SELECT 'remote' AS k"));
	}
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW s.existing AS SELECT k FROM s.tbl"));
	// the session has tables of the same names
	for (auto &database : {"app", "ambiguous", "recurring"}) {
		REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS " + string(database)));
	}
	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS versioned (TYPE test_time_travel)"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA memory.ambiguous"));
	REQUIRE_NO_FAIL(con.Query("CREATE TEMP TABLE tbl AS SELECT 'local' AS k"));
	REQUIRE_NO_FAIL(con.Query("CREATE TEMP VIEW tmp_view AS SELECT 'local' AS k"));
	for (auto &table : {"memory.local_tbl", "app.orders", "recurring.tbl", "versioned.local_tbl"}) {
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + string(table) + " AS SELECT 'local' AS k"));
	}

	const vector<string> refused = {
	    "CREATE VIEW s.v AS SELECT k FROM tbl",
	    "CREATE OR REPLACE VIEW s.existing AS SELECT k FROM tbl",
	    "CREATE VIEW IF NOT EXISTS s.v AS SELECT k FROM tbl",
	    "CREATE VIEW s.v WITH (DEFER_BINDING) AS SELECT k FROM tbl",
	    "CREATE VIEW s.v AS SELECT k FROM tmp_view",
	    "CREATE VIEW s.app.v AS SELECT k FROM local_tbl",
	    "CREATE VIEW s.v AS SELECT k FROM memory.main.local_tbl",
	    "CREATE VIEW s.v AS SELECT k FROM app.orders",
	    "CREATE VIEW s.v AS SELECT a.k FROM s.tbl a JOIN tbl b ON a.k <> b.k",
	    "CREATE VIEW s.v AS SELECT k FROM s.tbl WHERE k NOT IN (SELECT k FROM tbl)",
	    "CREATE VIEW s.v AS SELECT unknown_function(k), (SELECT max(k) FROM tbl) FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT k FROM s.tbl UNION ALL SELECT k FROM tbl",
	    "CREATE VIEW s.v AS FROM (PIVOT tbl ON k IN ('local', 'remote') USING count(*))",
	    "CREATE VIEW s.v AS WITH RECURSIVE tbl AS (SELECT 'a' AS k UNION SELECT k FROM main.tbl) SELECT k FROM tbl",
	    "CREATE VIEW s.v AS WITH tbl AS (SELECT 1 AS k) SELECT k FROM recurring.tbl",
	    "CREATE VIEW s.v AS WITH tbl AS (SELECT k FROM tbl) SELECT k FROM tbl",
	    "CREATE VIEW s.v AS WITH a AS (SELECT k FROM tbl), tbl AS (SELECT 1 AS k) SELECT k FROM a",
	    "CREATE VIEW s.v AS WITH RECURSIVE tbl AS (SELECT k FROM tbl UNION SELECT k FROM tbl) SELECT k FROM tbl",
	    "CREATE VIEW s.v AS WITH MACRO m() AS (SELECT max(k) FROM tbl) SELECT m() AS k",
	    "CREATE VIEW s.v AS WITH MACRO m(x) AS (SELECT max(k) FROM tbl) SELECT k.m() AS k FROM s.tbl",
	    "CREATE VIEW s.v AS WITH MACRO current_date() AS (SELECT max(k) FROM tbl) SELECT current_date AS k",
	    "CREATE VIEW s.v AS WITH MACRO m(x) AS max(x) || (SELECT max(k) FROM tbl) SELECT m(k) OVER () FROM s.tbl",
	    "CREATE VIEW s.v AS WITH MACRO m() AS (SELECT max(k) FROM tbl), MACRO m() AS TABLE (SELECT 1 AS k) SELECT m()",
	    "CREATE VIEW s.v AS WITH MACRO m() AS TABLE (FROM tbl), a AS (FROM m()), tbl AS (SELECT 1 AS k) FROM a",
	    "CREATE VIEW s.v AS WITH MACRO m() AS TABLE (FROM tbl) FROM (WITH tbl AS (SELECT 1 AS k) FROM m()), m()",
	    "CREATE VIEW s.v AS WITH MACRO m() AS h(), MACRO h() AS 1 SELECT m() AS k, "
	    "(WITH MACRO h() AS (SELECT max(k) FROM tbl) SELECT m()) AS l",
	    "CREATE VIEW s.v AS WITH MACRO h() AS 1, "
	    "MACRO m(x) AS TABLE (WITH MACRO h() AS (SELECT max(k) FROM tbl) SELECT x) FROM m(h())",
	    "CREATE VIEW s.v AS WITH MACRO m() AS h(), "
	    "MACRO h() AS (WITH MACRO h() AS (SELECT max(k) FROM tbl) SELECT m()) SELECT m() AS k",
	};
	const vector<string> accepted = {
	    "CREATE VIEW s.v AS SELECT k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT k FROM local_tbl",
	    "CREATE VIEW s.v AS SELECT k FROM s.app.orders",
	    "CREATE VIEW s.v AS SELECT table_name AS k FROM information_schema.tables",
	    "CREATE VIEW s.v AS WITH tbl AS (SELECT 1 AS k) SELECT k FROM tbl WHERE k IN (SELECT k FROM tbl)",
	    "CREATE VIEW s.v AS WITH tbl AS (SELECT 1 AS k), a AS (SELECT k FROM tbl) SELECT k FROM a",
	    "CREATE VIEW s.v AS WITH RECURSIVE tbl AS (SELECT 1 AS k UNION ALL SELECT k + 1 FROM tbl WHERE k < 3) FROM tbl",
	    "CREATE VIEW s.v AS WITH RECURSIVE tbl(k, n) USING KEY (k) AS (SELECT 1, 1 UNION SELECT k, n + 1 "
	    "FROM recurring.tbl WHERE n < 3) FROM tbl",
	    "CREATE VIEW s.v AS WITH MACRO m() AS TABLE (FROM tbl) FROM (WITH tbl AS (SELECT 1 AS k) FROM m())",
	    "CREATE VIEW s.v AS WITH MACRO m() AS TABLE (WITH tbl AS (SELECT 1 AS k) FROM tbl) FROM m(), m()",
	};
	const vector<string> without_effect = {
	    "CREATE VIEW IF NOT EXISTS s.existing AS SELECT k FROM tbl",
	    "CREATE VIEW IF NOT EXISTS s.existing WITH (DEFER_BINDING) AS SELECT k FROM tbl",
	};
	auto check = [&](const string &sql, idx_t pushed, const string &error) {
		CheckStatement(con, sql, pushed, error);
	};
	const string foreign_table = "in remote database \"s\" cannot read";
	auto check_views = [&](bool pushdown) {
		for (auto &sql : refused) {
			check(sql, 0, foreign_table);
		}
		for (auto &sql : accepted) {
			check(sql, pushdown ? 1 : 0, "");
		}
		for (auto &sql : without_effect) {
			check(sql, 0, "");
		}
		check("CREATE VIEW memory.v AS SELECT a.k FROM s.tbl a, app.orders b", 0, "");
		REQUIRE_NO_FAIL(con.Query("USE s"));
		check("CREATE VIEW v AS SELECT k FROM tbl", 0, foreign_table);
		REQUIRE_NO_FAIL(con.Query("USE versioned"));
		check("CREATE VIEW s.v AS SELECT k FROM local_tbl AT (VERSION => 1)", 0, foreign_table);
		REQUIRE_NO_FAIL(con.Query("USE memory.ambiguous"));
		check("CREATE VIEW s.v AS SELECT k FROM ambiguous.tbl", 0, "Ambiguous reference");
		check("CREATE VIEW IF NOT EXISTS s.existing AS SELECT k FROM ambiguous.tbl", 0, "");
		REQUIRE_NO_FAIL(con.Query("USE memory"));
	};
	check_views(false);
	check("CREATE VIEW s.v AS WITH MACRO m() AS TABLE (FROM m()) FROM m()", 0, "infinite recursion");
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	check_views(true);

	// the labels of an enum are read once, so the query does not have to run on the remote
	auto outcome = RunQuery(con, "CREATE TYPE s.local_labels AS ENUM (SELECT k FROM tbl)");
	REQUIRE(outcome.pushed.empty());
	outcome = RunQuery(con, "CREATE TYPE s.remote_labels AS ENUM (SELECT k FROM s.tbl)");
	REQUIRE(outcome.pushed == vector<string> {"STATEMENT: CREATE TYPE remote_labels AS ENUM (SELECT k FROM tbl);"});
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	auto result = con.Query("SELECT enum_first(NULL::s.local_labels)");
	REQUIRE(CHECK_COLUMN(result, 0, {"local"}));
}

TEST_CASE("A stored query of a remote catalog only calls functions of that catalog", "[api]") {
	DBConfig config;
	config.SetOptionByName("autoload_known_extensions", true);
	config.SetOptionByName("autoinstall_known_extensions", false);
	config.SetOptionByName("extension_directory", Value(TestCreatePath("remote_binding_extensions")));
	StorageExtension::Register(config, "test_binding", make_shared_ptr<BindingTestStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_binding)"));
	REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS other"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA s.app"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl AS SELECT 'remote' AS k, 'admin' AS \"current_role\""));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW s.existing AS SELECT k FROM s.tbl"));
	for (auto &macro :
	     {"TEMP MACRO own(x) AS 'local'", "TEMP MACRO own_rows() AS TABLE SELECT 'local' AS k",
	      "TEMP MACRO \"current_role\"() AS 'local'", "TEMP MACRO \"^@\"(a, b) AS true", "MACRO memory.initcap(x) AS x",
	      "MACRO memory.s(x) AS x", "MACRO other.far(x) AS x", "MACRO other.far_rows() AS TABLE SELECT 'other' AS k",
	      "MACRO s.shared(x) AS x", "MACRO memory.shared(x) AS 'local'", "MACRO memory.unnest(x) AS x",
	      "MACRO memory.unlist(x) AS TABLE SELECT x AS k"}) {
		REQUIRE_NO_FAIL(con.Query("CREATE " + string(macro)));
	}

	const vector<string> refused = {
	    "CREATE VIEW s.v AS SELECT own(k) AS k FROM s.tbl",
	    "CREATE OR REPLACE VIEW s.existing AS SELECT own(k) AS k FROM s.tbl",
	    "CREATE VIEW IF NOT EXISTS s.v AS SELECT own(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v WITH (DEFER_BINDING) AS SELECT own(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT initcap(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT s(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT other.far(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT other.main.far(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS FROM own_rows()",
	    "CREATE VIEW s.v AS FROM other.far_rows()",
	    "CREATE VIEW s.v AS FROM unlist(['a'])",
	    "CREATE VIEW s.v AS SELECT k FROM unnest([own('a')]) t(k)",
	    "CREATE VIEW s.v AS SELECT unknown_function(k), own(k) FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT k FROM s.tbl WHERE k IN (SELECT own(k) FROM s.tbl)",
	    "CREATE VIEW s.v AS WITH a AS (SELECT own(k) AS k FROM s.tbl) SELECT k FROM a",
	    "CREATE VIEW s.v AS SELECT own(max(k)) OVER () AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT other.main.far(max(k)) OVER () AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT k.own() AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT t.k.own() AS k FROM s.tbl t",
	    "CREATE VIEW s.v AS SELECT app.own() AS k FROM (SELECT k AS app FROM s.tbl)",
	    "CREATE VIEW s.v AS SELECT app.k.own() AS k FROM s.tbl app",
	    "CREATE VIEW s.v AS SELECT list_transform([k], lambda x: x.own()) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT k ^@ 'r' AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT current_role AS k",
	    "CREATE VIEW s.v AS WITH MACRO m(x) AS own(x) SELECT m(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS WITH MACRO m(x) AS h(x), MACRO h(x) AS own(x) SELECT m(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS WITH MACRO m(x, y := own('a')) AS y SELECT m(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS WITH MACRO own(x := own('a')) AS x SELECT own() AS k",
	    "CREATE VIEW s.v AS WITH MACRO m(x) AS (WITH MACRO far(y) AS y SELECT other.far(x)) SELECT m('a') AS k",
	    "CREATE VIEW s.v AS WITH MACRO own_rows(x) AS x SELECT own_rows(k) AS k FROM own_rows()",
	    "CREATE VIEW s.v AS SELECT own(k) AS k, (WITH MACRO own(x) AS x SELECT own('a')) AS l FROM s.tbl",
	};
	const vector<string> accepted = {
	    "CREATE VIEW s.v AS SELECT upper(k) AS k, date_add(DATE '2026-01-01', INTERVAL 1 DAY) AS d FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT shared(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT s.own(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS FROM s.own_rows()",
	    "CREATE VIEW s.v AS SELECT t.current_role AS k FROM s.tbl t",
	    "CREATE VIEW s.v AS SELECT unnest([k]) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS WITH MACRO own(x) AS x SELECT own(k) AS k, k.own() AS l, (SELECT own('a')) AS m FROM s.tbl",
	    "CREATE VIEW s.v AS WITH MACRO m(x) AS own(x), MACRO own(x) AS x, MACRO d(x := own('a')) AS x SELECT m(k), d() "
	    "FROM s.tbl",
	    "CREATE VIEW s.v AS WITH MACRO m(x) AS (WITH MACRO own(y) AS y SELECT own(x)) SELECT m(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS WITH MACRO own_rows() AS TABLE (SELECT 1 AS k) FROM own_rows()",
	    "CREATE VIEW s.v AS WITH MACRO unused(x) AS own(x) SELECT k FROM s.tbl",
	};
	// only the remote knows these functions, "host" is also one of an extension that cannot be loaded
	const vector<string> remote_only = {
	    "CREATE VIEW s.v AS SELECT unknown_function(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT host(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT s.app.own(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT other.own(k) AS k FROM s.tbl",
	    "CREATE VIEW s.v AS SELECT app.own(max(k)) OVER () AS k, other.far(max(k)) OVER () AS l FROM s.tbl",
	    "CREATE VIEW s.v AS FROM app.own_rows()",
	};
	auto check_views = [&](bool pushdown) {
		for (auto &sql : refused) {
			CheckStatement(con, sql, 0, "in remote database \"s\" cannot call");
		}
		for (auto &sql : accepted) {
			CheckStatement(con, sql, pushdown ? 1 : 0, "");
		}
		for (auto &sql : remote_only) {
			CheckStatement(con, sql, pushdown ? 1 : 0, pushdown ? "" : "Error: ");
		}
		CheckStatement(con, "CREATE VIEW IF NOT EXISTS s.existing AS SELECT own(k) AS k FROM s.tbl", 0, "");
		CheckStatement(con, "CREATE VIEW memory.v AS SELECT own('a') AS k", 0, "");
	};
	check_views(false);
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	check_views(true);

	// the remote is not asked for a function that the session does not have
	auto count_lookups = [&](const string &sql) {
		binding_schema_lookups = 0;
		CheckStatement(con, sql, 1, "");
		return binding_schema_lookups;
	};
	REQUIRE(count_lookups("CREATE VIEW s.v AS SELECT upper(k) AS k, k.lower() AS l FROM s.tbl") ==
	        count_lookups("CREATE VIEW s.v AS SELECT k FROM s.tbl"));

	// the labels of an enum are read once, so the query does not have to run on the remote
	auto outcome = RunQuery(con, "CREATE TYPE s.local_labels AS ENUM (SELECT own(k) FROM s.tbl)");
	INFO(outcome.result);
	REQUIRE(outcome.pushed.empty());
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	auto result = con.Query("SELECT enum_first(NULL::s.local_labels)");
	REQUIRE(CHECK_COLUMN(result, 0, {"local"}));
}

TEST_CASE("A definition of a remote catalog only calls functions of that catalog", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_binding", make_shared_ptr<BindingTestStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_binding)"));
	REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS other"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl (k VARCHAR, r STRUCT(a VARCHAR), n STRUCT(a VARCHAR)[])"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.indexed (k VARCHAR)"));
	REQUIRE_NO_FAIL(con.Query("CREATE INDEX existing ON s.indexed (k)"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW s.tbl_view AS SELECT k FROM s.tbl"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE local_tbl (k VARCHAR)"));
	for (auto &macro : {"TEMP MACRO own(x) AS concat('local ', x)", "MACRO other.far(x) AS concat('other ', x)",
	                    "MACRO s.own(x) AS concat('remote ', x)", "MACRO memory.shared(x) AS concat('local ', x)",
	                    "MACRO s.shared(x) AS concat('remote ', x)", "MACRO other.upper(x) AS 'other'",
	                    "TEMP MACRO user() AS 'local'"}) {
		REQUIRE_NO_FAIL(con.Query("CREATE " + string(macro)));
	}

	const vector<string> refused = {
	    "CREATE TABLE s.t (k VARCHAR DEFAULT own('a'))",
	    "CREATE TABLE IF NOT EXISTS s.t (k VARCHAR DEFAULT own('a'))",
	    "CREATE OR REPLACE TABLE s.tbl (k VARCHAR DEFAULT own('a'))",
	    "CREATE TABLE s.t (k VARCHAR DEFAULT shared('a'))",
	    "CREATE TABLE s.t (k VARCHAR DEFAULT other.far('a'))",
	    "CREATE TABLE s.t (k VARCHAR, CHECK (own(k) <> 'a'))",
	    "CREATE TABLE s.t (k VARCHAR, l VARCHAR AS (own(k)))",
	    "CREATE TABLE s.t (k VARCHAR, l VARCHAR AS (k.own()))",
	    "CREATE TABLE s.t (s VARCHAR, k VARCHAR AS (s.own()))",
	    "CREATE TABLE s.t (k VARCHAR[] DEFAULT list_transform(['a'], lambda s: s.own()))",
	    "ALTER TABLE s.tbl ALTER COLUMN k SET DEFAULT own('a')",
	    "ALTER TABLE s.tbl ALTER COLUMN k TYPE VARCHAR USING own(k)",
	    "ALTER TABLE s.tbl ALTER COLUMN k TYPE VARCHAR USING s.own(k)",
	    "ALTER TABLE s.tbl ADD COLUMN IF NOT EXISTS l VARCHAR DEFAULT own('a')",
	    "ALTER TABLE s.tbl_view ADD COLUMN IF NOT EXISTS k VARCHAR DEFAULT own('a')",
	    "ALTER TABLE s.tbl ADD COLUMN r.b VARCHAR DEFAULT own('a')",
	    "ALTER TABLE s.tbl ADD COLUMN IF NOT EXISTS k.a VARCHAR DEFAULT own('a')",
	    "ALTER TABLE s.tbl ADD CHECK (own(k) <> 'a')",
	    "CREATE INDEX idx ON s.tbl (own(k))",
	    "CREATE MACRO s.m(x) AS own(x)",
	    "CREATE MACRO s.m(x) AS x, (x, y) AS (WITH MACRO h(z) AS own(z) SELECT h(y))",
	    "CREATE MACRO s.m(x := own('a')) AS x",
	    "CREATE MACRO s.m() AS TABLE SELECT own(k) AS k FROM s.tbl",
	    "CREATE MACRO s.m() AS TABLE (SELECT 1), (x) AS TABLE WITH MACRO h() AS own(x) SELECT h()",
	    "CREATE MACRO s.m(x) AS own(x) -> 'a'",
	    "CREATE MACRO s.m(x) AS list_transform(x, lambda s: s.own())",
	    "CREATE MACRO s.m(x) AS list_transform(x, lambda user: alias.user)",
	    "CREATE MACRO s.m(x) AS list_transform(x, lambda other: other.far('a'))",
	    "CREATE VIEW s.v AS SELECT list_transform(['a'], lambda s: s.own()) AS k",
	};
	// with the expressions that the remote receives
	const vector<pair<string, string>> accepted = {
	    {"CREATE TABLE s.t (k VARCHAR DEFAULT upper('a'), CHECK (lower(k) <> 'a'))",
	     "DEFAULT(upper('a')), CHECK((lower(k) != 'a'))"},
	    {"CREATE TABLE s.t (k VARCHAR DEFAULT s.own('a'), l VARCHAR AS (s.main.own(k)), CHECK (s.own(k) <> 'a'))",
	     "DEFAULT(own('a')), l VARCHAR GENERATED ALWAYS AS(main.own(k)), CHECK((own(k) != 'a'))"},
	    {"CREATE TABLE IF NOT EXISTS s.tbl (k VARCHAR DEFAULT own('a'))", "DEFAULT(own('a'))"},
	    {"ALTER TABLE s.tbl ALTER COLUMN k SET DEFAULT s.own('a')", "SET DEFAULT own('a')"},
	    {"ALTER TABLE s.tbl ALTER COLUMN k TYPE VARCHAR USING upper(k)", "USING upper(k)"},
	    {"ALTER TABLE s.tbl ADD COLUMN IF NOT EXISTS k VARCHAR DEFAULT own('a')", "DEFAULT own('a')"},
	    {"ALTER TABLE s.tbl ADD COLUMN IF NOT EXISTS r.a VARCHAR DEFAULT own('a')", "DEFAULT(own('a'))"},
	    {"ALTER TABLE s.tbl ADD COLUMN IF NOT EXISTS n.list.a VARCHAR DEFAULT own('a')", "DEFAULT(own('a'))"},
	    {"ALTER TABLE s.tbl ADD COLUMN IF NOT EXISTS n.element.a VARCHAR DEFAULT own('a')", "DEFAULT(own('a'))"},
	    {"ALTER TABLE s.tbl ADD COLUMN r.b VARCHAR DEFAULT s.own('a')", "DEFAULT(own('a'))"},
	    {"CREATE INDEX idx ON s.tbl (s.own(k))", "(own(k))"},
	    {"CREATE INDEX IF NOT EXISTS existing ON s.indexed (own(k))", "(own(k))"},
	    {"CREATE MACRO s.m(x) AS s.own(x)", "AS (own(x))"},
	    {"CREATE MACRO IF NOT EXISTS s.shared(x) AS own(x)", "AS (own(x))"},
	    {"CREATE MACRO s.m(x) AS [s.own(x), list_transform([x], lambda s, main: s.main.own(s))[1]]", "main.own(s)"},
	    {"CREATE MACRO s.m(x) AS list_transform(x, lambda other: other.upper())", "other.upper()"},
	    {"CREATE MACRO s.m(x) AS list_transform(x, lambda user: upper(user))", "upper("},
	    {"CREATE MACRO s.m() AS (WITH MACRO far(x) AS x SELECT list_transform(['a'], lambda other: other.far()))",
	     "other.far()"},
	    {"CREATE MACRO s.m(x) AS (WITH MACRO h() AS (WITH MACRO far(x) AS x "
	     "SELECT list_transform(x, lambda other: other.far())) SELECT h())",
	     "other.far()"},
	    {"CREATE MACRO s.m() AS (WITH MACRO h() AS 1 SELECT h()), "
	     "(x) AS (WITH local_tbl AS (SELECT x AS k), MACRO h() AS (SELECT k FROM local_tbl) SELECT h())",
	     "FROM local_tbl"},
	    {"CREATE MACRO s.m(s) AS s -> s.own('a')", "(s -> own('a'))"},
	};
	const string foreign_function = "in remote database \"s\" cannot call";
	auto check_hint = [&](const string &sql, bool can_qualify) {
		CheckStatement(con, sql, 0,
		               can_qualify ? "qualify the name with \"s\" to call a function of the remote database"
		                           : "use the expression of the macro instead");
	};
	auto check_definitions = [&](bool pushdown) {
		for (auto &sql : refused) {
			CheckStatement(con, sql, 0, foreign_function);
		}
		for (auto &entry : accepted) {
			CheckStatement(con, entry.first, pushdown ? 1 : 0, "");
			if (pushdown) {
				REQUIRE_THAT(binding_pushed_nodes[0], Catch::Contains(entry.second));
			}
		}
		CheckStatement(
		    con, "CREATE MACRO s.m() AS TABLE FROM local_tbl", 0,
		    "in remote database \"s\" cannot read \"local_tbl\" of database \"memory\" - qualify the name with "
		    "\"s\" to read a table of the remote database");
		CheckStatement(con, "CREATE TABLE memory.t (k VARCHAR DEFAULT own('a'))", 0, "");
		CheckStatement(con, "ALTER TABLE IF EXISTS s.missing ALTER COLUMN k SET DEFAULT own('a')", 0, "");

		check_hint("CREATE TABLE s.t (k VARCHAR DEFAULT own('a'))", pushdown);
		check_hint("ALTER TABLE s.tbl ALTER COLUMN k SET DEFAULT own('a')", pushdown);
		check_hint("ALTER TABLE s.tbl ALTER COLUMN k TYPE VARCHAR USING own(k)", false);
		check_hint("CREATE TABLE s.t (s VARCHAR DEFAULT own('a'))", false);
		check_hint("CREATE TABLE s.not_pushed (k VARCHAR DEFAULT own('a'))", false);
		check_hint("CREATE VIEW s.not_pushed AS SELECT own('a') AS k", true);
	};
	check_definitions(false);
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	check_definitions(true);

	// a call on a column or on a parameter keeps its name
	const vector<string> kept = {
	    "CREATE TABLE s.t (s VARCHAR, k VARCHAR AS (s.upper()))",
	    "CREATE TABLE s.t (k VARCHAR[] DEFAULT list_transform(['a'], lambda s: s.upper()))",
	    "ALTER TABLE s.tbl ALTER COLUMN k TYPE VARCHAR USING s.upper()",
	    "ALTER TABLE s.tbl ADD CHECK (s.upper() <> 'a')",
	};
	for (auto &sql : kept) {
		CheckStatement(con, sql, 1, "");
		REQUIRE_THAT(binding_pushed_nodes[0], Catch::Contains("s.upper()"));
	}

	// the table is looked up in the database that it is created in
	REQUIRE_NO_FAIL(con.Query("CREATE TEMP TABLE t (k VARCHAR)"));
	REQUIRE_NO_FAIL(con.Query("USE s"));
	CheckStatement(con, "CREATE TABLE IF NOT EXISTS t (k VARCHAR DEFAULT own('a'))", 0, foreign_function);

	// a definition that is not stored can hold a name that the session cannot resolve
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA memory.other"));
	CheckStatement(con, "ALTER TABLE s.tbl ADD COLUMN IF NOT EXISTS k VARCHAR DEFAULT other.far('a')", 1, "");

	// an index is checked against the database of its table
	REQUIRE_NO_FAIL(con.Query("CREATE INDEX idx ON memory.local_tbl (k)"));
	REQUIRE_NO_FAIL(con.Query("SET search_path = 'memory.main,s.main'"));
	CheckStatement(con, "CREATE INDEX idx ON tbl (own(k))", 0, foreign_function);
	CheckStatement(con, "CREATE INDEX IF NOT EXISTS idx ON tbl (own(k))", 0, foreign_function);
}

TEST_CASE("Time travel scans cannot prove that a column has the current table's complete key domain",
          "[api][optimizer]") {
	DBConfig config;
	StorageExtension::Register(config, "test_time_travel", make_shared_ptr<TimeTravelTestStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH 'tt' AS tt (TYPE test_time_travel)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE tt.keys AS SELECT i AS k FROM range(4) t(i)"));

	auto current = TestExtractPlan(con, "SELECT k FROM tt.keys");
	auto historical = TestExtractPlan(con, "SELECT k FROM tt.keys AT (VERSION => 1)");
	REQUIRE(ColumnOriginHelper::GetTableColumnOrigin(*current, 0));
	REQUIRE_FALSE(ColumnOriginHelper::GetTableColumnOrigin(*historical, 0));
}
