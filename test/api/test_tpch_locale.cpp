#include "catch.hpp"
#include "test_helpers.hpp"

#include <clocale>

using namespace duckdb;

namespace {

//! Sets LC_CTYPE of the process and sets it back
struct CTypeLocale {
	explicit CTypeLocale(const char *name) : previous(std::setlocale(LC_CTYPE, nullptr)) {
		is_set = std::setlocale(LC_CTYPE, name) != nullptr;
	}
	~CTypeLocale() {
		std::setlocale(LC_CTYPE, previous.c_str());
	}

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
		CTypeLocale locale("tr_TR.UTF-8");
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
