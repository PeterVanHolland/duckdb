#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

using namespace duckdb;

namespace {

//! A table with a partition key, a sort key and an option, as a lakehouse catalog has them
class LayoutTableEntry : public DuckTableEntry {
public:
	LayoutTableEntry(Catalog &catalog, SchemaCatalogEntry &schema, BoundCreateTableInfo &info)
	    : DuckTableEntry(catalog, schema, info) {
	}

	unique_ptr<CreateInfo> GetInfo() const override {
		auto result = DuckTableEntry::GetInfo();
		auto &info = result->Cast<CreateTableInfo>();
		info.partition_keys.push_back(make_uniq<ColumnRefExpression>(Identifier("i")));
		info.sort_keys.push_back(make_uniq<ColumnRefExpression>(Identifier("j")));
		info.options["target_file_size"] = ConstantExpression::FromValue(Value("1MB"));
		return result;
	}
};

//! A catalog that takes these clauses and remembers the table it was asked to create
class LayoutCatalog : public DuckCatalog {
public:
	LayoutCatalog(AttachedDatabase &db, bool takes_sort_keys_p) : DuckCatalog(db), takes_sort_keys(takes_sort_keys_p) {
	}

	bool takes_sort_keys;
	string created_table;

	ErrorData SupportsCreateTable(BoundCreateTableInfo &info) override {
		auto &base = info.Base();
		if (!takes_sort_keys && !base.sort_keys.empty()) {
			return ErrorData(ExceptionType::CATALOG, "SORTED BY is not supported for tables in this catalog");
		}
		created_table = base.ToString();
		return ErrorData();
	}
};

struct LayoutStorageExtension : StorageExtension {
	LayoutStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			bool takes_sort_keys = info.path != "no_sort_keys";
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, LayoutCatalog>(db, takes_sort_keys);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

void CreateLayoutTable(Connection &con, const string &catalog_name) {
	con.BeginTransaction();
	auto &context = *con.context;
	auto &catalog = Catalog::GetCatalog(context, Identifier(catalog_name));
	MetaTransaction::Get(context).ModifyDatabase(catalog.GetAttached(), DatabaseModificationType::CREATE_CATALOG_ENTRY);
	auto &schema = catalog.GetSchema(context, Identifier(DEFAULT_SCHEMA)).Cast<DuckSchemaEntry>();
	auto info = make_uniq<CreateTableInfo>(schema, Identifier("tbl"));
	info->columns.AddColumn(ColumnDefinition(Identifier("i"), LogicalType::INTEGER));
	info->columns.AddColumn(ColumnDefinition(Identifier("j"), LogicalType::INTEGER));
	auto bound_info = Binder::CreateBinder(context)->BindCreateTableInfo(std::move(info));
	auto entry = make_uniq<LayoutTableEntry>(catalog, schema, *bound_info);
	schema.AddEntry(catalog.GetCatalogTransaction(context), std::move(entry), OnCreateConflict::ERROR_ON_CONFLICT);
	con.Commit();
}

string CreatedTable(Connection &con) {
	con.BeginTransaction();
	auto result = Catalog::GetCatalog(*con.context, Identifier("target")).Cast<LayoutCatalog>().created_table;
	con.Commit();
	return result;
}

} // namespace

TEST_CASE("COPY FROM DATABASE leaves out the table clauses that the target catalog does not have", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "layout_test", make_shared_ptr<LayoutStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS source"));
	CreateLayoutTable(con, "source");
	REQUIRE_NO_FAIL(con.Query("INSERT INTO source.tbl VALUES (1, 2), (3, 4)"));
	auto result = con.Query("SELECT sql FROM duckdb_tables() WHERE database_name = 'source'");
	REQUIRE(CHECK_COLUMN(result, 0,
	                     {"CREATE TABLE tbl(i INTEGER, j INTEGER) PARTITIONED BY (i) SORTED BY (j) WITH "
	                      "('target_file_size'='1MB');"}));

	SECTION("The target has no such clauses") {
		REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS target"));
		REQUIRE_NO_FAIL(con.Query("COPY FROM DATABASE source TO target"));
		result = con.Query("SELECT sql FROM duckdb_tables() WHERE database_name = 'target'");
		REQUIRE(CHECK_COLUMN(result, 0, {"CREATE TABLE tbl(i INTEGER, j INTEGER);"}));
	}
	SECTION("The target takes the clauses") {
		REQUIRE_NO_FAIL(con.Query("ATTACH '' AS target (TYPE layout_test)"));
		REQUIRE_NO_FAIL(con.Query("COPY FROM DATABASE source TO target"));
		REQUIRE(CreatedTable(con) == "CREATE TABLE \"target\".main.tbl(i INTEGER, j INTEGER) PARTITIONED BY (i) "
		                             "SORTED BY (j) WITH ('target_file_size'='1MB');");
	}
	SECTION("The target takes the clauses except the sort key") {
		REQUIRE_NO_FAIL(con.Query("ATTACH 'no_sort_keys' AS target (TYPE layout_test)"));
		REQUIRE_NO_FAIL(con.Query("COPY FROM DATABASE source TO target"));
		REQUIRE(CreatedTable(con) == "CREATE TABLE \"target\".main.tbl(i INTEGER, j INTEGER) PARTITIONED BY (i) "
		                             "WITH ('target_file_size'='1MB');");
	}
	result = con.Query("SELECT * FROM target.tbl ORDER BY i");
	REQUIRE(CHECK_COLUMN(result, 0, {1, 3}));
	REQUIRE(CHECK_COLUMN(result, 1, {2, 4}));
}
