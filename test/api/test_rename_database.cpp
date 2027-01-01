#include "catch.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/function/table/simple_table_function.hpp"
#include "duckdb/main/appender.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension_manager.hpp"
#include "duckdb/parser/parser_extension.hpp"
#include "duckdb/transaction/transaction.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

//! Another connection renames a to a_now and b to a
static void MoveNames(DatabaseInstance &db) {
	Connection other(db);
	REQUIRE_NO_FAIL(other.Query("ALTER DATABASE a SET ALIAS TO a_now"));
	REQUIRE_NO_FAIL(other.Query("ALTER DATABASE b SET ALIAS TO a"));
}

//! Registers move_names(), which moves the names while it is bound, and move_names_at_runtime()
static void RegisterMoveNames(DuckDB &db) {
	ExtensionInfo extension_info {};
	ExtensionActiveLoad load_info {*db.instance, extension_info, "rename_database_test", ""};
	ExtensionLoader loader {load_info};
	loader.RegisterFunction(SimpleTableFunction::Create(
	    "move_names", {}, {},
	    [&db](ClientContext &, TableFunctionBindInput &, child_list_t<LogicalType> &columns) {
		    MoveNames(*db.instance);
		    columns = {{"i", LogicalType::INTEGER}};
		    return make_uniq<SimpleBindData>();
	    },
	    [](ClientContext &, const SimpleBindData &, RowAppender &rows) { rows.Append(100); }));
	loader.RegisterFunction(SimpleTableFunction::Create("move_names_at_runtime", {{"i", LogicalType::INTEGER}},
	                                                    [&db](ClientContext &, RowAppender &rows) {
		                                                    MoveNames(*db.instance);
		                                                    rows.Append(1);
	                                                    }));
}

//! Attaches a, whose table has the value 1, and b with the value 7
static void AttachDatabases(Connection &con, const string &path_of_b = ":memory:") {
	for (string name : {"a", "b"}) {
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + (name == "a" ? string(":memory:") : path_of_b) + "' AS " + name));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + name + ".t AS SELECT " + (name == "a" ? "1" : "7") + " AS i"));
		REQUIRE_NO_FAIL(con.Query("CREATE VIEW " + name + ".v AS SELECT i FROM t"));
	}
}

//! Runs the statement in a transaction that uses both databases
static duckdb::unique_ptr<QueryResult> RunInTransaction(Connection &con, const string &sql) {
	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	REQUIRE_NO_FAIL(con.Query("SELECT * FROM a.t, b.t"));
	return con.Query(sql);
}

TEST_CASE("A database that gets the name of another one while a statement is bound is refused", "[api]") {
	for (string sql : {"UPDATE b.t SET i = moved.i FROM move_names() moved", "SELECT v.i FROM b.v, move_names()"}) {
		DuckDB db(nullptr);
		Connection con(db);
		RegisterMoveNames(db);
		AttachDatabases(con);
		auto result = RunInTransaction(con, sql);
		REQUIRE_FAIL(result);
		REQUIRE(StringUtil::Contains(result->GetError(), "refers to a different database in this transaction"));
		REQUIRE_NO_FAIL(con.Query("ROLLBACK"));

		result = con.Query("SELECT x.i, y.i FROM a_now.v x, a.v y");
		REQUIRE(CHECK_COLUMN(result, 0, {1}));
		REQUIRE(CHECK_COLUMN(result, 1, {7}));
	}
}

TEST_CASE("A database whose name another one gets while a statement is bound is used as before", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterMoveNames(db);
	AttachDatabases(con);
	auto result = RunInTransaction(con, "UPDATE a.t SET i = v.i + moved.i FROM a.v, move_names() moved");
	REQUIRE_NO_FAIL(*result);
	REQUIRE_NO_FAIL(con.Query("COMMIT"));

	result = con.Query("SELECT x.i, y.i FROM a_now.v x, a.v y");
	REQUIRE(CHECK_COLUMN(result, 0, {101}));
	REQUIRE(CHECK_COLUMN(result, 1, {7}));
}

TEST_CASE("A database whose name the transaction uses for another one is not started", "[api]") {
	DuckDB db(nullptr);
	Connection con(db), other(db);
	AttachDatabases(con);
	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	REQUIRE_NO_FAIL(con.Query("SELECT i FROM a.t"));
	MoveNames(*db.instance);
	auto &context = *con.context;
	auto moved = DatabaseManager::Get(context).GetDatabase(Identifier("a"));
	REQUIRE_THROWS_WITH(Transaction::Get(context, *moved),
	                    Catch::Matchers::Contains("was already used by a different database"));
	REQUIRE(!Transaction::TryGet(context, *moved));
	// the transaction ends without the database, which is gone by then
	moved.reset();
	REQUIRE_NO_FAIL(other.Query("DETACH a"));
	REQUIRE_NO_FAIL(con.Query("ROLLBACK"));
}

TEST_CASE("Two databases of a statement are not recorded under one name", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	AttachDatabases(con);
	con.context->RunFunctionInTransaction([&]() {
		auto &context = *con.context;
		auto &a = Catalog::GetCatalog(context, Identifier("a"));
		auto &b = Catalog::GetCatalog(context, Identifier("b"));
		StatementProperties properties;
		properties.RegisterDBRead(a, context);
		properties.RegisterDBModify(a, context, DatabaseModificationType::INSERT_DATA);
		MoveNames(*db.instance);
		REQUIRE_THROWS(properties.RegisterDBRead(b, context));
		REQUIRE_THROWS(properties.RegisterDBModify(b, context, DatabaseModificationType::INSERT_DATA));
	});
}

TEST_CASE("A foreign key is verified in its own database when the names move while the statement runs", "[api]") {
	for (bool valid : {false, true}) {
		DuckDB db(nullptr);
		Connection con(db);
		RegisterMoveNames(db);
		AttachDatabases(con);
		for (string name : {"a", "b"}) {
			REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + name + ".p(id INTEGER PRIMARY KEY)"));
			REQUIRE_NO_FAIL(con.Query("INSERT INTO " + name + ".p SELECT i FROM " + name + ".t"));
			REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + name + ".c(id INTEGER REFERENCES p(id))"));
		}
		// only the other database has the key 1
		auto result = RunInTransaction(con, "INSERT INTO b.c SELECT i + " + string(valid ? "6" : "0") +
		                                        " FROM move_names_at_runtime()");
		if (valid) {
			REQUIRE_NO_FAIL(*result);
			REQUIRE_NO_FAIL(con.Query("COMMIT"));
			result = con.Query("SELECT id FROM a.c");
			REQUIRE(CHECK_COLUMN(result, 0, {7}));
		} else {
			REQUIRE_FAIL(result);
			REQUIRE(StringUtil::Contains(result->GetError(), "Violates foreign key constraint"));
		}
	}
}

TEST_CASE("An index is bound to its own table when the names move while the statement runs", "[api]") {
	auto path = TestCreatePath("rename_database_index.db");
	DeleteDatabase(path);
	DuckDB db(nullptr);
	Connection con(db);
	RegisterMoveNames(db);
	AttachDatabases(con, path);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE b.indexed AS SELECT * FROM (VALUES (0), (1), (2)) rows(i)"));
	REQUIRE_NO_FAIL(con.Query("CREATE INDEX idx ON b.indexed(i)"));
	REQUIRE_NO_FAIL(con.Query("DETACH b"));
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS b"));

	// the index is bound after the names have moved, and the other database has no table with this name
	REQUIRE_NO_FAIL(*RunInTransaction(con, "DELETE FROM b.indexed USING (SELECT max(i) AS i FROM "
	                                       "move_names_at_runtime()) moved WHERE indexed.i = moved.i"));
	REQUIRE_NO_FAIL(con.Query("COMMIT"));
	auto result = con.Query("SELECT i FROM a.indexed ORDER BY i");
	REQUIRE(CHECK_COLUMN(result, 0, {0, 2}));
}

//! TOUCH modifies the database memory, TOUCH <database> another one whose name moves before it is recorded
struct TouchParseData : public ParserExtensionParseData {
	explicit TouchParseData(string database_p) : database(std::move(database_p)) {
	}
	duckdb::unique_ptr<ParserExtensionParseData> Copy() const override {
		return make_uniq<TouchParseData>(database);
	}
	string ToString() const override {
		return "TOUCH " + database;
	}

	string database;
};

static ParserExtensionParseResult ParseTouch(ParserExtensionInfo *, const vector<SimpleToken> &tokens) {
	auto has_database = tokens.size() > 1 && tokens[1].type == TokenType::IDENTIFIER;
	ParserExtensionParseResult result(make_uniq<TouchParseData>(has_database ? tokens[1].text : string()));
	result.consumed_tokens = tokens.size();
	return result;
}

static ParserExtensionPlanResult PlanTouch(ParserExtensionInfo *, ClientContext &context,
                                           duckdb::unique_ptr<ParserExtensionParseData> parse_data) {
	ParserExtensionPlanResult result;
	result.function = SimpleTableFunction::Create("touch", {{"i", LogicalType::INTEGER}},
	                                              [](ClientContext &, RowAppender &rows) { rows.Append(1); });
	result.return_type = StatementReturnType::QUERY_RESULT;
	auto &database = parse_data->Cast<TouchParseData>().database;
	if (database.empty()) {
		result.modified_databases[Identifier("memory")].modifications = DatabaseModificationType::INSERT_DATA;
		return result;
	}
	auto &catalog = Catalog::GetCatalog(context, Identifier(database));
	MoveNames(*context.db);
	auto &recorded = result.modified_databases[catalog.GetName()];
	recorded.modifications = DatabaseModificationType::INSERT_DATA;
	// the catalogs of many extensions have no version
	recorded.identity.catalog_oid = catalog.GetOid();
	return result;
}

TEST_CASE("The databases that a statement of an extension modifies are verified by their identity", "[api]") {
	DuckDB db(nullptr);
	ParserExtension extension;
	extension.parse_function = ParseTouch;
	extension.plan_function = PlanTouch;
	ParserExtension::Register(DBConfig::GetConfig(*db.instance), extension);
	Connection con(db);
	AttachDatabases(con);

	// an extension can leave the identity out
	auto result = con.Query("TOUCH");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));

	result = RunInTransaction(con, "TOUCH b");
	REQUIRE_FAIL(result);
	REQUIRE(StringUtil::Contains(result->GetError(), "refers to a different database in this transaction"));
}

TEST_CASE("An appender does not write to the database that gets the name of its database", "[api]") {
	DuckDB db(nullptr);
	Connection con(db), other(db);
	AttachDatabases(con);
	REQUIRE_NO_FAIL(con.Query("BEGIN"));
	REQUIRE_NO_FAIL(con.Query("SELECT i FROM a.t"));
	REQUIRE_NO_FAIL(other.Query("ALTER DATABASE a SET ALIAS TO shared"));
	Appender appender(con, Identifier("a"), Identifier("main"), Identifier("t"));
	appender.AppendRow(100);

	// a statement behind the appender keeps its name
	REQUIRE_NO_FAIL(other.Query("ALTER DATABASE shared SET ALIAS TO moved"));
	REQUIRE_NO_FAIL(con.Query("SELECT i FROM moved.t"));
	REQUIRE_NO_FAIL(other.Query("ALTER DATABASE moved SET ALIAS TO a_now"));
	REQUIRE_NO_FAIL(other.Query("ALTER DATABASE b SET ALIAS TO moved"));
	auto result = con.Query("SELECT i FROM moved.t");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));

	REQUIRE_NO_FAIL(other.Query("ALTER DATABASE moved SET ALIAS TO shared"));
	REQUIRE_THROWS_WITH(appender.Close(), Catch::Matchers::Contains("was already used by a different database"));
	REQUIRE_NO_FAIL(con.Query("ROLLBACK"));

	result = con.Query("SELECT count(*) FROM shared.t");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
}
