#include "catch.hpp"
#include "duckdb/common/render_tree.hpp"
#include "duckdb/common/tree_renderer.hpp"
#include "duckdb/common/tree_renderer/base_tree_renderer.hpp"
#include "duckdb/main/settings.hpp"
#include "test_helpers.hpp"

#include <clocale>

using namespace duckdb;
using namespace std;

namespace {

//! Gives the process the LC_NUMERIC of the first locale of a list that the machine has
class NumericLocale {
public:
	explicit NumericLocale(const duckdb::vector<string> &names) : previous(setlocale(LC_NUMERIC, nullptr)) {
		for (auto &name : names) {
			if (setlocale(LC_NUMERIC, name.c_str())) {
				decimal_point = localeconv()->decimal_point;
				break;
			}
		}
	}
	~NumericLocale() {
		setlocale(LC_NUMERIC, previous.c_str());
	}

public:
	//! Empty when the machine has none of the locales
	string decimal_point;

private:
	string previous;
};

string RenderTiming(const string &format, const string &timing) {
	RenderTree tree(1, 1);
	InsertionOrderPreservingMap<string> extra_text;
	extra_text[RenderTreeNode::TIMING] = timing;
	tree.SetNode(0, 0, make_uniq<RenderTreeNode>("SEQ_SCAN", std::move(extra_text)));
	StringTreeRenderer result;
	TreeRenderer::CreateRenderer(format)->ToStream(tree, result);
	if (format != "html") {
		return result.str();
	}
	// the page is large, the timing of the node is enough
	auto &page = result.str();
	auto start = page.find("\"timing\":");
	REQUIRE(start != string::npos);
	return page.substr(start, page.find_first_of(",}", start) - start);
}

bool UsesIndexScan(Connection &con) {
	auto plan = con.Query("EXPLAIN ANALYZE SELECT sum(v) FROM integers WHERE k < 50");
	REQUIRE_NO_FAIL(*plan);
	return StringUtil::Contains(plan->ToString(), "Index Scan");
}

//! Results that depend on a written or parsed decimal separator
duckdb::vector<string> NumberResults(Connection &con) {
	duckdb::vector<string> results;
	const char *queries[] = {
	    "SELECT printf('%a|%A|%#a|%.3a', 1.5, 0.1, 1.0, 2.75), format('{:a}|{:12a}|', -2.75, 1.5)",
	    "SELECT printf('%.18f|%.25f|%.2f', 1.5, 12345.678, 1e22), format('{:,.20f}', 1234567.5)",
	    "SELECT printf('%.18e|%.20g|%#.20g|%.19E', 1.5, 0.1, 1.5, 123456.789), format('{:.25e}', 1.5)",
	    // ties are rounded by the C library
	    "SELECT printf('%.2f|%.1f|%#.0f|%.1g|%#.1g|%#.0e', 0.125, 0.25, 2.5, 2.5, 2.5, 2.5), format('{:.2f}', 0.125)"};
	for (auto &query : queries) {
		auto result = con.Query(query);
		REQUIRE_NO_FAIL(*result);
		results.push_back(result->ToString());
	}
	results.push_back(Value::DOUBLE(Settings::Get<IndexScanPercentageSetting>(*con.context)).ToString());
	results.push_back(UsesIndexScan(con) ? "index scan" : "no index scan");
	for (auto &format : {"text", "html"}) {
		for (auto &timing : {"0.25s", "12.5s", ""}) {
			results.push_back(RenderTiming(format, timing));
		}
	}
	return results;
}

void CheckNumericLocale(const duckdb::vector<string> &names, idx_t minimum_separator_size) {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE integers AS SELECT range AS k, range % 7 AS v FROM range(100000)"));
	REQUIRE_NO_FAIL(con.Query("CREATE INDEX integers_index ON integers(k)"));
	// 50 rows are an index scan only by the percentage, which is 100 rows
	REQUIRE_NO_FAIL(con.Query("SET index_scan_max_count = 1"));
	REQUIRE(UsesIndexScan(con));
	// what the C library writes without the locale
	auto result = con.Query("SELECT printf('%.3a|%.1a|%.1A|%.0a|%.0A|%#.0a', 2.75, 1.625, 1.625, 1.0, 1.0, 1.0), "
	                        "printf('%.18f|%.18e|%#.19g|%#.0f', 1.5, 1.5, 2.0, 1e22)");
	REQUIRE(CHECK_COLUMN(result, 0, {"0x1.600p+1|0x1.ap+0|0X1.AP+0|0x1p+0|0X1P+0|0x1.p+0"}));
	REQUIRE(CHECK_COLUMN(
	    result, 1, {"1.500000000000000000|1.500000000000000000e+00|2.000000000000000000|10000000000000000000000."}));
	REQUIRE(RenderTiming("html", "0.25s") == "\"timing\":0.25");
	REQUIRE(RenderTiming("html", "") == "\"timing\":0.0");
	auto expected = NumberResults(con);

	NumericLocale locale(names);
	if (locale.decimal_point == "." || locale.decimal_point.size() < minimum_separator_size) {
		WARN("this machine has no locale with such a decimal separator");
		return;
	}
	auto results = NumberResults(con);
	REQUIRE(results.size() == expected.size());
	for (idx_t i = 0; i < results.size(); i++) {
		CHECK(results[i] == expected[i]);
	}
}

} // namespace

TEST_CASE("A decimal comma of the process locale stays out of results", "[api]") {
	CheckNumericLocale({"de_DE.UTF-8", "de_DE", "de-DE", "fr_FR.UTF-8", "nl_NL.UTF-8"}, 1);
}

TEST_CASE("A decimal separator of several bytes of the process locale stays out of results", "[api]") {
	CheckNumericLocale({"ps_AF.UTF-8", "ps_AF", "fa_IR.UTF-8"}, 2);
}
