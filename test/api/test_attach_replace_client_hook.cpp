#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"
#include "duckdb/storage/storage_extension.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

namespace {

//! Is replaced when the client of the statement sees a secret with the path as its name
class SecretPathCatalog : public DuckCatalog {
public:
	explicit SecretPathCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

public:
	bool HasConflictingAttachOptionsForClient(ClientContext &context, const string &path,
	                                          const AttachOptions &) override {
		auto transaction = CatalogTransaction::GetSystemCatalogTransaction(context);
		return SecretManager::Get(context).GetSecretByName(transaction, path) != nullptr;
	}
};

//! Only has the hook without a client, and is kept where the hook of the base class replaces
class AlwaysKeptCatalog : public DuckCatalog {
public:
	explicit AlwaysKeptCatalog(AttachedDatabase &db) : DuckCatalog(db) {
	}

public:
	bool HasConflictingAttachOptions(const string &, const AttachOptions &) override {
		return false;
	}
};

template <class CATALOG>
struct InMemoryStorageExtension : StorageExtension {
	InMemoryStorageExtension() {
		attach = [](optional_ptr<StorageExtensionInfo>, ClientContext &, AttachedDatabase &db, const string &,
		            AttachInfo &info, AttachOptions &) -> unique_ptr<Catalog> {
			info.path = IN_MEMORY_PATH;
			return make_uniq_base<Catalog, CATALOG>(db);
		};
		create_transaction_manager = [](optional_ptr<StorageExtensionInfo>, AttachedDatabase &db,
		                                Catalog &) -> unique_ptr<TransactionManager> {
			return make_uniq<DuckTransactionManager>(db);
		};
	}
};

Value LakeOid(Connection &con) {
	auto result = con.Query("SELECT database_oid FROM duckdb_databases() WHERE database_name = 'lake'");
	REQUIRE_NO_FAIL(*result);
	auto chunk = result->Fetch();
	REQUIRE(chunk);
	return chunk->GetValue(0, 0);
}

} // namespace

TEST_CASE("ATTACH OR REPLACE asks the attached catalog with the client of the statement", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "secret_path_test",
	                           make_shared_ptr<InMemoryStorageExtension<SecretPathCatalog>>());
	DuckDB db(nullptr, &config);
	Connection con(db);
	Connection other(db);
	const string replace = "ATTACH OR REPLACE 'lake_path' AS lake (TYPE secret_path_test)";

	REQUIRE_NO_FAIL(con.Query("ATTACH 'lake_path' AS lake (TYPE secret_path_test)"));
	auto oid = LakeOid(con);

	// no secret with the path as its name: the attached database is kept
	REQUIRE_NO_FAIL(con.Query(replace));
	REQUIRE(LakeOid(con) == oid);

	// a secret that only the transaction of the other connection sees
	REQUIRE_NO_FAIL(other.Query("BEGIN"));
	REQUIRE_NO_FAIL(other.Query("CREATE SECRET lake_path (TYPE http, BEARER_TOKEN 'token')"));
	REQUIRE_NO_FAIL(con.Query(replace));
	REQUIRE(LakeOid(con) == oid);

	// the statement of the client that sees it replaces
	REQUIRE_NO_FAIL(other.Query(replace));
	auto other_oid = LakeOid(other);
	REQUIRE(other_oid != oid);
	REQUIRE_NO_FAIL(other.Query("COMMIT"));

	// and so does the statement of the first client once the secret is committed
	REQUIRE_NO_FAIL(con.Query(replace));
	REQUIRE(LakeOid(con) != other_oid);
}

TEST_CASE("ATTACH OR REPLACE asks a catalog that only has the hook without a client", "[api]") {
	DBConfig config;
	StorageExtension::Register(config, "always_kept_test",
	                           make_shared_ptr<InMemoryStorageExtension<AlwaysKeptCatalog>>());
	DuckDB db(nullptr, &config);
	Connection con(db);

	REQUIRE_NO_FAIL(con.Query("ATTACH 'lake_path' AS lake (TYPE always_kept_test)"));
	auto oid = LakeOid(con);
	REQUIRE_NO_FAIL(con.Query("ATTACH OR REPLACE 'lake_path' AS lake (TYPE always_kept_test)"));
	REQUIRE(LakeOid(con) == oid);
}
