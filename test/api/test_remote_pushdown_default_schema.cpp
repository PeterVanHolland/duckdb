#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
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

//! A remote catalog whose default schema is "public" and that also has a schema "main"
class PublicSchemaCatalog : public DuckCatalog {
public:
	explicit PublicSchemaCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

public:
	using DuckCatalog::RemoteExecute;

	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_QUERY_NODE;
	}

	optional<Identifier> GetDefaultSchema() const override {
		return Identifier("public");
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

struct PublicSchemaStorageExtension : StorageExtension {
	PublicSchemaStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, PublicSchemaCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

} // namespace

TEST_CASE("A table name without a schema is pushed down where the binder finds it", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_public", make_shared_ptr<PublicSchemaStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s (TYPE test_public)"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA s.public"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA s.other"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA memory.other"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.public.tbl AS SELECT range AS i FROM range(5)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.main.only_main AS SELECT range AS i FROM range(3)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.other.only_other AS SELECT range AS i FROM range(7)"));

	// with the catalog named the table is in its default schema
	auto result = con.Query("SELECT count(*) FROM s.tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	pushed_nodes.clear();
	REQUIRE_FAIL(con.Query("SELECT count(*) FROM s.only_main"));
	REQUIRE(pushed_nodes.empty());

	// without a catalog it is in a schema of the search path
	REQUIRE_NO_FAIL(con.Query("USE s"));
	result = con.Query("SELECT count(*) FROM tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	result = con.Query("SELECT count(*) FROM other.only_other");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	pushed_nodes.clear();
	REQUIRE_FAIL(con.Query("SELECT count(*) FROM only_other"));
	REQUIRE(pushed_nodes.empty());

	// a name without a schema is pushed for the default schema only, where the remote catalog looks for it
	result = con.Query("SELECT count(*) FROM only_main");
	REQUIRE(CHECK_COLUMN(result, 0, {3}));
	REQUIRE_NO_FAIL(con.Query("USE memory"));
	REQUIRE_NO_FAIL(con.Query("SET search_path = 's.other,s.public'"));
	result = con.Query("SELECT count(*) FROM only_other");
	REQUIRE(CHECK_COLUMN(result, 0, {7}));
	result = con.Query("SELECT count(*) FROM s.only_other");
	REQUIRE(CHECK_COLUMN(result, 0, {7}));
	REQUIRE(pushed_nodes.empty());
	result = con.Query("SELECT count(*) FROM tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));

	// a nested schema with the name of the default schema is not the default schema
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA s.other.public"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.other.public.nested AS SELECT range AS i FROM range(6)"));
	REQUIRE_NO_FAIL(con.Query("SET search_path = 's.other.public'"));
	pushed_nodes.clear();
	result = con.Query("SELECT count(*) FROM nested");
	REQUIRE(CHECK_COLUMN(result, 0, {6}));
	REQUIRE(pushed_nodes.empty());

	// a schema of another catalog in the search path is not looked up in the remote catalog
	REQUIRE_NO_FAIL(con.Query("SET search_path = 'memory.other,s.public'"));
	pushed_nodes.clear();
	REQUIRE_FAIL(con.Query("SELECT count(*) FROM only_other"));
	REQUIRE_FAIL(con.Query("SELECT count(*) FROM other.only_other"));
	REQUIRE(pushed_nodes.empty());
	result = con.Query("SELECT count(*) FROM public.tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));

	// the order of the search path decides between a local and a remote table
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE memory.other.tbl AS SELECT range AS i FROM range(4)"));
	result = con.Query("SELECT count(*) FROM tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {4}));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE memory.main.local_tbl AS SELECT range AS i FROM range(8)"));
	REQUIRE_NO_FAIL(con.Query("SET search_path = 'memory.main,s.public'"));
	result = con.Query("SELECT count(*) FROM local_tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {8}));
	REQUIRE_NO_FAIL(con.Query("SET search_path = 's.public,memory.other'"));
	result = con.Query("SELECT count(*) FROM tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));

	// with two remote catalogs in the search path nothing is pushed
	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS s2 (TYPE test_public)"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA s2.public"));
	REQUIRE_NO_FAIL(con.Query("SET search_path = 's.public,s2.public'"));
	pushed_nodes.clear();
	result = con.Query("SELECT count(*) FROM tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {5}));
	REQUIRE(pushed_nodes.empty());

	// the name of a catalog that stands for its default table is not the name of a table in it
	REQUIRE_NO_FAIL(con.Query("ATTACH 'test' AS d (TYPE test_public, DEFAULT_TABLE 'public.tbl')"));
	REQUIRE_NO_FAIL(con.Query("CREATE SCHEMA d.public"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE d.public.tbl AS SELECT range AS i FROM range(2)"));
	REQUIRE_NO_FAIL(con.Query("USE d"));
	result = con.Query("SELECT count(*) FROM d");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));

	// a name that the binder would refuse as ambiguous does no harm in a CTE that is not used
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE d.public.d AS SELECT range AS i FROM range(3)"));
	REQUIRE_FAIL(con.Query("SELECT count(*) FROM d"));
	result = con.Query("WITH unused AS (SELECT * FROM d) SELECT 1");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
}
