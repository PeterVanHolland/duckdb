#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/function/replacement_scan.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"

using namespace duckdb;

static unique_ptr<TableRef> ReplaceNameOfApplication(ClientContext &context, ReplacementScanInput &input,
                                                     optional_ptr<ReplacementScanData>) {
	auto name = ReplacementScan::GetFullPath(input);
	if (name == "sales.refused") {
		throw InvalidInputException("the application refuses this name");
	}
	if (!StringUtil::StartsWith(name, "sales.") || input.table_name == "sales.csv") {
		return nullptr;
	}
	Parser parser(context);
	parser.ParseQuery("SELECT '" + name + "' AS name");
	auto result =
	    make_uniq<SubqueryRef>(unique_ptr_cast<SQLStatement, SelectStatement>(std::move(parser.statements[0])));
	if (name == "sales.file") {
		result->alias = "file";
	}
	return std::move(result);
}

TEST_CASE("A view keeps a name that only a replacement scan of the application knows", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto scan = make_shared_ptr<ReplacementScan>(ReplaceNameOfApplication);
	ClientConfig::GetConfig(*con.context).replacement_scans.push_back(std::move(scan));
	REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS sales"));

	for (string name : {"sales.frame", "sales.eu.frame"}) {
		for (string mode : {"", "WITH (DEFER_BINDING) "}) {
			REQUIRE_NO_FAIL(con.Query("CREATE OR REPLACE VIEW sales.v " + mode + "AS SELECT frame.name FROM " + name));
			auto result = con.Query("FROM sales.v");
			REQUIRE(CHECK_COLUMN(result, 0, {name}));
		}
	}

	// the name of a file as one identifier leads to another scan
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW sales.not_a_file AS FROM sales.csv"));
	auto result = con.Query("FROM sales.not_a_file");
	REQUIRE(CHECK_COLUMN(result, 0, {"sales.csv"}));

	// a scan that answers both forms alike reads a file, only a view that comes from storage stays as written
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW sales.file_view AS FROM sales.file"));
	result = con.Query("SELECT contains(sql, 'FROM \"sales.file\"') FROM duckdb_views() WHERE view_name = 'file_view'");
	REQUIRE(CHECK_COLUMN(result, 0, {true}));
	con.context->RunFunctionInTransaction([&] {
		auto &schema = Catalog::GetCatalog(*con.context, "sales").GetSchema(*con.context, "main");
		auto info = CreateViewInfo::FromCreateView(*con.context, schema, "CREATE VIEW v AS SELECT * FROM sales.file");
		REQUIRE(info->query->ToString() == "SELECT * FROM sales.file");
	});

	// a system table goes before the scan
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW sales.built_in AS SELECT table_name FROM sales.information_schema.tables"));

	// a name that the scan refuses can still become a table
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW sales.later WITH (DEFER_BINDING) AS FROM sales.refused"));
	result = con.Query("CREATE VIEW sales.now AS FROM sales.refused");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "the application refuses this name"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE sales.refused AS SELECT 'table' AS name"));
	result = con.Query("FROM sales.later");
	REQUIRE(CHECK_COLUMN(result, 0, {"table"}));
}
