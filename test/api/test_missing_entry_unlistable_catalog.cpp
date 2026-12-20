#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

enum class ListingFailure { NONE, IO, INTERRUPT, INTERNAL, FATAL };

//! Simulate an extension whose schemas cannot be listed, as with a server that is gone
class UnlistableCatalog : public DuckCatalog {
public:
	explicit UnlistableCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

	ListingFailure failure = ListingFailure::NONE;

	void ScanSchemas(ClientContext &context, std::function<void(SchemaCatalogEntry &)> callback) override {
		switch (failure) {
		case ListingFailure::NONE:
			return DuckCatalog::ScanSchemas(context, callback);
		case ListingFailure::IO:
			throw IOException("The schemas of this database cannot be listed");
		case ListingFailure::INTERRUPT:
			throw InterruptException();
		case ListingFailure::INTERNAL:
			throw InternalException("The listing of this database is broken");
		case ListingFailure::FATAL:
			throw FatalException("The listing of this database is fatal");
		}
	}
};

struct UnlistableStorageExtension : StorageExtension {
	UnlistableStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, UnlistableCatalog>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

void SetListingFailure(Connection &con, const string &name, ListingFailure failure) {
	con.BeginTransaction();
	Catalog::GetCatalog(*con.context, Identifier(name)).Cast<UnlistableCatalog>().failure = failure;
	con.Commit();
}

void CheckError(Connection &con, const string &query, const vector<string> &expected) {
	INFO(query);
	auto result = con.Query(query);
	REQUIRE_FAIL(result);
	INFO(result->GetError());
	for (auto &part : expected) {
		REQUIRE(StringUtil::Contains(result->GetError(), part));
	}
}

} // namespace

TEST_CASE("A missing entry keeps its error beside a database that cannot be listed", "[api][catalog]") {
	DBConfig config;
	StorageExtension::Register(config, "unlistable_test", make_shared_ptr<UnlistableStorageExtension>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	vector<string> names {"first", "second", "third"};
	for (auto &name : names) {
		REQUIRE_NO_FAIL(con.Query("ATTACH '' AS " + name + " (TYPE unlistable_test)"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + name + ".only_there (i INTEGER)"));
	}

	SECTION("The other databases are still searched") {
		// one of the databases is listed before the two others, whatever the order
		for (auto &unlistable : names) {
			SetListingFailure(con, unlistable, ListingFailure::IO);
			CheckError(con, "SELECT * FROM no_such_table", {"Table with name no_such_table does not exist"});
			CheckError(con, "SELECT no_such_function(1)",
			           {"Scalar Function with name no_such_function does not exist"});
			CheckError(con, "DROP TABLE no_such_table", {"Table with name no_such_table does not exist"});
			vector<string> suggestions;
			for (auto &name : names) {
				if (name != unlistable) {
					suggestions.push_back(name + ".only_there");
				}
			}
			CheckError(con, "SELECT * FROM only_there", suggestions);
			// a listing of every database still fails
			CheckError(con, "SELECT count(*) FROM duckdb_tables()", {"The schemas of this database cannot be listed"});
			SetListingFailure(con, unlistable, ListingFailure::NONE);
		}
	}
	SECTION("An interrupt ends the statement") {
		SetListingFailure(con, "second", ListingFailure::INTERRUPT);
		CheckError(con, "SELECT * FROM no_such_table", {"INTERRUPT Error"});
	}
#ifndef DUCKDB_CRASH_ON_ASSERT
	SECTION("An internal error is reported") {
		SetListingFailure(con, "second", ListingFailure::INTERNAL);
		CheckError(con, "SELECT * FROM no_such_table", {"The listing of this database is broken"});
	}
#endif
	SECTION("A fatal error is reported") {
		SetListingFailure(con, "second", ListingFailure::FATAL);
		CheckError(con, "SELECT * FROM no_such_table", {"The listing of this database is fatal"});
	}
}
