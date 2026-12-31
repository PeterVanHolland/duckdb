#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/emptytableref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

bool push_statements = false;
vector<string> pushed_statements;
vector<string> pushed_nodes;

//! A local catalog that accepts statement pushdown while push_statements is set
class TestStatementCatalog : public DuckCatalog {
public:
	explicit TestStatementCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

public:
	using DuckCatalog::RemoteExecute;
	using DuckCatalog::SupportsPushdown;

	bool Supports(RemoteCapability capability) const override {
		return capability == RemoteCapability::IS_REMOTE || capability == RemoteCapability::EXECUTE_QUERY_NODE ||
		       capability == RemoteCapability::EXECUTE_STATEMENT;
	}

	bool SupportsPushdown(const SQLStatement &statement) override {
		return push_statements;
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<QueryNode> node) override {
		pushed_nodes.push_back(node->ToString());
		return Answer(Value::INTEGER(42));
	}

	unique_ptr<TableRef> RemoteExecute(ClientContext &context, unique_ptr<SQLStatement> statement) override {
		pushed_statements.push_back(statement->ToString());
		return Answer(Value("pushed"));
	}

private:
	static unique_ptr<TableRef> Answer(Value value) {
		auto result = make_uniq<SelectNode>();
		result->select_list.push_back(ConstantExpression::FromValue(std::move(value)));
		result->from_table = make_uniq<EmptyTableRef>();
		auto select = make_uniq<SelectStatement>();
		select->node = std::move(result);
		return make_uniq<SubqueryRef>(std::move(select));
	}
};

//! A catalog that also refuses a CREATE TABLE AS that reads one of its views
class TestEntryCatalog : public TestStatementCatalog {
public:
	explicit TestEntryCatalog(AttachedDatabase &db) : TestStatementCatalog(db) {
	}

public:
	using TestStatementCatalog::SupportsPushdown;

	bool SupportsPushdown(ClientContext &context, const SQLStatement &statement) override {
		if (!SupportsPushdown(statement)) {
			return false;
		}
		if (statement.type != StatementType::CREATE_STATEMENT) {
			return true;
		}
		auto &info = *statement.Cast<CreateStatement>().info;
		if (info.type != CatalogType::TABLE_ENTRY || !info.Cast<CreateTableInfo>().query) {
			return true;
		}
		auto &from_table = info.Cast<CreateTableInfo>().query->node->Cast<SelectNode>().from_table;
		if (from_table->type != TableReferenceType::BASE_TABLE) {
			return true;
		}
		auto &table = from_table->Cast<BaseTableRef>().Table();
		EntryLookupInfo lookup(CatalogType::VIEW_ENTRY, QualifiedName(GetName(), Identifier::DefaultSchema(), table));
		auto entry = Catalog::GetEntry(context, lookup, OnEntryNotFound::RETURN_NULL);
		return !entry || entry->type != CatalogType::VIEW_ENTRY;
	}
};

struct TestStatementStorageExtension : StorageExtension {
	TestStatementStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			bool entries = info.path == "entries";
			info.path = IN_MEMORY_PATH;
			if (entries) {
				return make_uniq_base<Catalog, TestEntryCatalog>(db);
			}
			return make_uniq_base<Catalog, TestStatementCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

} // namespace

TEST_CASE("A remote catalog decides about a statement with its entries", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "test_statement", make_shared_ptr<TestStatementStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	pushed_statements.clear();
	pushed_nodes.clear();

	// a catalog that only looks at the statement keeps or takes it as before
	push_statements = false;
	REQUIRE_NO_FAIL(con.Query("ATTACH 'plain' AS p (TYPE test_statement)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE p.tbl (i INTEGER)"));
	REQUIRE(pushed_statements.empty());
	push_statements = true;
	auto result = con.Query("CREATE TABLE p.c_table AS SELECT * FROM p.tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_statements.size() == 1);

	push_statements = false;
	REQUIRE_NO_FAIL(con.Query("ATTACH 'entries' AS s (TYPE test_statement)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.tbl (i INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW s.v AS SELECT i FROM s.tbl"));
	push_statements = true;
	pushed_statements.clear();
	pushed_nodes.clear();

	// a CREATE TABLE AS over a table is pushed as a whole
	result = con.Query("CREATE TABLE s.c_table AS SELECT * FROM s.tbl");
	REQUIRE(CHECK_COLUMN(result, 0, {"pushed"}));
	REQUIRE(pushed_statements.size() == 1);
	REQUIRE(pushed_nodes.empty());

	// over a view the catalog keeps the statement local, and its query is pushed on its own
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE s.c_view AS SELECT * FROM s.v"));
	REQUIRE(pushed_statements.size() == 1);
	REQUIRE(pushed_nodes.size() == 1);
	result = con.Query("SELECT table_name FROM duckdb_tables() WHERE database_name = 's' ORDER BY table_name");
	REQUIRE(CHECK_COLUMN(result, 0, {"c_view", "tbl"}));
}
