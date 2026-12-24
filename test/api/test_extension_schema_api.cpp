#include "catch.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/main/extension_manager.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog_search_path.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/enums/database_modification_type.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/transaction/meta_transaction.hpp"

#include <atomic>
#include <thread>

using namespace duckdb;

static void ReturnCustomSchema(DataChunk &args, ExpressionState &, Vector &result) {
	result.Reference(Value("custom_schema"), count_t(args.size()));
}

namespace {

static optional_ptr<LogicalGet> FindQualifiedTableFunction(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		return op.Cast<LogicalGet>();
	}
	for (auto &child : op.children) {
		auto get = FindQualifiedTableFunction(*child);
		if (get) {
			return get;
		}
	}
	return nullptr;
}

static void CheckTableFunctionQualification(Connection &connection, const string &sql, const QualifiedName &name,
                                            int64_t first_value) {
	Parser parser(*connection.context);
	parser.ParseQuery(sql);
	Planner planner(*connection.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *connection.context);
	planner.plan = optimizer.Optimize(std::move(planner.plan));
	planner.plan->ResolveOperatorTypes();
	auto get = FindQualifiedTableFunction(*planner.plan);
	REQUIRE(get);
	REQUIRE(get->function.GetQualifiedName() == name);
	REQUIRE(get->function.GetCatalogName() == name.Catalog());
	REQUIRE(get->function.GetSchemaName() == name.Schema());
	auto definition = get->function;
	REQUIRE(definition.GetQualifiedName() == name);
	definition.SetName(Identifier("renamed_function"));
	REQUIRE(definition.GetQualifiedName() == name.WithName("renamed_function"));
	auto copy = planner.plan->Copy(*connection.context);
	copy->ResolveOperatorTypes();
	auto copied_get = FindQualifiedTableFunction(*copy);
	REQUIRE(copied_get);
	REQUIRE(copied_get->function.GetQualifiedName() == name);
	auto direct = connection.Query(make_uniq<LogicalPlanStatement>(std::move(planner.plan)));
	auto copied = connection.Query(make_uniq<LogicalPlanStatement>(std::move(copy)));
	for (auto &result_ref : vector<reference<QueryResult>> {*direct, *copied}) {
		auto &result = result_ref.get();
		REQUIRE_NO_FAIL(result);
		REQUIRE(result.GetTypes() == vector<LogicalType> {LogicalType::BIGINT});
		REQUIRE(result.RowCount() == 2);
		REQUIRE(result.Collection().GetValue(0, 0) == Value::BIGINT(first_value));
		REQUIRE(result.Collection().GetValue(0, 1) == Value::BIGINT(first_value + 1));
	}
}

} // namespace

TEST_CASE("Table function registration retains canonical qualification", "[api][table_function_qualification]") {
	bool incremental = true;
	SECTION("Incremental overload registration") {
	}
	SECTION("Catalog overload merge") {
		incremental = false;
	}
	DuckDB db(nullptr);
	Connection connection(db);
	ExtensionLoader loader(*db.instance, "function_qualification");
	REQUIRE_NO_FAIL(
	    connection.Query("CREATE SCHEMA shadow; CREATE MACRO shadow.qualified_range(x) AS TABLE SELECT 99"));
	REQUIRE_NO_FAIL(connection.Query("SET search_path='shadow,main'"));
	auto shadow = connection.Query("SELECT * FROM qualified_range(2)");
	REQUIRE_NO_FAIL(*shadow);
	REQUIRE(shadow->Collection().GetValue(0, 0) == Value::INTEGER(99));
	connection.BeginTransaction();
	auto &range =
	    Catalog::GetEntry<TableFunctionCatalogEntry>(*connection.context, QualifiedName("system", "main", "range"));
	auto one = *range.functions.GetFunctionByArguments(*connection.context, {LogicalType::BIGINT});
	auto two = *range.functions.GetFunctionByArguments(*connection.context, {LogicalType::BIGINT, LogicalType::BIGINT});
	for (auto &function : vector<reference<TableFunction>> {one, two}) {
		function.get().SetQualifiedName(QualifiedName("qualified_range"));
	}
	loader.RegisterFunction(one);
	if (incremental) {
		loader.AddFunctionOverload(TableFunctionSet(two));
	} else {
		loader.RegisterFunction(two);
	}
	const QualifiedName name("system", "main", "qualified_range");
	REQUIRE(Catalog::GetEntry<TableFunctionCatalogEntry>(*connection.context, name).internal);
	CheckTableFunctionQualification(connection, "SELECT * FROM system.main.qualified_range(2)", name, 0);
	CheckTableFunctionQualification(connection, "SELECT * FROM system.main.qualified_range(2,4)", name, 2);
	connection.Rollback();
}

TEST_CASE("Aliased table function overloads retain catalog identity", "[api][table_function_qualification]") {
	bool nested = true;
	SECTION("Nested schema") {
	}
	SECTION("Flat schema") {
		nested = false;
	}
	DuckDB db(nullptr);
	Connection connection(db);
	REQUIRE_NO_FAIL(connection.Query("ATTACH ':memory:' AS attached"));
	for (const auto &catalog_name : {"memory", "attached"}) {
		CAPTURE(catalog_name);
		REQUIRE_NO_FAIL(connection.Query("CREATE SCHEMA " + string(catalog_name) + ".outer_schema"));
		REQUIRE_NO_FAIL(connection.Query("CREATE SCHEMA " + string(catalog_name) + ".outer_schema.inner_schema"));
		connection.BeginTransaction();
		auto &range =
		    Catalog::GetEntry<TableFunctionCatalogEntry>(*connection.context, QualifiedName("system", "main", "range"));
		auto one = *range.functions.GetFunctionByArguments(*connection.context, {LogicalType::BIGINT});
		auto two =
		    *range.functions.GetFunctionByArguments(*connection.context, {LogicalType::BIGINT, LogicalType::BIGINT});
		vector<Identifier> path {catalog_name, "outer_schema"};
		if (nested) {
			path.emplace_back("inner_schema");
		}
		QualifiedName name(std::move(path), "qualified_range");
		auto &catalog = Catalog::GetCatalog(*connection.context, Identifier(catalog_name));
		MetaTransaction::Get(*connection.context)
		    .ModifyDatabase(catalog.GetAttached(), DatabaseModificationType::CREATE_CATALOG_ENTRY);
		for (auto &function : vector<reference<TableFunction>> {one, two}) {
			CreateTableFunctionInfo info(function.get());
			info.internal = false;
			info.SetQualifiedName(name);
			info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
			catalog.CreateFunction(*connection.context, info);
			auto &entry = Catalog::GetEntry<TableFunctionCatalogEntry>(*connection.context, name);
			REQUIRE_FALSE(entry.internal);
			REQUIRE(entry.name == name.Name());
			REQUIRE(entry.functions.name == name.Name());
			CheckTableFunctionQualification(connection, "SELECT * FROM " + name.ToString() + "(2)", name, 0);
		}
		CheckTableFunctionQualification(connection, "SELECT * FROM " + name.ToString() + "(2,4)", name, 2);
		connection.Rollback();
	}
}

TEST_CASE("Function qualification setters retain existing component semantics", "[api][table_function_qualification]") {
	for (bool schema_first : {false, true}) {
		TableFunction function;
		function.name = Identifier("function_name");
		if (schema_first) {
			function.SetSchemaName("schema_name");
			function.SetCatalogName("catalog_name");
		} else {
			function.SetCatalogName("catalog_name");
			function.SetSchemaName("schema_name");
		}
		REQUIRE(function.GetQualifiedName() == QualifiedName("catalog_name", "schema_name", "function_name"));
		function.SetQualifiedName(
		    QualifiedName(vector<Identifier> {"catalog_name", "outer_schema", "inner_schema"}, "function_name"));
		function.SetCatalogName(Identifier());
		REQUIRE(function.GetCatalogName().empty());
		REQUIRE(function.GetSchemaName() == Identifier("inner_schema"));
		function.SetCatalogName("other_catalog");
		REQUIRE(function.GetQualifiedName() ==
		        QualifiedName(vector<Identifier> {"other_catalog", "outer_schema", "inner_schema"}, "function_name"));
		function.SetSchemaName("other_schema");
		REQUIRE(function.GetQualifiedName() == QualifiedName("other_catalog", "other_schema", "function_name"));
		function.SetName("other_name");
		REQUIRE(function.GetQualifiedName() == QualifiedName("other_catalog", "other_schema", "other_name"));
	}
}

static void ReturnMainSchema(DataChunk &args, ExpressionState &, Vector &result) {
	result.Reference(Value("main_schema"), count_t(args.size()));
}

static ExtensionLoader CreateExtensionLoader(DuckDB &db, const string &name) {
	ExtensionInfo extension_info {};
	ExtensionActiveLoad load_info {*db.instance, extension_info, duckdb::Identifier(name), duckdb::Identifier()};
	return ExtensionLoader {load_info};
}

TEST_CASE("Test ExtensionLoader schema API", "[api]") {
	DuckDB db(nullptr);
	Connection conn(db);

	SECTION("CreateExtensionSchema creates a schema visible in the catalog") {
		auto loader = CreateExtensionLoader(db, "test_ext");
		loader.CreateSchema("test_schema");

		auto result =
		    conn.Query("SELECT schema_name FROM information_schema.schemata WHERE schema_name = 'test_schema'");
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->RowCount() == 1);
	}

	SECTION("UseDefaultSchema routes RegisterFunction into the custom schema") {
		auto loader = CreateExtensionLoader(db, "test_ext");
		loader.CreateSchema("custom_schema");
		loader.UseDefaultSchema("custom_schema");
		loader.RegisterFunction(ScalarFunction("fn_in_custom", {}, LogicalType::VARCHAR, ReturnCustomSchema));

		// Both qualified and unqualified call fail because schema is not on the search path yet
		REQUIRE_FAIL(conn.Query("SELECT custom_schema.fn_in_custom()"));
		REQUIRE_FAIL(conn.Query("SELECT fn_in_custom()"));
	}

	SECTION("Test AddSchemaToSearchPath") {
		auto loader = CreateExtensionLoader(db, "test_ext");
		loader.CreateSchema("search_schema");
		loader.UseDefaultSchema("search_schema");
		loader.AddSchemaToSearchPath("search_schema");
		loader.RegisterFunction(ScalarFunction("fn_in_search", {}, LogicalType::VARCHAR, ReturnCustomSchema));

		// we need to manually call this to refresh the catalog search path for this connection
		// normally this is done in physical_load.cpp, after the extension is successfully loaded
		loader.RefreshSearchPath(*conn.context);

		REQUIRE_NO_FAIL(conn.Query("SELECT search_schema.fn_in_search()"));
		REQUIRE_NO_FAIL(conn.Query("SELECT fn_in_search()"));
	}

	SECTION("UseDefaultSchema() registers subsequent functions in the DEFAULT_SCHEMA") {
		auto loader = CreateExtensionLoader(db, "test_ext");
		loader.CreateSchema("reset_schema");

		loader.UseDefaultSchema("reset_schema");
		loader.RegisterFunction(ScalarFunction("fn_before_reset", {}, LogicalType::VARCHAR, ReturnCustomSchema));

		// reset_schema has not been added to the search path yet
		REQUIRE_FAIL(conn.Query("SELECT reset_schema.fn_before_reset()"));
		loader.AddSchemaToSearchPath("reset_schema");
		loader.RefreshSearchPath(*conn.context);

		loader.UseDefaultSchema();
		// register another function in the main schema
		loader.RegisterFunction(ScalarFunction("fn_after_reset", {}, LogicalType::VARCHAR, ReturnMainSchema));

		// function registered in reset_schema
		REQUIRE_NO_FAIL(conn.Query("SELECT reset_schema.fn_before_reset()"));
		// check a function that is registered in the main schema
		REQUIRE_NO_FAIL(conn.Query("SELECT main.fn_after_reset()"));
		// fn_before_reset is not in the default schema
		REQUIRE_FAIL(conn.Query("SELECT main.fn_before_reset()"));
		// fn_after_reset is not in reset_schema
		REQUIRE_FAIL(conn.Query("SELECT reset_schema.fn_after_reset()"));
	}

	SECTION("UseDefaultSchema rejects invalid schema names") {
		auto loader = CreateExtensionLoader(db, "test_ext");
		REQUIRE_THROWS(loader.UseDefaultSchema("pg_catalog"));
	}

	SECTION("AddSchemaToSearchPath requires UseDefaultSchema and CreateExtensionSchema first") {
		auto loader = CreateExtensionLoader(db, "test_ext");
		// schema does not exist
		REQUIRE_THROWS(loader.AddSchemaToSearchPath("orphan_schema"));
		// create schema
		loader.CreateSchema("orphan_schema");
		// still throws because schema is not set
		REQUIRE_THROWS(loader.AddSchemaToSearchPath("orphan_schema"));
	}

	SECTION("UseDedicatedSchemaForExtension combines create, set, and add-to-path") {
		auto loader = CreateExtensionLoader(db, "test_ext");
		loader.UseDedicatedSchemaForExtension("combined_schema");
		loader.RegisterFunction(ScalarFunction("fn_combined", {}, LogicalType::VARCHAR, ReturnCustomSchema));
		loader.RefreshSearchPath(*conn.context);

		REQUIRE_NO_FAIL(conn.Query("SELECT combined_schema.fn_combined()"));
		REQUIRE_NO_FAIL(conn.Query("SELECT fn_combined()"));
	}
}

TEST_CASE("Test that Catalog::CreateSchema rejects unsupported options", "[api]") {
	DuckDB db(nullptr);
	Connection conn(db);
	conn.BeginTransaction();

	auto &catalog = Catalog::GetCatalog(*conn.context, "memory");
	MetaTransaction::Get(*conn.context)
	    .ModifyDatabase(catalog.GetAttached(), DatabaseModificationType::CREATE_CATALOG_ENTRY);

	CreateSchemaInfo info;
	info.SetQualifiedName(QualifiedName(vector<Identifier> {"memory", "s1"}, Identifier()));
	info.options.emplace("location", ConstantExpression::String("s3://bucket/folder"));

	// the options are not supported by the DuckDB catalog - they must be rejected instead of discarded
	REQUIRE_THROWS(catalog.CreateSchema(*conn.context, info));

	info.options.clear();
	REQUIRE_NOTHROW(catalog.CreateSchema(*conn.context, info));
	conn.Commit();

	auto result = conn.Query("SELECT schema_name FROM information_schema.schemata WHERE schema_name = 's1'");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->RowCount() == 1);
}

static void ReturnArgument(DataChunk &args, ExpressionState &, Vector &result) {
	result.Reference(args.data[0]);
}

static void ReturnSeven(DataChunk &args, ExpressionState &, Vector &result) {
	result.Reference(Value::INTEGER(7), count_t(args.size()));
}

TEST_CASE("Adding a function overload replaces the entry of the function and keeps its overloads", "[api]") {
	DuckDB db(nullptr);
	Connection connection(db);
	ExtensionLoader loader(*db.instance, "overload_extension");
	const Identifier name("overloaded");
	CreateScalarFunctionInfo info(ScalarFunction(name, {LogicalType::INTEGER}, LogicalType::INTEGER, ReturnArgument));
	info.alias_of = Identifier("aliased_function");
	loader.RegisterFunction(std::move(info));
	auto &before = loader.GetFunction(name);
	auto initial = before.functions.GetFunctionByOffset(0);
	before.comment = Value("a comment");
	before.tags["a_tag"] = "a value";
	before.dependencies.AddDependency(before);
	REQUIRE(!before.extension_name.empty());

	loader.AddFunctionOverload(ScalarFunction(name, {LogicalType::VARCHAR}, LogicalType::VARCHAR, ReturnArgument));
	// a statement that is binding the function keeps the overloads of the entry it found
	REQUIRE(before.functions.Size() == 1);
	auto &after = loader.GetFunction(name);
	REQUIRE(&after != &before);
	REQUIRE(after.functions.Size() == 2);
	REQUIRE(after.functions.GetFunctionByOffset(0) == initial);
	REQUIRE(after.extension_name == before.extension_name);
	REQUIRE(after.alias_of == Identifier("aliased_function"));
	REQUIRE(after.dependencies == before.dependencies);
	REQUIRE(after.comment == Value("a comment"));
	REQUIRE(after.tags.size() == 1);
	REQUIRE(after.tags["a_tag"] == "a value");
	auto result = connection.Query("SELECT overloaded(42), overloaded('a')");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::INTEGER(42)}));
	REQUIRE(CHECK_COLUMN(result, 1, {Value("a")}));

	// a set without overloads changes nothing
	loader.AddFunctionOverload(ScalarFunctionSet(name));
	REQUIRE(&loader.GetFunction(name) == &after);

	// an overload with the arguments of an existing one takes its place, as it does at a registration, and the
	// function is not known to be the alias any more
	loader.AddFunctionOverload(ScalarFunction(name, {LogicalType::INTEGER}, LogicalType::INTEGER, ReturnSeven));
	auto &replaced = loader.GetFunction(name);
	REQUIRE(after.functions.GetFunctionByOffset(0) == initial);
	REQUIRE(replaced.functions.Size() == 2);
	REQUIRE(replaced.functions.GetFunctionByOffset(0) != initial);
	REQUIRE(replaced.alias_of.empty());
	REQUIRE(replaced.tags.size() == 1);
	result = connection.Query("SELECT overloaded(42), overloaded('a')");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::INTEGER(7)}));
	REQUIRE(CHECK_COLUMN(result, 1, {Value("a")}));

	// overloads that a registration adds without the alias leave a function that is no alias, as before
	const Identifier registered("registered_alias");
	CreateScalarFunctionInfo registered_info(
	    ScalarFunction(registered, {LogicalType::INTEGER}, LogicalType::INTEGER, ReturnArgument));
	registered_info.alias_of = Identifier("aliased_function");
	loader.RegisterFunction(std::move(registered_info));
	REQUIRE(loader.GetFunction(registered).alias_of == Identifier("aliased_function"));
	loader.RegisterFunction(ScalarFunction(registered, {LogicalType::VARCHAR}, LogicalType::VARCHAR, ReturnArgument));
	REQUIRE(loader.GetFunction(registered).functions.Size() == 2);
	REQUIRE(loader.GetFunction(registered).alias_of.empty());

	// an overload with another name gets the name of its set, also before the set is registered
	ScalarFunctionSet renamed_set(name);
	renamed_set.AddFunction(
	    ScalarFunction(Identifier("another_name"), {LogicalType::DOUBLE}, LogicalType::DOUBLE, ReturnArgument));
	CreateScalarFunctionInfo renamed_info(std::move(renamed_set));
	REQUIRE(renamed_info.functions.GetFunctionByOffset(0)->name == name);

	const Identifier missing("no_such_function");
	REQUIRE_THROWS_AS(loader.AddFunctionOverload(
	                      ScalarFunction(missing, {LogicalType::INTEGER}, LogicalType::INTEGER, ReturnArgument)),
	                  InvalidInputException);
	REQUIRE_THROWS_AS(loader.AddFunctionOverload(ScalarFunctionSet(missing)), InvalidInputException);

	connection.BeginTransaction();
	auto &range =
	    Catalog::GetEntry<TableFunctionCatalogEntry>(*connection.context, QualifiedName("system", "main", "range"));
	auto one = *range.functions.GetFunctionByArguments(*connection.context, {LogicalType::BIGINT});
	auto two = *range.functions.GetFunctionByArguments(*connection.context, {LogicalType::BIGINT, LogicalType::BIGINT});
	auto three = *range.functions.GetFunctionByArguments(
	    *connection.context, {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT});
	auto unknown = two;
	for (auto &function : vector<reference<TableFunction>> {one, two, three}) {
		function.get().SetQualifiedName(QualifiedName("overloaded_range"));
	}
	unknown.SetQualifiedName(QualifiedName("no_such_table_function"));
	connection.Rollback();
	CreateTableFunctionInfo table_info(one);
	table_info.alias_of = Identifier("range");
	loader.RegisterFunction(std::move(table_info));
	const Identifier table_name("overloaded_range");
	auto &table_before = loader.GetTableFunction(table_name);
	auto table_initial = table_before.functions.GetFunctionByOffset(0);
	table_before.comment = Value("a comment");
	table_before.tags["a_tag"] = "a value";
	table_before.dependencies.AddDependency(table_before);

	loader.AddFunctionOverload(TableFunctionSet(two));
	REQUIRE(table_before.functions.Size() == 1);
	auto &table_after = loader.GetTableFunction(table_name);
	REQUIRE(&table_after != &table_before);
	REQUIRE(table_after.functions.Size() == 2);
	REQUIRE(table_after.functions.GetFunctionByOffset(0) == table_initial);
	REQUIRE(table_after.extension_name == table_before.extension_name);
	REQUIRE(table_after.alias_of == Identifier("range"));
	REQUIRE(table_after.dependencies == table_before.dependencies);
	REQUIRE(table_after.comment == Value("a comment"));
	REQUIRE(table_after.tags["a_tag"] == "a value");
	result = connection.Query(
	    "SELECT (SELECT count(*) FROM overloaded_range(3)), (SELECT count(*) FROM overloaded_range(3, 5))");
	REQUIRE(CHECK_COLUMN(result, 0, {Value::BIGINT(3)}));
	REQUIRE(CHECK_COLUMN(result, 1, {Value::BIGINT(2)}));
	result =
	    connection.Query("SELECT DISTINCT alias_of FROM duckdb_functions() WHERE function_name = 'overloaded_range'");
	REQUIRE(CHECK_COLUMN(result, 0, {Value("range")}));

	loader.AddFunctionOverload(TableFunctionSet(table_name));
	REQUIRE(&loader.GetTableFunction(table_name) == &table_after);
	// a table function overload that exists is refused, as it is at a registration
	REQUIRE_THROWS_AS(loader.AddFunctionOverload(TableFunctionSet(two)), BinderException);
	REQUIRE(loader.GetTableFunction(table_name).functions.Size() == 2);
	REQUIRE_THROWS_AS(loader.AddFunctionOverload(TableFunctionSet(unknown)), InvalidInputException);
	// an overload that a registration adds without the alias leaves a table function that is no alias, as before
	loader.RegisterFunction(three);
	REQUIRE(loader.GetTableFunction(table_name).functions.Size() == 3);
	REQUIRE(loader.GetTableFunction(table_name).alias_of.empty());

	// a function that a transaction of a connection registered cannot be altered without a transaction: it gets
	// no overloads here, as it gets none at a registration
	const Identifier transactional("registered_in_transaction");
	connection.BeginTransaction();
	CreateScalarFunctionInfo transactional_info(
	    ScalarFunction(transactional, {LogicalType::INTEGER}, LogicalType::INTEGER, ReturnArgument));
	Catalog::GetSystemCatalog(*connection.context).CreateFunction(*connection.context, transactional_info);
	connection.Commit();
	REQUIRE_THROWS_AS(loader.RegisterFunction(
	                      ScalarFunction(transactional, {LogicalType::VARCHAR}, LogicalType::VARCHAR, ReturnArgument)),
	                  TransactionException);
	string message;
	try {
		loader.AddFunctionOverload(
		    ScalarFunction(transactional, {LogicalType::VARCHAR}, LogicalType::VARCHAR, ReturnArgument));
	} catch (InvalidInputException &ex) {
		message = ex.what();
	}
	REQUIRE(StringUtil::Contains(message, "Cannot add overloads to function"));
	REQUIRE(StringUtil::Contains(message, "registered_in_transaction"));
	REQUIRE(loader.GetFunction(transactional).functions.Size() == 1);
}

#ifndef DUCKDB_NO_THREADS
//! An overload of a scalar function that takes and returns a struct with one field of the given name
static ScalarFunction StructOverload(const Identifier &name, const string &field) {
	child_list_t<LogicalType> children;
	children.emplace_back(Identifier(field), LogicalType::INTEGER);
	auto type = LogicalType::STRUCT(std::move(children));
	return ScalarFunction(name, {type}, type, ReturnArgument);
}

//! Threads of a test that stop and are joined when the test leaves its scope, also through an exception
struct TestThreads {
	std::atomic<bool> stop {false};
	std::vector<std::thread> threads;

	~TestThreads() {
		Join();
	}
	void Join() {
		stop = true;
		for (auto &thread : threads) {
			if (thread.joinable()) {
				thread.join();
			}
		}
	}
};

TEST_CASE("Adding overloads to a function from several threads", "[api]") {
	DuckDB db(nullptr);
	const Identifier name("overloaded");
	const idx_t writer_count = 4;
	const idx_t overload_count = 50;
	// every writer is an extension of its own
	vector<unique_ptr<ExtensionLoader>> loaders;
	for (idx_t writer = 0; writer < writer_count; writer++) {
		loaders.push_back(make_uniq<ExtensionLoader>(*db.instance, "overload_extension_" + to_string(writer)));
	}
	loaders[0]->RegisterFunction(ScalarFunction(name, {LogicalType::INTEGER}, LogicalType::INTEGER, ReturnArgument));

	std::atomic<bool> start {false};
	std::atomic<idx_t> errors {0};
	TestThreads writers;
	for (idx_t writer = 0; writer < writer_count; writer++) {
		writers.threads.emplace_back([&, writer]() {
			try {
				while (!start && !writers.stop) {
					std::this_thread::yield();
				}
				if (!start) {
					return;
				}
				// half of the writers add the overloads and half of them register them
				for (idx_t i = 0; i < overload_count; i++) {
					auto overload = StructOverload(name, "c" + to_string(writer) + "_" + to_string(i));
					if (writer % 2 == 0) {
						loaders[writer]->AddFunctionOverload(std::move(overload));
					} else {
						loaders[writer]->RegisterFunction(std::move(overload));
					}
				}
			} catch (...) {
				errors++;
			}
		});
	}
	start = true;
	writers.Join();
	REQUIRE(errors == 0);
	// no writer merged into an entry that another writer had replaced meanwhile
	REQUIRE(loaders[0]->GetFunction(name).functions.Size() == writer_count * overload_count + 1);
}

TEST_CASE("Adding overloads to a function while other connections bind it", "[api]") {
	DuckDB db(nullptr);
	const Identifier name("overloaded");
	ExtensionLoader loader(*db.instance, "overload_extension");
	loader.RegisterFunction(ScalarFunction(name, {LogicalType::INTEGER}, LogicalType::INTEGER, ReturnArgument));

	const idx_t overload_count = 200;
	const idx_t reader_count = 4;
	std::atomic<idx_t> statements {0};
	std::atomic<idx_t> wrong_results {0};
	TestThreads readers;
	for (idx_t reader = 0; reader < reader_count; reader++) {
		readers.threads.emplace_back([&]() {
			try {
				Connection con(db);
				while (!readers.stop) {
					auto result = con.Query("SELECT overloaded(42)");
					if (result->HasError() || result->Collection().GetValue(0, 0) != Value::INTEGER(42)) {
						wrong_results++;
					}
					statements++;
				}
			} catch (...) {
				wrong_results++;
			}
		});
	}
	for (idx_t i = 0; i < overload_count; i++) {
		// every overload is added after another statement of the readers
		auto seen = statements.load();
		while (statements == seen && wrong_results == 0) {
			std::this_thread::yield();
		}
		loader.AddFunctionOverload(StructOverload(name, "c" + to_string(i)));
	}
	readers.Join();
	REQUIRE(wrong_results == 0);
	REQUIRE(loader.GetFunction(name).functions.Size() == overload_count + 1);
}
#endif
