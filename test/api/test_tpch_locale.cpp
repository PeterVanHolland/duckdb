#include "catch.hpp"
#include "test_helpers.hpp"

#include <clocale>

using namespace duckdb;

namespace {

//! Sets one category of the locale of the process and sets it back
struct ProcessLocale {
	ProcessLocale(int32_t category, const char *name)
	    : category(category), previous(std::setlocale(category, nullptr)) {
		is_set = std::setlocale(category, name) != nullptr;
	}
	~ProcessLocale() {
		std::setlocale(category, previous.c_str());
	}

	int32_t category;
	string previous;
	bool is_set;
};

} // namespace

TEST_CASE("Test TPC-H dbgen with a Turkish LC_CTYPE", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	if (!db.ExtensionIsLoaded("tpch")) {
		return;
	}
	// dbgen runs on the thread that sets LC_CTYPE, workers that exist keep their old case tables
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CALL dbgen(sf=0.01)"));
	{
		// with a Turkish LC_CTYPE tolower('I') need not be 'i'
		ProcessLocale locale(LC_CTYPE, "tr_TR.UTF-8");
		if (!locale.is_set) {
			SKIP_TEST("requires the locale tr_TR.UTF-8");
			return;
		}
		REQUIRE_NO_FAIL(con.Query("CALL dbgen(sf=0.01, suffix='_tr')"));
	}
	for (auto &table : {"region", "nation", "supplier", "customer", "part", "partsupp", "orders", "lineitem"}) {
		auto query = StringUtil::Format("SELECT (SELECT count(*) FROM %s) = (SELECT count(*) FROM %s_tr), "
		                                "(SELECT count(*) FROM (FROM %s EXCEPT FROM %s_tr))",
		                                table, table, table, table);
		auto result = con.Query(query);
		REQUIRE(CHECK_COLUMN(result, 0, {true}));
		REQUIRE(CHECK_COLUMN(result, 1, {0}));
	}
}

TEST_CASE("Test TPC-H dbgen into a renamed column with a Turkish LC_CTYPE", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	if (!db.ExtensionIsLoaded("tpch")) {
		return;
	}
	// dbgen checks the tables on the thread that sets LC_CTYPE
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CALL dbgen(sf=0)"));
	REQUIRE_NO_FAIL(con.Query("ALTER TABLE region RENAME COLUMN r_regionkey TO R_REGIONKEY"));
	{
		ProcessLocale locale(LC_CTYPE, "tr_TR.UTF-8");
		if (!locale.is_set) {
			SKIP_TEST("requires the locale tr_TR.UTF-8");
			return;
		}
		REQUIRE_NO_FAIL(con.Query("CALL dbgen(sf=0.01)"));
	}
	auto result = con.Query("SELECT count(R_REGIONKEY) FROM region");
	REQUIRE(CHECK_COLUMN(result, 0, {5}));
}

TEST_CASE("Test TPC-H dbgen into tables with a foreign key with a Turkish LC_CTYPE", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	if (!db.ExtensionIsLoaded("tpch")) {
		return;
	}
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE region_I (r_regionkey INTEGER PRIMARY KEY, r_name VARCHAR, "
	                          "r_comment VARCHAR)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE nation_I (n_nationkey INTEGER, n_name VARCHAR, "
	                          "n_regionkey INTEGER REFERENCES region_I (r_regionkey), n_comment VARCHAR)"));
	{
		ProcessLocale locale(LC_CTYPE, "tr_TR.UTF-8");
		if (!locale.is_set) {
			SKIP_TEST("requires the locale tr_TR.UTF-8");
			return;
		}
		// nation has more rows and loads first unless dbgen finds its foreign key
		REQUIRE_NO_FAIL(con.Query("CALL dbgen(sf=0.01, suffix='_I')"));
	}
	auto result = con.Query("SELECT (SELECT count(*) FROM region_I), (SELECT count(*) FROM nation_I)");
	REQUIRE(CHECK_COLUMN(result, 0, {5}));
	REQUIRE(CHECK_COLUMN(result, 1, {25}));
}

TEST_CASE("Test TPC-H query 11 with a Turkish LC_NUMERIC", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	if (!db.ExtensionIsLoaded("tpch")) {
		return;
	}
	REQUIRE_NO_FAIL(con.Query("CALL dbgen(sf=0.01)"));
	auto expected = con.Query("PRAGMA tpch(11, sf=0.01)");
	REQUIRE_NO_FAIL(*expected);
	{
		// with a Turkish LC_NUMERIC printf writes a decimal comma
		ProcessLocale locale(LC_NUMERIC, "tr_TR.UTF-8");
		if (!locale.is_set) {
			SKIP_TEST("requires the locale tr_TR.UTF-8");
			return;
		}
		auto result = con.Query("PRAGMA tpch(11, sf=0.01)");
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Equals(*expected));
		result = con.Query("SELECT count(*) FROM tpch_queries(sf=0.1) WHERE query_nr = 11 AND "
		                   "contains(query, ' * 0.0010000000')");
		REQUIRE(CHECK_COLUMN(result, 0, {1}));
	}
}
