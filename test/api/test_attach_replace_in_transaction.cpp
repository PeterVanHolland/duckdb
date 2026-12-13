#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "duckdb/transaction/transaction.hpp"

using namespace duckdb;

namespace {

//! Starts a transaction during catalog loading
class LoadTransactionCatalog : public DuckCatalog {
public:
	LoadTransactionCatalog(AttachedDatabase &db, const string &path_p) : DuckCatalog(db), path(path_p) {
	}

public:
	void FinalizeLoad(optional_ptr<ClientContext> context) override {
		DuckCatalog::FinalizeLoad(context);
		if (!context) {
			return;
		}
		if (path == "lookup" || path == "lookup_fail") {
			// looks at the database that is attached under its name, and starts no transaction
			DatabaseManager::Get(*context).GetDatabase(*context, GetName());
			if (path == "lookup_fail") {
				throw BinderException("This database cannot be loaded");
			}
			return;
		}
		Transaction::Get(*context, *this);
		if (path == "fail") {
			// an error that does not invalidate the transaction
			throw BinderException("This database cannot be loaded");
		}
	}

	bool HasConflictingAttachOptions(const string &, const AttachOptions &) override {
		return true;
	}

private:
	string path;
};

struct LoadTransactionStorageExtension : StorageExtension {
	LoadTransactionStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			auto path = info.path;
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, LoadTransactionCatalog>(db, path);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

} // namespace

TEST_CASE("Replace a database that the transaction has used with one that starts a transaction while it loads",
          "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "load_transaction_test", make_shared_ptr<LoadTransactionStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	Connection other(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'a' AS lake (TYPE load_transaction_test)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE lake.t AS SELECT 1 AS i"));

	// the transaction goes on after the binder error of a failed attach
	REQUIRE_NO_FAIL(con.Query("SET default_transaction_invalidation_policy = 'SYNTACTIC_ERRORS_DO_NOT_INVALIDATE'"));
	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	auto result = con.Query("SELECT i FROM lake.t");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
	REQUIRE_NO_FAIL(con.Query("ATTACH OR REPLACE 'b' AS lake (TYPE load_transaction_test)"));
	// the name is the replacement from here on
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE lake.t AS SELECT 2 AS i"));
	result = con.Query("SELECT i FROM lake.t");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));

	// a replacement that fails to load gives the name back
	REQUIRE_FAIL(con.Query("ATTACH OR REPLACE 'fail' AS lake (TYPE load_transaction_test)"));
	result = con.Query("SELECT i FROM lake.t");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));

	// the transaction keeps the database it has used when another connection replaces it
	REQUIRE_NO_FAIL(other.Query("ATTACH OR REPLACE 'c' AS lake (TYPE load_transaction_test)"));
	result = con.Query("SELECT i FROM lake.t");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	REQUIRE_NO_FAIL(con.Query("COMMIT"));
	REQUIRE_FAIL(con.Query("SELECT i FROM lake.t"));

	// a replacement that looks the replaced database up while it loads still gets the name
	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	REQUIRE_NO_FAIL(con.Query("ATTACH OR REPLACE 'lookup' AS lake (TYPE load_transaction_test)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE lake.t AS SELECT 3 AS i"));
	REQUIRE_NO_FAIL(con.Query("COMMIT"));
	result = con.Query("SELECT i FROM lake.t");
	REQUIRE(CHECK_COLUMN(result, 0, {3}));

	// a failed replacement that looked the attached database up leaves the name with that database
	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	REQUIRE_FAIL(con.Query("ATTACH OR REPLACE 'lookup_fail' AS lake (TYPE load_transaction_test)"));
	REQUIRE_NO_FAIL(other.Query("ATTACH OR REPLACE 'd' AS lake (TYPE load_transaction_test)"));
	result = con.Query("SELECT i FROM lake.t");
	REQUIRE(CHECK_COLUMN(result, 0, {3}));
	REQUIRE_NO_FAIL(con.Query("COMMIT"));
}

TEST_CASE("A transaction keeps a replacement that it has not used when another connection replaces the name", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "load_transaction_test", make_shared_ptr<LoadTransactionStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	Connection other(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'a' AS lake (TYPE load_transaction_test)"));
	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	REQUIRE_NO_FAIL(con.Query("ATTACH OR REPLACE 'b' AS lake (TYPE load_transaction_test)"));
	REQUIRE_NO_FAIL(other.Query("ATTACH OR REPLACE 'c' AS lake (TYPE load_transaction_test)"));
	REQUIRE_NO_FAIL(other.Query("CREATE TABLE lake.t AS SELECT 5 AS i"));

	// the first statement through the name goes to the database that the transaction attached
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE lake.t AS SELECT 2 AS i"));
	auto result = con.Query("SELECT i FROM lake.t");
	REQUIRE(CHECK_COLUMN(result, 0, {2}));
	REQUIRE_NO_FAIL(con.Query("COMMIT"));

	// afterwards the name is the database of the other connection, which the transaction has not changed
	result = con.Query("SELECT i FROM lake.t");
	REQUIRE(CHECK_COLUMN(result, 0, {5}));
}
