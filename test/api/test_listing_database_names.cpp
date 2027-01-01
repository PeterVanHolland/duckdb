#include "catch.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_coordinate_system_info.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

namespace {

//! The databases a and b with one entry of every kind. move_names(value, trigger) returns its value and, once armed,
//! lets another connection exchange the names of a and b when it first gets the trigger as value
struct MovedNames {
	MovedNames() : db(nullptr), con(db) {
		ExtensionLoader loader(*db.instance, "listing_database_names_test");
		loader.RegisterFunction(ScalarFunction("move_names", {LogicalType::VARCHAR, LogicalType::VARCHAR},
		                                       LogicalType::VARCHAR,
		                                       [this](DataChunk &args, ExpressionState &, Vector &result) {
			                                       for (idx_t i = 0; armed && i < args.size(); i++) {
				                                       if (args.data[0].GetValue(i) == args.data[1].GetValue(i)) {
					                                       Move();
				                                       }
			                                       }
			                                       result.Reference(args.data[0]);
		                                       }));
		for (string name : {"a", "b"}) {
			REQUIRE_NO_FAIL(con.Query("ATTACH ':memory:' AS " + name));
			REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + name + ".t AS SELECT " + (name == "a" ? "1" : "7") + " AS i"));
			REQUIRE_NO_FAIL(con.Query("CREATE VIEW " + name + ".v AS SELECT i FROM " + name + ".t"));
			REQUIRE_NO_FAIL(con.Query("CREATE INDEX idx ON " + name + ".t(i)"));
			REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE " + name + ".s"));
			REQUIRE_NO_FAIL(con.Query("CREATE MACRO " + name + ".m(x) AS x + 1"));
			REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + name + ".log(i INTEGER)"));
			REQUIRE_NO_FAIL(con.Query("CREATE TRIGGER tr AFTER INSERT ON " + name +
			                          ".t FOR EACH STATEMENT INSERT INTO " + name + ".log VALUES (0)"));
			auto result = con.Query("SELECT database_oid FROM duckdb_databases() WHERE database_name = '" + name + "'");
			REQUIRE_NO_FAIL(*result);
			oids.push_back(result->Collection().GetValue(0, 0));
		}
	}

	void Move() {
		armed = false;
		Connection other(db);
		bool success = true;
		for (string sql : {"ALTER DATABASE a SET ALIAS TO moved", "ALTER DATABASE b SET ALIAS TO a",
		                   "ALTER DATABASE moved SET ALIAS TO b"}) {
			success = success && !other.Query(sql)->HasError();
		}
		moved = success;
	}

	void Begin() {
		REQUIRE_NO_FAIL(con.Query("BEGIN"));
		REQUIRE_NO_FAIL(con.Query("SELECT * FROM a.t, b.t"));
	}

	//! The rows of a listing during which the names move
	vector<vector<Value>> List(const string &sql) {
		armed = true;
		moved = false;
		auto rows = Rows(sql);
		REQUIRE(moved);
		return rows;
	}

	//! The first two columns of a query without repeated rows
	vector<vector<Value>> Rows(const string &sql) {
		auto result = con.Query(sql);
		REQUIRE_NO_FAIL(*result);
		vector<vector<Value>> rows;
		auto result_rows = result->Collection().GetRows();
		for (idx_t row = 0; row < result_rows.size(); row++) {
			vector<Value> values {result_rows.GetValue(0, row), result_rows.GetValue(1, row)};
			if (rows.empty() || rows.back() != values) {
				rows.push_back(std::move(values));
			}
		}
		return rows;
	}

	vector<vector<Value>> NamesOfTransaction() {
		return {{Value("a"), oids[0]}, {Value("b"), oids[1]}};
	}

	DuckDB db;
	Connection con;
	//! The oids of the database that is a at the start and of the one that is b
	vector<Value> oids;
	atomic<bool> armed {false};
	atomic<bool> moved {false};
};

} // namespace

TEST_CASE("A listing reads the names again when they move while its filters run", "[api]") {
	MovedNames names;
	auto rows = names.List("SELECT database_name, database_oid FROM duckdb_tables() "
	                       "WHERE move_names(database_name, 'a') = 'a'");
	REQUIRE(rows == vector<vector<Value>> {{Value("a"), names.oids[1]}});

	// the scan counts the databases of its last read only
	auto plan = names.List("EXPLAIN ANALYZE SELECT database_name FROM duckdb_tables() "
	                       "WHERE move_names(database_name, 'a') = 'a'");
	REQUIRE(StringUtil::Contains(plan[0][1].ToString(), "Catalogs Scanned: 1/5"));

	// the check of the transaction sees the names that the filters got
	names.Begin();
	names.armed = true;
	auto result = names.con.Query("SELECT database_name, database_oid FROM duckdb_tables() "
	                              "WHERE move_names(database_name, 'a') = 'a'");
	REQUIRE_FAIL(result);
	REQUIRE(StringUtil::Contains(result->GetError(), "Database name \"a\" was already used by a different database"));
}

TEST_CASE("A listing keeps the names that its transaction checked when they move during the scan", "[api]") {
	for (string function : {"duckdb_schemas", "duckdb_tables", "duckdb_columns", "duckdb_views", "duckdb_indexes",
	                        "duckdb_sequences", "duckdb_functions", "duckdb_triggers"}) {
		INFO(function);
		MovedNames names;
		names.Begin();
		// the filter on the schema runs after the check of the names
		auto rows = names.List("SELECT database_name, database_oid FROM " + function +
		                       "() WHERE move_names(schema_name, 'main') = 'main' AND database_name IN ('a', 'b')");
		REQUIRE(rows == names.NamesOfTransaction());
	}
}

TEST_CASE("The index listing finds the table of an index in its database when the names move during the scan",
          "[api]") {
	MovedNames names;
	auto tables = names.Rows("SELECT database_oid, table_oid FROM duckdb_tables() WHERE table_name = 't' AND "
	                         "database_name IN ('a', 'b') ORDER BY database_name");
	names.Begin();
	auto rows = names.List("SELECT database_oid, table_oid FROM duckdb_indexes() "
	                       "WHERE move_names(schema_name, 'main') = 'main' AND database_name IN ('a', 'b')");
	REQUIRE(rows == tables);
}

TEST_CASE("A listing of all schemas keeps its names when they move between two chunks", "[api]") {
	MovedNames names;
	auto &con = names.con;
	// more rows than a chunk has in the first database, for the constraints, the types and the coordinate systems
	string columns;
	string types;
	for (idx_t i = 0; i <= STANDARD_VECTOR_SIZE; i++) {
		columns += (i == 0 ? "c" : ", c") + to_string(i) + " INTEGER NOT NULL";
		types += "CREATE TYPE a.ty" + to_string(i) + " AS ENUM ('x');";
	}
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a.wide(" + columns + ")"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE b.wide(i INTEGER NOT NULL)"));
	REQUIRE_NO_FAIL(con.Query(types));
	for (string name : {"a", "b"}) {
		con.context->RunFunctionInTransaction([&]() {
			auto &context = *con.context;
			auto &catalog = Catalog::GetCatalog(context, Identifier(name));
			MetaTransaction::Get(context).ModifyDatabase(context, catalog.GetAttached(),
			                                             DatabaseModificationType::CREATE_CATALOG_ENTRY);
			for (idx_t i = 0; i <= (name == "a" ? STANDARD_VECTOR_SIZE : 0); i++) {
				CreateCoordinateSystemInfo info(Identifier("TEST:" + to_string(i)), "TEST", to_string(i), "{}", "");
				info.internal = false;
				catalog.CreateCoordinateSystem(context, info);
			}
		});
	}

	for (string function : {"duckdb_constraints", "duckdb_types", "duckdb_coordinate_systems"}) {
		INFO(function);
		names.Begin();
		auto rows = names.List("SELECT database_name, database_oid FROM " + function +
		                       "() WHERE move_names(database_name, 'a') = database_name AND database_oid IN (" +
		                       names.oids[0].ToString() + ", " + names.oids[1].ToString() + ")");
		REQUIRE(rows == names.NamesOfTransaction());
		REQUIRE_NO_FAIL(con.Query("ROLLBACK"));
		// back to the names of the start
		names.Move();
	}
}
