#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/execution/operator/scan/physical_column_data_scan.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/storage/storage_info.hpp"

#include <thread>

using namespace duckdb;

void run_query_multiple_times(duckdb::unique_ptr<string> query, duckdb::unique_ptr<Connection> con) {
	for (int i = 0; i < 10; ++i) {
		auto result = con->Query(*query);
	}
}

void change_thread_counts(duckdb::DuckDB &db) {
	auto con = Connection(db);
	for (int i = 0; i < 10; ++i) {
		con.Query("SET threads=10");
		con.Query("SET threads=1");
	}
}

// NumberOfThreads acquired the same lock as RelaunchThreads
// NumberOfThreads is waiting for the lock
// RelaunchThreads is waiting on the thread to finish, while holding the lock
TEST_CASE("Test deadlock issue between NumberOfThreads and RelaunchThreads", "[api]") {
	duckdb::DuckDB db(nullptr);

	int thread_count = 10;
	std::vector<std::thread> threads(thread_count);

	// This query will hit NumberOfThreads because it uses the RadixPartitionedHashtable
	for (int i = 0; i < thread_count; ++i) {
		auto query = make_uniq<string>(R"(
			WITH dataset AS (
			  SELECT * FROM (VALUES
				(1, 'Alice'),
				(2, 'Bob'),
				(3, 'Alice'),
				(4, 'Carol')
			  ) AS t(id, name)
			)
			SELECT DISTINCT name FROM dataset;
		)");

		threads[i] = std::thread(run_query_multiple_times, std::move(query), make_uniq<Connection>(db));
	}

	// Fire off queries that change the thread count,
	// causing us to relaunch the worker threads on every subsequent query.
	change_thread_counts(db);

	for (int i = 0; i < thread_count; ++i) {
		threads[i].join();
	}
}

static bool NullCastFunction(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	result.SetVectorType(VectorType::CONSTANT_VECTOR);
	ConstantVector::SetNull(result, true);
	return true;
}

static bool MatchesNoTypes(const LogicalType &left, const LogicalType &right) {
	return false;
}

TEST_CASE("Test registering casts while other threads look casts up", "[api]") {
	DuckDB db(nullptr);
	auto &casts = DBConfig::GetConfig(*db.instance).GetCastFunctions();

	// every registration adds a source type to the casts that the lookups of the other threads go through
	const idx_t type_count = 500;
	duckdb::vector<LogicalType> types;
	for (idx_t i = 0; i < type_count; i++) {
		child_list_t<LogicalType> children;
		children.emplace_back(Identifier("c" + to_string(i)), LogicalType::INTEGER);
		types.push_back(LogicalType::STRUCT(std::move(children)));
	}
	const int64_t registered_cost = 7;
	const idx_t rule_count = 50;
	atomic<bool> done {false};
	atomic<idx_t> started_readers {0};
	atomic<idx_t> wrong_costs {0};
	atomic<idx_t> wrong_types {0};
	atomic<idx_t> missed_casts {0};

	std::vector<std::thread> readers;
	for (idx_t reader = 0; reader < 4; reader++) {
		readers.emplace_back([&]() {
			Connection con(db);
			GetCastFunctionInput input;
			bool started = false;
			while (!done) {
				for (idx_t i = 0; i < type_count; i += 31) {
					// a struct is not cast to an integer implicitly until its cast is registered
					auto cost = casts.ImplicitCastCost(nullptr, types[i], LogicalType::INTEGER);
					if (cost != registered_cost && cost != -1) {
						wrong_costs++;
					}
					casts.GetCastFunction(types[i], LogicalType::INTEGER, input);
				}
				// the registered rules match nothing
				LogicalType combined;
				if (!LogicalType::TryGetMaxLogicalType(*con.context, LogicalType::INTEGER, LogicalType::BIGINT,
				                                       combined) ||
				    combined != LogicalType::BIGINT) {
					wrong_types++;
				}
				if (!started) {
					started = true;
					started_readers++;
				}
			}
			// a thread that looked casts up before sees the casts that were registered since
			for (idx_t i = 0; i < type_count; i++) {
				missed_casts += casts.ImplicitCastCost(nullptr, types[i], LogicalType::INTEGER) != registered_cost;
			}
		});
	}
	// the registrations start when every reader looks casts up
	while (started_readers < readers.size()) {
		std::this_thread::yield();
	}
	std::thread rule_writer([&]() {
		for (idx_t i = 0; i < rule_count; i++) {
			casts.RegisterCombineTypesRule(CombineTypesRule {MatchesNoTypes, nullptr});
		}
	});
	// two threads register the casts, so a registration can find that another one came first
	std::thread cast_writer([&]() {
		for (idx_t i = 1; i < type_count; i += 2) {
			casts.RegisterCastFunction(types[i], LogicalType::INTEGER, BoundCastInfo(NullCastFunction),
			                           registered_cost);
		}
	});
	for (idx_t i = 0; i < type_count; i += 2) {
		casts.RegisterCastFunction(types[i], LogicalType::INTEGER, BoundCastInfo(NullCastFunction), registered_cost);
	}
	cast_writer.join();
	rule_writer.join();
	done = true;
	for (auto &reader : readers) {
		reader.join();
	}
	REQUIRE(wrong_costs == 0);
	REQUIRE(wrong_types == 0);
	REQUIRE(missed_casts == 0);
	idx_t registered = 0;
	for (idx_t i = 0; i < type_count; i++) {
		registered += casts.ImplicitCastCost(nullptr, types[i], LogicalType::INTEGER) == registered_cost;
	}
	REQUIRE(registered == type_count);
}

static LogicalType RegisteredLaterType() {
	child_list_t<LogicalType> children;
	children.emplace_back(Identifier("registered_later"), LogicalType::INTEGER);
	return LogicalType::STRUCT(std::move(children));
}

static BoundCastInfo RegisteringBindCast(BindCastInput &input, const LogicalType &source, const LogicalType &target) {
	// replaces the casts that the lookup of the caller goes through, and makes this thread read the new ones
	input.function_set.RegisterCastFunction(RegisteredLaterType(), LogicalType::INTEGER,
	                                        BoundCastInfo(NullCastFunction), 7);
	input.function_set.ImplicitCastCost(nullptr, RegisteredLaterType(), LogicalType::INTEGER);
	// no cast, so the lookup goes on with what it read before
	return BoundCastInfo(nullptr);
}

static bool MatchesIntegerAndBigint(const LogicalType &left, const LogicalType &right) {
	return (left.id() == LogicalTypeId::INTEGER && right.id() == LogicalTypeId::BIGINT) ||
	       (left.id() == LogicalTypeId::BIGINT && right.id() == LogicalTypeId::INTEGER);
}

static bool CombineToHugeint(LogicalTypeResolver &resolver, const LogicalType &left, const LogicalType &right,
                             LogicalType &result) {
	result = LogicalType::HUGEINT;
	return true;
}

//! The set that RegisteringRuleMatches registers a rule with, once
static optional_ptr<CastFunctionSet> rule_registration_set;

static bool RegisteringRuleMatches(const LogicalType &left, const LogicalType &right) {
	if (rule_registration_set) {
		auto &casts = *rule_registration_set;
		rule_registration_set = nullptr;
		// replaces the rules that the caller searches, and makes this thread read the new ones
		casts.RegisterCombineTypesRule(CombineTypesRule {MatchesIntegerAndBigint, CombineToHugeint});
		casts.ImplicitCastCost(nullptr, LogicalType::INTEGER, LogicalType::BIGINT);
	}
	// no match, so the caller goes on with the rules it read before
	return false;
}

//! Cast data that counts how often it is destroyed
struct CountedCastData : public BoundCastData {
	explicit CountedCastData(idx_t &destroyed_p) : destroyed(destroyed_p) {
	}
	~CountedCastData() override {
		destroyed++;
	}

	duckdb::unique_ptr<BoundCastData> Copy() const override {
		return make_uniq<CountedCastData>(destroyed);
	}

	idx_t &destroyed;
};

TEST_CASE("Test a cast that registers another cast while it is bound", "[api]") {
	DuckDB db(nullptr);
	auto &casts = DBConfig::GetConfig(*db.instance).GetCastFunctions();
	child_list_t<LogicalType> children;
	children.emplace_back(Identifier("registered_first"), LogicalType::INTEGER);
	auto source = LogicalType::STRUCT(std::move(children));
	casts.RegisterCastFunction(source, LogicalType::INTEGER, RegisteringBindCast, 7);

	REQUIRE(casts.ImplicitCastCost(nullptr, RegisteredLaterType(), LogicalType::INTEGER) == -1);
	GetCastFunctionInput input;
	casts.GetCastFunction(source, LogicalType::INTEGER, input);
	REQUIRE(casts.ImplicitCastCost(nullptr, RegisteredLaterType(), LogicalType::INTEGER) == 7);
	REQUIRE(casts.ImplicitCastCost(nullptr, source, LogicalType::INTEGER) == 7);
	// the cast that was registered first for two types stays, the second one is destroyed at once
	idx_t destroyed_casts = 0;
	casts.RegisterCastFunction(source, LogicalType::INTEGER,
	                           BoundCastInfo(NullCastFunction, make_uniq<CountedCastData>(destroyed_casts)), 11);
	REQUIRE(destroyed_casts == 1);
	REQUIRE(casts.ImplicitCastCost(nullptr, source, LogicalType::INTEGER) == 7);
	// the casts of one source type to several targets stay beside each other
	child_list_t<LogicalType> last_children;
	last_children.emplace_back(Identifier("registered_last"), LogicalType::INTEGER);
	auto last_target = LogicalType::STRUCT(std::move(last_children));
	casts.RegisterCastFunction(source, LogicalType::VARCHAR, BoundCastInfo(NullCastFunction), 3);
	casts.RegisterCastFunction(source, RegisteredLaterType(), BoundCastInfo(NullCastFunction), 4);
	casts.RegisterCastFunction(source, last_target, BoundCastInfo(NullCastFunction), 5);
	REQUIRE(casts.ImplicitCastCost(nullptr, source, LogicalType::INTEGER) == 7);
	REQUIRE(casts.ImplicitCastCost(nullptr, source, LogicalType::VARCHAR) == 3);
	REQUIRE(casts.ImplicitCastCost(nullptr, source, RegisteredLaterType()) == 4);
	REQUIRE(casts.ImplicitCastCost(nullptr, source, last_target) == 5);

	// a combine rule that registers another rule while the rules are searched
	Connection con(db);
	casts.RegisterCombineTypesRule(CombineTypesRule {RegisteringRuleMatches, nullptr});
	rule_registration_set = &casts;
	LogicalType combined;
	REQUIRE(LogicalType::TryGetMaxLogicalType(*con.context, LogicalType::INTEGER, LogicalType::BIGINT, combined));
	REQUIRE(combined == LogicalType::BIGINT);
	REQUIRE(!rule_registration_set);
	// the rule that it registered is applied from then on
	REQUIRE(LogicalType::TryGetMaxLogicalType(*con.context, LogicalType::INTEGER, LogicalType::BIGINT, combined));
	REQUIRE(combined == LogicalType::HUGEINT);
}

//! Cast data that looks a cast up in another database whenever it is copied or destroyed
struct LookupCastData : public BoundCastData {
	LookupCastData(CastFunctionSet &other_casts_p, const LogicalType &type_p)
	    : other_casts(other_casts_p), type(type_p) {
	}
	~LookupCastData() override {
		other_casts.ImplicitCastCost(nullptr, type, LogicalType::INTEGER);
	}

	duckdb::unique_ptr<BoundCastData> Copy() const override {
		other_casts.ImplicitCastCost(nullptr, type, LogicalType::INTEGER);
		return make_uniq<LookupCastData>(other_casts, type);
	}

	CastFunctionSet &other_casts;
	LogicalType type;
};

//! Looks a cast up when its thread ends
struct LookupAtThreadEnd {
	~LookupAtThreadEnd() {
		if (casts) {
			*cost = casts->ImplicitCastCost(nullptr, type, LogicalType::INTEGER);
		}
	}

	optional_ptr<CastFunctionSet> casts;
	LogicalType type;
	atomic<int64_t> *cost = nullptr;
};

//! Looks a cast up in another database when the vector that holds it is destroyed
struct LookupDataHolder : public AuxiliaryDataHolder {
	LookupDataHolder(CastFunctionSet &other_casts_p, const LogicalType &type_p)
	    : other_casts(other_casts_p), type(type_p) {
	}
	~LookupDataHolder() override {
		other_casts.ImplicitCastCost(nullptr, type, LogicalType::INTEGER);
	}

	CastFunctionSet &other_casts;
	LogicalType type;
};

TEST_CASE("Test casts of several databases on one thread", "[api]") {
	auto type = RegisteredLaterType();
	DuckDB first_db(nullptr);
	DuckDB second_db(nullptr);
	auto &first_casts = DBConfig::GetConfig(*first_db.instance).GetCastFunctions();
	auto &second_casts = DBConfig::GetConfig(*second_db.instance).GetCastFunctions();
	first_casts.RegisterCastFunction(type, LogicalType::INTEGER, BoundCastInfo(NullCastFunction), 3);
	second_casts.RegisterCastFunction(type, LogicalType::INTEGER, BoundCastInfo(NullCastFunction), 5);
	{
		DuckDB third_db(nullptr);
		auto &third_casts = DBConfig::GetConfig(*third_db.instance).GetCastFunctions();
		// the data of the cast looks a cast of the first database up when it is copied and when it is destroyed
		third_casts.RegisterCastFunction(type, LogicalType::INTEGER,
		                                 BoundCastInfo(NullCastFunction, make_uniq<LookupCastData>(first_casts, type)),
		                                 7);
		// a registration copies no cast
		third_casts.RegisterCastFunction(LogicalType::INTEGER, type, BoundCastInfo(NullCastFunction), 9);
		GetCastFunctionInput input;
		auto cast = third_casts.GetCastFunction(type, LogicalType::INTEGER, input);
		REQUIRE(cast.GetCastData());
		REQUIRE(third_casts.ImplicitCastCost(nullptr, type, LogicalType::INTEGER) == 7);
		REQUIRE(third_casts.ImplicitCastCost(nullptr, LogicalType::INTEGER, type) == 9);
	}
	for (idx_t i = 0; i < 3; i++) {
		REQUIRE(second_casts.ImplicitCastCost(nullptr, type, LogicalType::INTEGER) == 5);
		REQUIRE(first_casts.ImplicitCastCost(nullptr, type, LogicalType::INTEGER) == 3);
	}
	{
		DuckDB fourth_db(nullptr);
		auto &fourth_casts = DBConfig::GetConfig(*fourth_db.instance).GetCastFunctions();
		fourth_casts.RegisterCastFunction(type, LogicalType::INTEGER, BoundCastInfo(NullCastFunction), 11);
		REQUIRE(fourth_casts.ImplicitCastCost(nullptr, type, LogicalType::INTEGER) == 11);
	}
	// the thread read the casts of the fourth database last, which is gone
	REQUIRE(second_casts.ImplicitCastCost(nullptr, type, LogicalType::INTEGER) == 5);
	{
		DuckDB fifth_db(nullptr);
		auto &fifth_casts = DBConfig::GetConfig(*fifth_db.instance).GetCastFunctions();
		// an enum type whose values look a cast of the first database up when they are destroyed
		Vector values(LogicalType::VARCHAR, 2);
		values.SetValue(0, Value("a"));
		values.SetValue(1, Value("b"));
		values.AddAuxiliaryData(make_uniq<LookupDataHolder>(first_casts, type));
		auto enum_type = LogicalType::ENUM(values, 2);
		fifth_casts.RegisterCastFunction(enum_type, LogicalType::INTEGER, BoundCastInfo(NullCastFunction), 13);
		REQUIRE(fifth_casts.ImplicitCastCost(nullptr, enum_type, LogicalType::INTEGER) == 13);
	}
	// the enum type went with the fifth database and looked a cast of the first database up. The thread still holds
	// the casts of the fifth database, which refer to the type, and gives them up in the lookup of the second one
	REQUIRE(second_casts.ImplicitCastCost(nullptr, type, LogicalType::INTEGER) == 5);
	REQUIRE(first_casts.ImplicitCastCost(nullptr, type, LogicalType::INTEGER) == 3);
	// a thread that ends while it holds the casts of a database that is gone
	std::thread worker([&]() {
		DuckDB sixth_db(nullptr);
		auto &sixth_casts = DBConfig::GetConfig(*sixth_db.instance).GetCastFunctions();
		sixth_casts.RegisterCastFunction(type, LogicalType::INTEGER, BoundCastInfo(NullCastFunction), 17);
		sixth_casts.ImplicitCastCost(nullptr, type, LogicalType::INTEGER);
	});
	worker.join();
	REQUIRE(second_casts.ImplicitCastCost(nullptr, type, LogicalType::INTEGER) == 5);
	// an object of the thread that is created before the thread looks a cast up is destroyed after the thread gave
	// up its casts, and looks a cast up then
	atomic<int64_t> late_cost {0};
	std::thread late_worker([&]() {
		thread_local LookupAtThreadEnd late_lookup;
		late_lookup.casts = second_casts;
		late_lookup.type = type;
		late_lookup.cost = &late_cost;
		first_casts.ImplicitCastCost(nullptr, type, LogicalType::INTEGER);
	});
	late_worker.join();
	REQUIRE(late_cost == 5);
}

TEST_CASE("Test database maximum_threads argument", "[api]") {
	// default is number of hw threads
	// FIXME: not yet
	{
		DuckDB db(nullptr);
		auto file_system = make_uniq<VirtualFileSystem>();
		REQUIRE(db.NumberOfThreads() == DBConfig().GetSystemMaxThreads(*file_system));
	}
	// but we can set another value
	{
		DBConfig config;
		config.options.maximum_threads = 10;
		DuckDB db(nullptr, &config);
		REQUIRE(db.NumberOfThreads() == 10);
	}
	// zero is not erlaubt
	{
		DBConfig config;
		config.options.maximum_threads = 0;
		DuckDB db;
		REQUIRE_THROWS(db = DuckDB(nullptr, &config));
	}
}

TEST_CASE("Test external threads", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &config = DBConfig::GetConfig(*db.instance);
	auto options = config.GetOptions();

	con.Query("SET threads=13");
	REQUIRE(config.options.maximum_threads == 13);
	REQUIRE(db.NumberOfThreads() == 13);
	con.Query("SET external_threads=13");
	REQUIRE(Settings::Get<ExternalThreadsSetting>(config) == 13);
	REQUIRE(db.NumberOfThreads() == 13);

	con.Query("SET external_threads=0");
	REQUIRE(Settings::Get<ExternalThreadsSetting>(config) == 0);
	REQUIRE(db.NumberOfThreads() == 13);

	auto res = con.Query("SET external_threads=-1");
	REQUIRE(res->HasError());
	REQUIRE(StringUtil::Contains(res->GetError(), "out of range"));

	res = con.Query("SET external_threads=14");
	REQUIRE(res->HasError());
	REQUIRE(StringUtil::Contains(res->GetError(), "smaller"));

	con.Query("SET external_threads=5");
	REQUIRE(Settings::Get<ExternalThreadsSetting>(config) == 5);
	REQUIRE(db.NumberOfThreads() == 13);

	con.Query("RESET external_threads");
	REQUIRE(Settings::Get<ExternalThreadsSetting>(config) == 1);
	REQUIRE(db.NumberOfThreads() == 13);

	con.Query("RESET threads");
	auto file_system = make_uniq<VirtualFileSystem>();
	REQUIRE(config.options.maximum_threads == DBConfig().GetSystemMaxThreads(*file_system));
	REQUIRE(db.NumberOfThreads() == DBConfig().GetSystemMaxThreads(*file_system));
}

#ifndef DUCKDB_NO_THREADS
TEST_CASE("Test async threads", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &scheduler = TaskScheduler::GetScheduler(*con.context);

	con.Query("SET async_threads=0");
	REQUIRE(scheduler.NumberOfAsyncThreads() == 0);

	con.Query("SET async_threads=2");
	REQUIRE(scheduler.NumberOfAsyncThreads() == 2);
}

static idx_t ColumnDataScanMaxThreads(Connection &con, QueryResult &result,
                                      const OperatorPartitionInfo &partition_info) {
	PhysicalPlan physical_plan(Allocator::Get(*con.context));
	auto &scan = physical_plan.Make<PhysicalColumnDataScan>(result.GetTypes(), PhysicalOperatorType::COLUMN_DATA_SCAN,
	                                                        result.Collection().Count(), result.Collection());
	auto source_state = scan.GetGlobalSourceState(*con.context, partition_info);
	return source_state->MaxThreads();
}

#if STANDARD_VECTOR_SIZE <= 4096
TEST_CASE("Column data scan batch sizes preserve source parallelism", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=8"));

	const idx_t small_count = STANDARD_VECTOR_SIZE * 16;
	auto small_result = con.Query(StringUtil::Format("SELECT i FROM range(%llu) t(i)", small_count));
	REQUIRE(!small_result->HasError());
	auto &small_materialized = *small_result;

	REQUIRE(ColumnDataScanMaxThreads(con, small_materialized, OperatorPartitionInfo::NoPartitionInfo()) == 16);
	REQUIRE(ColumnDataScanMaxThreads(con, small_materialized, OperatorPartitionInfo::BatchIndex()) == 8);
	REQUIRE(ColumnDataScanMaxThreads(con, small_materialized,
	                                 OperatorPartitionInfo::BatchIndex(DEFAULT_ROW_GROUP_SIZE)) == 8);

#if STANDARD_VECTOR_SIZE >= 512
	const idx_t large_count = DEFAULT_ROW_GROUP_SIZE * 8 + STANDARD_VECTOR_SIZE;
	auto large_result = con.Query(StringUtil::Format("SELECT i FROM range(%llu) t(i)", large_count));
	REQUIRE(!large_result->HasError());
	auto &large_materialized = *large_result;
	REQUIRE(ColumnDataScanMaxThreads(con, large_materialized, OperatorPartitionInfo::BatchIndex()) == 9);
	REQUIRE(ColumnDataScanMaxThreads(con, large_materialized,
	                                 OperatorPartitionInfo::BatchIndex(DEFAULT_ROW_GROUP_SIZE)) == 9);
#endif
}
#endif
#endif

#ifdef DUCKDB_NO_THREADS
TEST_CASE("Test scheduling with no threads", "[api]") {
	DuckDB db(nullptr);
	Connection con1(db);
	Connection con2(db);

	const auto query_1 = con1.Submit("SELECT 42");
	const auto query_2 = con2.Submit("SELECT 42");
	// Get the completed pipelines. Because "executeTask" was never called, there should be no completed pipelines.
	auto query_1_pipelines = con1.context->GetExecutor().GetCompletedPipelines();
	REQUIRE((query_1_pipelines == 0));

	// Execute the second query
	query_2->Complete();
	REQUIRE_NO_FAIL(*query_2);

	// And even after that, there should still be no completed pipelines for the first query.
	query_1_pipelines = con1.context->GetExecutor().GetCompletedPipelines();
	REQUIRE((query_1_pipelines == 0));
	query_1->Complete();
	REQUIRE_NO_FAIL(*query_1);
}
#endif
