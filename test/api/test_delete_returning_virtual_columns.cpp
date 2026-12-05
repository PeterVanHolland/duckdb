#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog_entry/duck_schema_entry.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

using namespace duckdb;

namespace {

//! A table of another catalog with virtual columns of several types
class ExternalTableEntry : public DuckTableEntry {
public:
	ExternalTableEntry(Catalog &catalog, SchemaCatalogEntry &schema, BoundCreateTableInfo &info)
	    : DuckTableEntry(catalog, schema, info) {
	}

	//! DuckDB's own operators fill the table before it is treated as a table of another catalog
	static bool is_external;

	bool IsDuckTable() const override {
		return !is_external;
	}

	virtual_column_map_t GetVirtualColumns() const override {
		virtual_column_map_t result;
		result.insert(make_pair(COLUMN_IDENTIFIER_ROW_ID, TableColumn("rowid", LogicalType::ROW_TYPE)));
		result.insert(make_pair(VIRTUAL_COLUMN_START, TableColumn("filename", LogicalType::VARCHAR)));
		result.insert(make_pair(VIRTUAL_COLUMN_START + 1, TableColumn("is_new", LogicalType::BOOLEAN)));
		return result;
	}
};

bool ExternalTableEntry::is_external = false;

//! A catalog whose delete does not return rows
class ExternalCatalog : public DuckCatalog {
public:
	explicit ExternalCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

	//! The output of the last delete that was asked to return rows
	vector<LogicalType> returned_types;

	PhysicalOperator &PlanDelete(ClientContext &context, PhysicalPlanGenerator &planner, LogicalDelete &op,
	                             PhysicalOperator &plan) override {
		if (op.return_chunk) {
			returned_types = op.types;
			throw BinderException("RETURNING clause not yet supported for deletion of an external table");
		}
		return DuckCatalog::PlanDelete(context, planner, op, plan);
	}
};

struct ExternalStorageExtension : StorageExtension {
	ExternalStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, ExternalCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

void CreateExternalTable(Connection &con) {
	con.BeginTransaction();
	auto &context = *con.context;
	auto &catalog = Catalog::GetCatalog(context, Identifier("ext"));
	MetaTransaction::Get(context).ModifyDatabase(catalog.GetAttached(), DatabaseModificationType::CREATE_CATALOG_ENTRY);
	auto &schema = catalog.GetSchema(context, Identifier(DEFAULT_SCHEMA)).Cast<DuckSchemaEntry>();
	auto info = make_uniq<CreateTableInfo>(schema, Identifier("tbl"));
	info->columns.AddColumn(ColumnDefinition(Identifier("i"), LogicalType::INTEGER));
	auto bound_info = Binder::CreateBinder(context)->BindCreateTableInfo(std::move(info));
	auto entry = make_uniq<ExternalTableEntry>(catalog, schema, *bound_info);
	schema.AddEntry(catalog.GetCatalogTransaction(context), std::move(entry), OnCreateConflict::ERROR_ON_CONFLICT);
	con.Commit();
}

vector<LogicalType> ReturnedTypes(Connection &con) {
	con.BeginTransaction();
	auto result = Catalog::GetCatalog(*con.context, Identifier("ext")).Cast<ExternalCatalog>().returned_types;
	con.Commit();
	return result;
}

} // namespace

TEST_CASE("DELETE RETURNING names the virtual columns of DuckDB tables only", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "external_test", make_shared_ptr<ExternalStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH '' AS ext (TYPE external_test)"));
	CreateExternalTable(con);
	REQUIRE_NO_FAIL(con.Query("INSERT INTO ext.tbl VALUES (1), (2), (3)"));
	ExternalTableEntry::is_external = true;

	// the catalog refuses the clause for the columns of the table
	for (auto &column : {"i", "*"}) {
		auto result = con.Query(StringUtil::Format("DELETE FROM ext.tbl WHERE i = 1 RETURNING %s", column));
		REQUIRE(result->HasError());
		REQUIRE(StringUtil::Contains(result->GetError(), "not yet supported for deletion of an external table"));
		REQUIRE(ReturnedTypes(con) == vector<LogicalType> {LogicalType::INTEGER});
	}
	// its delete has no virtual columns to return
	for (auto &column : {"rowid", "filename", "is_new", "rowid + 1, i"}) {
		auto result = con.Query(StringUtil::Format("DELETE FROM ext.tbl WHERE i = 1 RETURNING %s", column));
		REQUIRE(result->HasError());
		REQUIRE(result->GetErrorType() == ExceptionType::BINDER);
		REQUIRE(StringUtil::Contains(result->GetError(), "not found in FROM clause"));
	}

	ExternalTableEntry::is_external = false;

	// no row was deleted
	auto result = con.Query("SELECT i FROM ext.tbl ORDER BY i");
	REQUIRE(CHECK_COLUMN(result, 0, {1, 2, 3}));

	// a DuckDB table returns its row ids
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE tbl (i INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO tbl VALUES (1), (2), (3)"));
	result = con.Query("DELETE FROM tbl WHERE i = 2 RETURNING rowid, i");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE(CHECK_COLUMN(result, 1, {2}));
}
