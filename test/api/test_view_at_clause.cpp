#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

using namespace duckdb;

namespace {

//! A catalog with time travel where the schema "s" AT (VERSION => 1) is the schema "s_v1"
class VersionedCatalog : public DuckCatalog {
public:
	explicit VersionedCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

	bool SupportsTimeTravel() const override {
		return true;
	}

	optional_ptr<SchemaCatalogEntry> LookupSchema(CatalogTransaction transaction, const EntryLookupInfo &lookup,
	                                              OnEntryNotFound if_not_found) override {
		auto at_clause = lookup.GetAtClause();
		if (!at_clause) {
			return DuckCatalog::LookupSchema(transaction, lookup, if_not_found);
		}
		Identifier versioned_name(lookup.GetEntryName() + "_v" + at_clause->GetValue().ToString());
		EntryLookupInfo versioned_lookup(CatalogType::SCHEMA_ENTRY, QualifiedName(versioned_name));
		return DuckCatalog::LookupSchema(transaction, versioned_lookup, if_not_found);
	}
};

struct VersionedStorageExtension : StorageExtension {
	VersionedStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, VersionedCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

} // namespace

TEST_CASE("A view that is read AT a version calls the functions of that version", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "versioned_test", make_shared_ptr<VersionedStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH 'versioned' AS ver (TYPE versioned_test)"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO plain(x) AS x + 7"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE plain_table AS SELECT 1 AS i"));

	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA ver.s_v1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ver.s_v1.t AS SELECT 1 AS i"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO ver.s_v1.m(x) AS x + 1"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO ver.s_v1.tm(x) AS TABLE SELECT x + 1 AS j"));
	REQUIRE_NO_FAIL(con.Query("CREATE TYPE ver.s_v1.mood AS ENUM ('old')"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA ver.s"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ver.s.t AS SELECT range AS i FROM range(1, 3)"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO ver.s.m(x) AS x + 100"));
	REQUIRE_NO_FAIL(con.Query("CREATE MACRO ver.s.tm(x) AS TABLE SELECT x + 100 AS j"));
	REQUIRE_NO_FAIL(con.Query("CREATE TYPE ver.s.mood AS ENUM ('new', 'old')"));
	// the views of version 1 are bound in the current schema when they are created
	for (auto &schema : {"s", "s_v1"}) {
		auto create = "CREATE MACRO ver." + string(schema);
		REQUIRE_NO_FAIL(con.Query(create + ".dropped(x) AS x * 2"));
		// a macro with the name of a function of the system catalog
		REQUIRE_NO_FAIL(con.Query(create + ".sign(x) AS x + 1000"));
	}
	for (auto &schema : {"s", "s_v1"}) {
		REQUIRE_NO_FAIL(con.Query("CREATE MACRO ver." + string(schema) + ".calls_sign(x) AS ver.s.sign(x)"));
		auto create = "CREATE VIEW ver." + string(schema);
		REQUIRE_NO_FAIL(
		    con.Query(create + ".v AS SELECT i, ver.s.m(i) AS a, abs(-i) AS b, plain(i) AS c FROM ver.s.t"));
		REQUIRE_NO_FAIL(con.Query(create + ".v_table_macro AS SELECT j FROM ver.s.tm(10)"));
	}
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW ver.s_v1.v_dropped AS SELECT ver.s.dropped(i) AS a FROM ver.s.t"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW ver.s_v1.v_nested AS SELECT ver.s.calls_sign(i) AS a FROM ver.s.t"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW ver.s_v1.v_type AS SELECT enum_range(NULL::ver.s.mood)::VARCHAR AS r"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW ver.s_v1.v_plain_table AS SELECT i FROM memory.main.plain_table"));
	// an aggregate function that only the current schema has
	con.BeginTransaction();
	auto &context = *con.context;
	auto &versioned = Catalog::GetCatalog(context, Identifier("ver"));
	MetaTransaction::Get(context).ModifyDatabase(context, versioned.GetAttached(),
	                                             DatabaseModificationType::CREATE_CATALOG_ENTRY);
	auto &system_min =
	    Catalog::GetEntry<AggregateFunctionCatalogEntry>(context, QualifiedName("system", "main", "min"));
	CreateAggregateFunctionInfo min_info(system_min.functions);
	min_info.internal = false;
	min_info.SetQualification(Identifier("ver"), Identifier("s"));
	versioned.CreateFunction(context, min_info);
	con.Commit();
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW ver.s_v1.v_window AS SELECT ver.s.min(i) OVER () AS a FROM ver.s.t"));
	REQUIRE_NO_FAIL(con.Query("DROP MACRO ver.s.dropped"));
	REQUIRE_NO_FAIL(con.Query("DROP MACRO ver.s.sign"));

	auto result = con.Query("SELECT * FROM ver.s.v ORDER BY i");
	REQUIRE(result->RowCount() == 2);
	REQUIRE(CHECK_COLUMN(result, 0, {1, 2}));
	REQUIRE(CHECK_COLUMN(result, 1, {101, 102}));
	REQUIRE(CHECK_COLUMN(result, 2, {1, 2}));
	REQUIRE(CHECK_COLUMN(result, 3, {8, 9}));
	result = con.Query("SELECT * FROM ver.s.v_table_macro");
	REQUIRE(result->RowCount() == 1);
	REQUIRE(CHECK_COLUMN(result, 0, {110}));

	result = con.Query("SELECT * FROM ver.s.v AT (VERSION => 1)");
	REQUIRE(result->RowCount() == 1);
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE(CHECK_COLUMN(result, 1, {2}));
	// functions of catalogs without time travel have one version
	REQUIRE(CHECK_COLUMN(result, 2, {1}));
	REQUIRE(CHECK_COLUMN(result, 3, {8}));
	result = con.Query("SELECT * FROM ver.s.v_table_macro AT (VERSION => 1)");
	REQUIRE(result->RowCount() == 1);
	REQUIRE(CHECK_COLUMN(result, 0, {11}));
	result = con.Query("SELECT * FROM ver.s.v_dropped AT (VERSION => 1)");
	REQUIRE(result->RowCount() == 1);
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	// the body of a macro is qualified at the version as well
	result = con.Query("SELECT * FROM ver.s.v_nested AT (VERSION => 1)");
	REQUIRE(result->RowCount() == 1);
	REQUIRE(CHECK_COLUMN(result, 0, {1001}));
	result = con.Query("SELECT * FROM ver.s.v_type AT (VERSION => 1)");
	REQUIRE(result->RowCount() == 1);
	REQUIRE(CHECK_COLUMN(result, 0, {"[old]"}));

	result = con.Query("SELECT * FROM ver.s.v_plain_table AT (VERSION => 1)");
	REQUIRE_FAIL(result);
	REQUIRE(StringUtil::Contains(result->GetError(), "Catalog type does not support time travel"));

	// the session finds the aggregate of the current schema, the view of version 1 does not
	REQUIRE_NO_FAIL(con.Query("USE ver"));
	result = con.Query("SELECT * FROM ver.s.v_window AT (VERSION => 1)");
	REQUIRE_FAIL(result);
	REQUIRE(StringUtil::Contains(result->GetError(), "Aggregate Function with name min does not exist"));
}
