#include "catch.hpp"
#include "duckdb/catalog/catalog_transaction.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/secret/secret.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

namespace {

unique_ptr<BaseSecret> CreateRedactTestSecret(ClientContext &context, CreateSecretInput &input) {
	auto secret = make_uniq<KeyValueSecret>(input.scope, input.type, input.provider, input.name);
	secret->TrySetValue("token", input);
	secret->TrySetValue("region", input);
	return std::move(secret);
}

void RegisterRedactTestType(DuckDB &db, identifier_set_t redact_keys) {
	auto &secret_manager = SecretManager::Get(*db.instance);
	SecretType secret_type;
	secret_type.name = "redact_test";
	secret_type.deserializer = KeyValueSecret::Deserialize<KeyValueSecret>;
	secret_type.default_provider = "config";
	secret_type.redact_keys = std::move(redact_keys);
	secret_manager.RegisterSecretType(secret_type);

	CreateSecretFunction function;
	function.secret_type = "redact_test";
	function.provider = "config";
	function.function = CreateRedactTestSecret;
	function.named_parameters["token"] = LogicalType::VARCHAR;
	function.named_parameters["region"] = LogicalType::VARCHAR;
	secret_manager.RegisterSecretFunction(function, OnCreateConflict::ERROR_ON_CONFLICT);
}

unique_ptr<QueryResult> ShownSecret(Connection &con, const string &name, const string &arguments = "") {
	return con.Query("SELECT secret_string FROM duckdb_secrets(" + arguments + ") WHERE name = '" + name + "'");
}

string Prefix(const string &name) {
	return "name=" + name + ";type=redact_test;provider=config;serializable=true;scope;region=eu;";
}

} // namespace

TEST_CASE("The keys that a secret type redacts apply to a secret that was stored without them", "[secret][api]") {
	auto secret_directory = TestCreatePath("secret_type_redact_keys");
	auto set_directory = "SET secret_directory = '" + secret_directory + "'";

	// an earlier version of the type stores the secret without any redaction key
	{
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query(set_directory));
		RegisterRedactTestType(db, {});
		REQUIRE_NO_FAIL(con.Query("CREATE PERSISTENT SECRET stored (TYPE redact_test, TOKEN 'abc', REGION 'eu')"));
		auto result = ShownSecret(con, "stored");
		REQUIRE(CHECK_COLUMN(result, 0, {Value(Prefix("stored") + "token=abc")}));
	}
	// the type is registered with the key before the secret is read, and a new secret is stored with the key
	{
		DBConfig config;
		config.SetOptionByName("allow_unredacted_secrets", true);
		DuckDB db(nullptr, &config);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query(set_directory));
		RegisterRedactTestType(db, {"token"});
		auto result = ShownSecret(con, "stored");
		REQUIRE(CHECK_COLUMN(result, 0, {Value(Prefix("stored") + "token=redacted")}));
		result = ShownSecret(con, "stored", "redact := false");
		REQUIRE(CHECK_COLUMN(result, 0, {Value(Prefix("stored") + "token=abc")}));
		REQUIRE_NO_FAIL(con.Query("CREATE PERSISTENT SECRET created (TYPE redact_test, TOKEN 'def', REGION 'eu')"));
		result = ShownSecret(con, "created");
		REQUIRE(CHECK_COLUMN(result, 0, {Value(Prefix("created") + "token=redacted")}));
	}
	// the new secret keeps the key without the type, the type is registered after the secrets were read
	{
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query(set_directory));
		auto result = ShownSecret(con, "created");
		REQUIRE(CHECK_COLUMN(result, 0, {Value(Prefix("created") + "token=redacted")}));
		result = ShownSecret(con, "stored");
		REQUIRE(CHECK_COLUMN(result, 0, {Value(Prefix("stored") + "token=abc")}));
		RegisterRedactTestType(db, {"token"});
		result = ShownSecret(con, "stored");
		REQUIRE(CHECK_COLUMN(result, 0, {Value(Prefix("stored") + "token=redacted")}));

		// a secret that is registered without the keys of its type
		auto secret = make_uniq<KeyValueSecret>(vector<string>(), "redact_test", "config", "registered");
		secret->secret_map["region"] = Value("eu");
		secret->secret_map["token"] = Value("ghi");
		auto &secret_manager = SecretManager::Get(*db.instance);
		auto transaction = CatalogTransaction::GetSystemTransaction(*db.instance);
		secret_manager.RegisterSecret(transaction, std::move(secret), OnCreateConflict::ERROR_ON_CONFLICT,
		                              SecretPersistType::TEMPORARY);
		result = ShownSecret(con, "registered");
		REQUIRE(CHECK_COLUMN(result, 0, {Value(Prefix("registered") + "token=redacted")}));
	}
}
