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

TEST_CASE("Constant-folded integers keep their type with a remote catalog attached", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_pushdown", make_shared_ptr<TestPushdownStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_pushdown)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fold_types AS SELECT 32767::SMALLINT AS sm, 250::UTINYINT AS ut, "
	                          "3000000000::UBIGINT AS ub, 1::SMALLINT AS one"));

	// a folded integer is not a literal that takes the type of the column beside it
	pushed_nodes.clear();
	auto result = con.Query("SELECT CAST(1 AS INTEGER) + sm, typeof(CAST(1 AS INTEGER) + sm) FROM fold_types");
	REQUIRE(CHECK_COLUMN(result, 0, {32768}));
	REQUIRE(CHECK_COLUMN(result, 1, {"INTEGER"}));
	result = con.Query("SELECT (1 + 1) + sm, CAST(1 AS INTEGER) - ut FROM fold_types");
	REQUIRE(CHECK_COLUMN(result, 0, {32769}));
	REQUIRE(CHECK_COLUMN(result, 1, {-249}));
	result = con.Query("SELECT typeof(CAST(3000000000 AS BIGINT) + ub), typeof(abs(-5) + sm) FROM fold_types");
	REQUIRE(CHECK_COLUMN(result, 0, {"HUGEINT"}));
	REQUIRE(CHECK_COLUMN(result, 1, {"INTEGER"}));
	result = con.Query("SELECT typeof(CASE WHEN sm > 0 THEN 1 + 1 ELSE sm END), typeof(coalesce(1 + 1, sm)), "
	                   "typeof([1 + 1, sm]) FROM fold_types");
	REQUIRE(CHECK_COLUMN(result, 0, {"INTEGER"}));
	REQUIRE(CHECK_COLUMN(result, 1, {"INTEGER"}));
	REQUIRE(CHECK_COLUMN(result, 2, {"INTEGER[]"}));
	// the type decides the value of a cast to BIT
	result = con.Query("SELECT (CAST(1 AS INTEGER) + one)::BIT::VARCHAR FROM fold_types");
	REQUIRE(CHECK_COLUMN(result, 0, {"00000000000000000000000000000010"}));
	// a folded select list entry that is used through its alias
	result = con.Query("SELECT 1 + 1 AS a, typeof(a + one) FROM fold_types");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	REQUIRE(CHECK_COLUMN(result, 1, {"INTEGER"}));

	// literals, and expressions that the binder turns into a constant, still take the type of the column
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO one_literal() AS 1"));
	REQUIRE_NO_FAIL(con.Query("SET VARIABLE one_variable = 1"));
	result = con.Query("SELECT typeof(1 + sm), typeof(-1 + sm), typeof(3000000000 + ub), typeof(one_literal() + sm), "
	                   "typeof(getvariable('one_variable') + sm) FROM fold_types");
	REQUIRE(CHECK_COLUMN(result, 0, {"SMALLINT"}));
	REQUIRE(CHECK_COLUMN(result, 1, {"SMALLINT"}));
	REQUIRE(CHECK_COLUMN(result, 2, {"UBIGINT"}));
	REQUIRE(CHECK_COLUMN(result, 3, {"SMALLINT"}));
	REQUIRE(CHECK_COLUMN(result, 4, {"SMALLINT"}));

	// the folded root expression keeps its name and its type
	result = con.Query("SELECT column_name, column_type FROM (DESCRIBE SELECT 1 + 1)");
	REQUIRE(CHECK_COLUMN(result, 0, {"(1 + 1)"}));
	REQUIRE(CHECK_COLUMN(result, 1, {"INTEGER"}));
	REQUIRE(pushed_nodes.empty());

	// a pushed query node holds the folded integers with their type, the literals of the statement stay literals
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.fold_types AS SELECT 32767::SMALLINT AS sm, '2' AS vc"));
	pushed_nodes.clear();
	result = con.Query("SELECT CAST(1 AS INTEGER) + sm AS w, (1 + 1) + sm AS x, 1 + sm AS z FROM s.fold_types "
	                   "WHERE sm > 5 * 2 AND sm <> 2");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_nodes.size() == 1);
	auto pushed = pushed_nodes[0];
	REQUIRE(StringUtil::Contains(pushed, "(CAST(1 AS INTEGER) + sm) AS w"));
	REQUIRE(StringUtil::Contains(pushed, "(CAST(2 AS INTEGER) + sm) AS x"));
	REQUIRE(StringUtil::Contains(pushed, "(1 + sm) AS z"));
	REQUIRE(StringUtil::Contains(pushed, "(sm > CAST(10 AS INTEGER))"));
	REQUIRE(StringUtil::Contains(pushed, "(sm != 2)"));
	// a DuckDB that runs the pushed node computes the columns of the statement
	REQUIRE_NO_FAIL(con.Query("USE s"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'remote_pushdown'"));
	result = con.Query("SELECT w, typeof(w), x, typeof(x) FROM (" + pushed + ")");
	REQUIRE(CHECK_COLUMN(result, 0, {32768}));
	REQUIRE(CHECK_COLUMN(result, 1, {"INTEGER"}));
	REQUIRE(CHECK_COLUMN(result, 2, {32769}));
	REQUIRE(CHECK_COLUMN(result, 3, {"INTEGER"}));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = ''"));
	REQUIRE_NO_FAIL(con.Query("USE memory"));

	// the other folded values are written as before
	pushed_nodes.clear();
	result = con.Query("SELECT upper('a') || vc AS y, length('abc') + sm AS v, 1 = 1 AS t, abs(-1.5) + sm AS d "
	                   "FROM s.fold_types");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_nodes.size() == 1);
	REQUIRE(StringUtil::Contains(pushed_nodes[0], "('A' || vc) AS y"));
	REQUIRE(StringUtil::Contains(pushed_nodes[0], "(CAST(3 AS BIGINT) + sm) AS v"));
	REQUIRE(StringUtil::Contains(pushed_nodes[0], "true AS t"));
	REQUIRE(StringUtil::Contains(pushed_nodes[0], "(1.5 + sm) AS d"));
}

TEST_CASE("An integer variable is bound the same with a remote catalog attached", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_pushdown", make_shared_ptr<TestPushdownStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_pushdown)"));
	const string columns = "SELECT 32767::SMALLINT AS sm, 1::SMALLINT AS one";
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fold_variables AS " + columns));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.fold_variables AS " + columns));
	REQUIRE_NO_FAIL(con.Query("SET VARIABLE big_variable = 1::BIGINT"));

	// the variable is a literal for the binder, on the local table and on the remote one
	pushed_nodes.clear();
	for (auto &table : {"fold_variables", "s.fold_variables"}) {
		auto from = " FROM " + string(table);
		auto result = con.Query("SELECT typeof(getvariable('big_variable') + sm), "
		                        "(getvariable('big_variable') + one)::BIT::VARCHAR, "
		                        "typeof(coalesce(getvariable('big_variable'), sm))" +
		                        from);
		REQUIRE(CHECK_COLUMN(result, 0, {"SMALLINT"}));
		REQUIRE(CHECK_COLUMN(result, 1, {"0000000000000010"}));
		REQUIRE(CHECK_COLUMN(result, 2, {"SMALLINT"}));
		result = con.Query("SELECT getvariable('big_variable') + sm" + from);
		REQUIRE(result->HasError());
		REQUIRE(StringUtil::Contains(result->GetError(), "Overflow in addition of INT16"));
		result = con.Query("SELECT one" + from + " WHERE getvariable('big_variable') + one = 2");
		REQUIRE(CHECK_COLUMN(result, 0, {1}));
		// also through an alias of the select list
		result = con.Query("SELECT getvariable('big_variable') AS v, typeof(v), typeof(v + one)" + from);
		REQUIRE(CHECK_COLUMN(result, 0, {1}));
		REQUIRE(CHECK_COLUMN(result, 1, {"BIGINT"}));
		REQUIRE(CHECK_COLUMN(result, 2, {"SMALLINT"}));
	}
	REQUIRE(pushed_nodes.empty());

	// a value that has a literal of its type, and a NULL, are folded
	REQUIRE_NO_FAIL(con.Query("SET VARIABLE int_variable = 1"));
	REQUIRE_NO_FAIL(con.Query("SET VARIABLE wide_variable = 3000000000"));
	REQUIRE_NO_FAIL(con.Query("SET VARIABLE null_variable = NULL::BIGINT"));
	auto result = con.Query("SELECT getvariable('int_variable') + sm AS a, getvariable('wide_variable') + sm AS b, "
	                        "getvariable('null_variable') + sm AS c FROM s.fold_variables");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_nodes.size() == 1);
	REQUIRE(StringUtil::Contains(pushed_nodes[0], "(1 + sm) AS a"));
	REQUIRE(StringUtil::Contains(pushed_nodes[0], "(3000000000 + sm) AS b"));
	REQUIRE(StringUtil::Contains(pushed_nodes[0], "(CAST(NULL AS BIGINT) + sm) AS c"));
}
