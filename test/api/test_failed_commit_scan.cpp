#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/common/virtual_file_system.hpp"
#include "duckdb/execution/index/index_type_set.hpp"
#include "duckdb/execution/operator/aggregate/physical_ungrouped_aggregate.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/aggregate/distributive_functions.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/partition_stats.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/row_group_collection.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/transaction/duck_transaction.hpp"

#include <chrono>
#include <condition_variable>
#include <thread>

using namespace duckdb;

// A commit puts its rows into the table while it can still fail. These tests check that nobody reads them before
// the commit has succeeded
namespace {

//! Parks the thread that enters it while it is armed
class Gate {
public:
	void Arm() {
		lock_guard<mutex> guard(lock);
		armed = true;
	}
	//! Whether the gate was armed
	bool Enter() {
		unique_lock<mutex> guard(lock);
		if (!armed) {
			return false;
		}
		parked = true;
		cv.notify_all();
		cv.wait(guard, [&]() { return !armed; });
		return true;
	}
	bool WaitUntilParked() {
		unique_lock<mutex> guard(lock);
		return cv.wait_for(guard, std::chrono::seconds(60), [&]() { return parked; });
	}
	void Release() {
		{
			lock_guard<mutex> guard(lock);
			armed = false;
		}
		cv.notify_all();
	}

private:
	mutex lock;
	std::condition_variable cv;
	bool armed = false;
	bool parked = false;
};

class GatedFileSystem : public LocalFileSystem {
public:
	using LocalFileSystem::Write;

	//! The last step of a commit that can fail is to write its marker into the WAL
	int64_t Write(FileHandle &handle, void *buffer, int64_t nr_bytes) override {
		if (StringUtil::Contains(handle.GetPath(), ".wal") && commit_gate.Enter() && commit_fails) {
			throw IOException("Injected WAL write failure");
		}
		return LocalFileSystem::Write(handle, buffer, nr_bytes);
	}
	//! A checkpoint writes the blocks of a small table before it replaces the row groups of the table
	void Write(FileHandle &handle, void *buffer, int64_t nr_bytes, idx_t location) override {
		checkpoint_gate.Enter();
		LocalFileSystem::Write(handle, buffer, nr_bytes, location);
	}

	Gate commit_gate;
	Gate checkpoint_gate;
	bool commit_fails = false;
};

//! A commit that is parked while its rows are in the table, and a transaction that began before it
struct ParkedCommit {
	explicit ParkedCommit(bool commit_fails, idx_t row_group_size = DEFAULT_ROW_GROUP_SIZE) {
		auto path = TestCreatePath("failed_commit_scan.db");
		DeleteDatabase(path);
		auto fs = make_uniq<GatedFileSystem>();
		fs->commit_fails = commit_fails;
		gates = *fs;
		DBConfig config;
		config.file_system = make_uniq<VirtualFileSystem>(std::move(fs));
		db = make_uniq<DuckDB>(nullptr, &config);
		for (auto con : {&setup, &reader, &writer, &checkpointer}) {
			*con = make_uniq<Connection>(*db);
		}
		REQUIRE_NO_FAIL(setup->Query("SET threads = 1"));
		REQUIRE_NO_FAIL(
		    setup->Query("ATTACH '" + path + "' AS data (ROW_GROUP_SIZE " + to_string(row_group_size) + ")"));
		for (auto con : {&setup, &reader, &writer, &checkpointer}) {
			REQUIRE_NO_FAIL((*con)->Query("USE data"));
		}
	}
	~ParkedCommit() {
		gates->checkpoint_gate.Release();
		gates->commit_gate.Release();
		scan_gate.Release();
		for (auto thread : {&commit_thread, &reader_thread, &checkpoint_thread}) {
			if (thread->joinable()) {
				thread->join();
			}
		}
	}

	//! The transaction of the reader begins with the given query
	void Begin(const string &query) {
		REQUIRE_NO_FAIL(reader->Query("BEGIN"));
		expected = reader->Query(query)->ToString();
	}
	void StartCommit(const string &insert) {
		REQUIRE_NO_FAIL(writer->Query("BEGIN"));
		REQUIRE_NO_FAIL(writer->Query(insert));
		gates->commit_gate.Arm();
		commit_thread = std::thread([this]() { commit_result = writer->Query("COMMIT"); });
		REQUIRE(gates->commit_gate.WaitUntilParked());
	}
	void FinishCommit() {
		gates->commit_gate.Release();
		commit_thread.join();
		REQUIRE(commit_result->HasError() == gates->commit_fails);
	}
	//! Runs a statement in the transaction of the reader
	void StartStatement(const string &query) {
		reader_thread = std::thread([this, query]() { reader_result = reader->Query(query); });
	}
	//! Runs a statement that waits for the commit
	void RunWaitingStatement(const string &query) {
		StartStatement(query);
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		FinishCommit();
		reader_thread.join();
	}

	optional_ptr<GatedFileSystem> gates;
	Gate scan_gate;
	unique_ptr<DuckDB> db;
	unique_ptr<Connection> setup;
	unique_ptr<Connection> reader;
	unique_ptr<Connection> writer;
	unique_ptr<Connection> checkpointer;
	std::thread commit_thread;
	std::thread reader_thread;
	std::thread checkpoint_thread;
	string expected;
	unique_ptr<QueryResult> commit_result;
	unique_ptr<QueryResult> reader_result;
	unique_ptr<QueryResult> checkpoint_result;
};

//! The plan of an index type that only counts the rows it is built from
PhysicalOperator &PlanCountingIndex(PlanIndexInput &input) {
	FunctionBinder binder(input.context);
	vector<unique_ptr<Expression>> aggregates;
	aggregates.push_back(
	    binder.BindAggregateFunction(CountStarFun::GetFunction(), {}, nullptr, AggregateType::NON_DISTINCT));
	auto &result =
	    input.planner.Make<PhysicalUngroupedAggregate>(vector<LogicalType> {LogicalType::BIGINT}, std::move(aggregates),
	                                                   1, TupleDataValidityType::CAN_HAVE_NULL_VALUES);
	result.children.push_back(input.table_scan);
	return result;
}

} // namespace

TEST_CASE("A scan does not read the rows of a commit that fails while it runs", "[api][failed_commit]") {
	const string query = "SELECT count(*), sum(a) FROM t WHERE park_scan(a) AND park_scan(b) AND (b = 1 OR a < b)";

	// the version info of a vector that starts behind the last row is dropped when a commit fails
	for (idx_t row_count : {idx_t(40), idx_t(STANDARD_VECTOR_SIZE)}) {
		for (bool one_task_per_vector : {false, true}) {
			ParkedCommit commit(true);
			if (one_task_per_vector) {
				commit.reader->ForceParallelism();
			}
			auto park_scan = [&](DataChunk &args, ExpressionState &, Vector &result) {
				UnaryExecutor::Execute<int64_t, bool>(args.data[0], result, args.size(), [&](int64_t) {
					commit.scan_gate.Enter();
					return true;
				});
			};
			auto &context = *commit.setup->context;
			context.RunFunctionInTransaction([&]() {
				CreateScalarFunctionInfo info(ScalarFunction("park_scan", vector<LogicalType> {LogicalType::BIGINT},
				                                             LogicalType::BOOLEAN, park_scan));
				Catalog::GetSystemCatalog(context).CreateFunction(context, info);
			});
			REQUIRE_NO_FAIL(commit.setup->Query("CREATE TABLE t AS SELECT range AS a, range % 4 AS b FROM range(" +
			                                    to_string(row_count) + ")"));
			commit.Begin(query);
			commit.StartCommit("INSERT INTO t SELECT 1000, 1 FROM range(5000)");
			commit.scan_gate.Arm();
			commit.StartStatement(query);
			REQUIRE(commit.scan_gate.WaitUntilParked());
			commit.FinishCommit();
			commit.scan_gate.Release();
			commit.reader_thread.join();
			REQUIRE_NO_FAIL(*commit.reader_result);
			REQUIRE(commit.reader_result->ToString() == commit.expected);
		}
	}
}

TEST_CASE("A statement that needs all rows of a table waits for a running commit", "[api][failed_commit]") {
	const string create_table =
	    "CREATE TABLE t AS SELECT range AS a, 1 AS b FROM range(" + to_string(STANDARD_VECTOR_SIZE) + ")";
	const string insert = "INSERT INTO t VALUES (1000, NULL)";
	const string query = "SELECT count(*), sum(a) FROM t";

	for (bool commit_fails : {true, false}) {
		const auto new_count = int64_t(STANDARD_VECTOR_SIZE + (commit_fails ? 0 : 1));
		for (auto alter : {"ADD COLUMN c BIGINT DEFAULT 3", "DROP COLUMN b", "ALTER b SET DATA TYPE HUGEINT"}) {
			ParkedCommit commit(commit_fails);
			REQUIRE_NO_FAIL(commit.setup->Query(create_table));
			commit.Begin(query);
			commit.StartCommit(insert);
			commit.RunWaitingStatement(string("ALTER TABLE t ") + alter);
			REQUIRE_NO_FAIL(*commit.reader_result);
			REQUIRE(commit.reader->Query(query)->ToString() == commit.expected);
			REQUIRE_NO_FAIL(commit.reader->Query("COMMIT"));

			// neither the next append nor a checkpoint brings back the row of a commit that failed
			for (auto statement : {"INSERT INTO t (a) VALUES (7)", "CHECKPOINT"}) {
				REQUIRE_NO_FAIL(commit.setup->Query(statement));
				auto result = commit.setup->Query(query);
				REQUIRE(CHECK_COLUMN(*result, 0, {Value::BIGINT(new_count + 1)}));
			}
		}
		{
			ParkedCommit commit(commit_fails);
			REQUIRE_NO_FAIL(commit.setup->Query(create_table));
			commit.Begin(query);
			commit.StartCommit(insert);
			commit.RunWaitingStatement("ALTER TABLE t ALTER b SET NOT NULL");
			REQUIRE(commit.reader_result->HasError() == !commit_fails);
		}
		{
			ParkedCommit commit(commit_fails);
			IndexType index_type;
			index_type.name = "COUNTING";
			index_type.create_plan = PlanCountingIndex;
			DBConfig::GetConfig(*commit.db->instance).GetIndexTypes().RegisterIndexType(index_type);
			REQUIRE_NO_FAIL(commit.setup->Query(create_table));
			commit.Begin(query);
			commit.StartCommit(insert);
			commit.RunWaitingStatement("CREATE INDEX i ON t USING COUNTING (a)");
			REQUIRE(CHECK_COLUMN(*commit.reader_result, 0, {Value::BIGINT(new_count)}));
		}
	}
}

TEST_CASE("The storage hands out the rows of a commit when it has succeeded", "[api][failed_commit]") {
	struct Scenario {
		string setup;
		row_t last_row_id;
		idx_t row_count;
		string insert;
		idx_t insert_count;
		bool checkpoint;
	};
	const vector<Scenario> scenarios {
	    // the new row begins a vector
	    {"CREATE TABLE t AS FROM range(2048) t(a)", 2047, 2048, "INSERT INTO t VALUES (1000)", 1, false},
	    // the commit takes over the row groups that the INSERT has written
	    {"CREATE TABLE t AS FROM range(100) t(a)", 99, 100, "INSERT INTO t FROM range(5000)", 5000, false},
	    // an ordered scan leaves out row groups with rows of the commit
	    {"CREATE TABLE t AS FROM range(10000) t(a)", 9999, 10000, "INSERT INTO t FROM range(10000, 20000)", 10000,
	     false},
	    // a checkpoint has moved the rows to lower row ids
	    {"CREATE TABLE t AS FROM range(8192) t(a); DELETE FROM t WHERE a % 50 != 0; CHECKPOINT", 163, 164,
	     "INSERT INTO t VALUES (1000)", 1, false},
	    // a checkpoint has dropped the first row groups
	    {"CREATE TABLE t AS FROM range(6144) t(a); DELETE FROM t WHERE a < 6000; CHECKPOINT", 6143, 144,
	     "INSERT INTO t VALUES (1000)", 1, false},
	    // a checkpoint replaces the row groups while the commit runs
	    {"CREATE TABLE t AS FROM range(100) t(a)", 99, 100, "INSERT INTO t VALUES (1000)", 1, true}};

	for (auto &scenario : scenarios) {
		for (bool commit_fails : {true, false}) {
			CAPTURE(scenario.setup, scenario.insert, scenario.checkpoint, commit_fails);
			ParkedCommit commit(commit_fails, 4096);
			REQUIRE_NO_FAIL(commit.setup->Query(scenario.setup));
			auto last_row_id = scenario.last_row_id;
			auto row_count = scenario.row_count;
			commit.Begin("FROM t");
			if (scenario.checkpoint) {
				// the checkpoint lets other transactions write when one of them needs the state before the last commit
				REQUIRE_NO_FAIL(commit.setup->Query("CREATE TABLE u (i INTEGER)"));
				commit.gates->checkpoint_gate.Arm();
				commit.checkpoint_thread =
				    std::thread([&]() { commit.checkpoint_result = commit.checkpointer->Query("CHECKPOINT"); });
				REQUIRE(commit.gates->checkpoint_gate.WaitUntilParked());
				// the checkpoint does not write this row, but the row groups that it puts in place have it
				REQUIRE_NO_FAIL(commit.setup->Query("INSERT INTO t VALUES (2000)"));
				last_row_id++;
				row_count++;
			}
			commit.StartCommit(scenario.insert);

			auto &context = *commit.reader->context;
			context.RunFunctionInTransaction([&]() {
				auto &table = Catalog::GetEntry<TableCatalogEntry>(context, QualifiedName(Identifier("t")));
				auto &storage = table.GetStorage();
				auto &rows = *storage.GetRowGroupCollection();
				auto &transaction = DuckTransaction::Get(context, table.ParentCatalog());
				const vector<StorageIndex> column_ids {StorageIndex(0)};

				// the latest committed state, for which the rows of the commit are no longer hidden by their version
				TransactionData latest(MAX_TRANSACTION_ID, VisibilityBound::Before(MAX_COMMIT_ID));
				// an ordered scan reads or leaves out each of its rows
				auto count_scan_rows = [&]() {
					idx_t count = 0;
					for (auto order_type : {OrderType::ASCENDING, OrderType::DESCENDING}) {
						const auto order_by =
						    order_type == OrderType::ASCENDING ? OrderByStatistics::MIN : OrderByStatistics::MAX;
						RowGroupOrderOptions options(column_ids[0], order_by, order_type, OrderByNullType::NULLS_LAST,
						                             OrderByColumnType::NUMERIC, 1);
						ParallelTableScanState state;
						state.scan_state.reorderer = make_uniq<RowGroupReorderer>(options, latest);
						storage.InitializeParallelScan(context, state, {ColumnIndex(0)});
						TableScanState scan;
						scan.Initialize(column_ids, context);
						count = state.scan_state.skipped_rows;
						for (auto rows = storage.NextParallelScan(context, state, scan); rows.IsValid();
						     rows = storage.NextParallelScan(context, state, scan)) {
							count += rows.GetIndex();
						}
						REQUIRE(count == state.scan_state.total_rows);
					}
					return count;
				};
				const auto scan_row_count = count_scan_rows();
				DataChunk chunk;
				chunk.Initialize(context, {LogicalType::BIGINT});
				auto verify_latest_rows = [&](bool has_new_rows) {
					row_t ids[] = {last_row_id, last_row_id + 1};
					REQUIRE(rows.CanFetch(latest, ids[0]));
					REQUIRE(rows.CanFetch(latest, ids[1]) == has_new_rows);
					Vector row_ids(LogicalType::ROW_TYPE, data_ptr_cast(ids), 2);
					ColumnFetchState state(context);
					chunk.Reset();
					storage.FetchCommitted(chunk, column_ids, row_ids, 2, state);
					REQUIRE(chunk.size() == (has_new_rows ? 2 : 1));
					idx_t count = 0;
					for (auto &partition : rows.GetPartitionStats(latest)) {
						count += partition.count;
					}
					REQUIRE(count == row_count + (has_new_rows ? scenario.insert_count : 0));
					REQUIRE(count_scan_rows() == scan_row_count + (has_new_rows ? scenario.insert_count : 0));
				};
				TableScanState scan;
				storage.InitializeScan(context, transaction, scan, column_ids);
				if (scenario.checkpoint) {
					commit.gates->checkpoint_gate.Release();
					for (idx_t i = 0; i < 60000; i++) {
						TableScanState new_scan;
						storage.InitializeScan(context, transaction, new_scan, column_ids);
						if (new_scan.table_state.row_groups != scan.table_state.row_groups) {
							break;
						}
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					}
				}
				verify_latest_rows(false);
				commit.FinishCommit();
				verify_latest_rows(!commit_fails);

				idx_t scan_count = 0;
				do {
					chunk.Reset();
					storage.Scan(transaction, chunk, scan);
					scan_count += chunk.size();
				} while (chunk.size() > 0);
				REQUIRE(scan_count == scenario.row_count);
			});
		}
	}
}

TEST_CASE("An ordered scan leaves out no row group because of a running commit", "[api][failed_commit]") {
	// the first commit adds a row group that overlaps the others, the second one adds three that do not
	for (auto insert : {"INSERT INTO t VALUES (10000), (1)", "INSERT INTO t FROM range(10000, 15000)"}) {
		ParkedCommit commit(true, 2048);
		REQUIRE_NO_FAIL(commit.setup->Query("CREATE TABLE t AS SELECT 5000 - range AS a FROM range(5000)"));
		commit.Begin("FROM t");
		commit.StartCommit(insert);
		auto result = commit.reader->Query("SELECT a FROM t ORDER BY a DESC LIMIT 1");
		REQUIRE(CHECK_COLUMN(*result, 0, {Value::BIGINT(5000)}));
		result = commit.reader->Query("SELECT a FROM t ORDER BY a DESC LIMIT 1 OFFSET 2100");
		REQUIRE(CHECK_COLUMN(*result, 0, {Value::BIGINT(2900)}));
		commit.FinishCommit();
	}
}

TEST_CASE("The progress of a scan leaves out the rows of a running commit", "[api][failed_commit]") {
	ParkedCommit commit(true);
	REQUIRE_NO_FAIL(commit.setup->Query("CREATE TABLE t AS FROM range(20000) r(a)"));
	REQUIRE_NO_FAIL(commit.reader->Query("SET debug_verify_progress = 'error'"));
	commit.Begin("SELECT sum(a) FROM t");
	commit.StartCommit("INSERT INTO t FROM range(10000)");
	auto result = commit.reader->Query("SELECT sum(a) FROM t");
	REQUIRE(result->ToString() == commit.expected);
	commit.FinishCommit();
}

namespace {

//! Lets a commit fail behind the look of the optimizer at the row groups of a table
struct FailedCommitBehindPartitionStats {
	static Connection *writer;
	static table_function_get_partition_stats_t get_partition_stats;

	static vector<PartitionStatistics> GetPartitionStats(ClientContext &context, GetPartitionStatsInput &input) {
		auto result = get_partition_stats(context, input);
		REQUIRE_FAIL(writer->Query("INSERT INTO file.t VALUES (1000)"));
		return result;
	}

	static void Install(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
		if (plan->type == LogicalOperatorType::LOGICAL_GET) {
			auto &function = plan->Cast<LogicalGet>().function;
			get_partition_stats = function.get_partition_stats;
			function.get_partition_stats = GetPartitionStats;
		}
		for (auto &child : plan->children) {
			Install(input, child);
		}
	}
};

Connection *FailedCommitBehindPartitionStats::writer = nullptr;
table_function_get_partition_stats_t FailedCommitBehindPartitionStats::get_partition_stats = nullptr;

} // namespace

TEST_CASE("The largest value of a table does not come from a commit that fails", "[api][failed_commit]") {
	auto path = TestCreatePath("failed_commit_max.db");
	DeleteDatabase(path);
	DuckDB db(nullptr);
	Connection reader(db);
	Connection writer(db);
	// an indexed table of this version keeps its row ids, so an INSERT appends to the row group of the checkpoint
	REQUIRE_NO_FAIL(reader.Query("ATTACH '" + path + "' AS file (STORAGE_VERSION 'v1.0.0')"));
	REQUIRE_NO_FAIL(reader.Query("CREATE TABLE file.t(a INTEGER PRIMARY KEY)"));
	REQUIRE_NO_FAIL(reader.Query("INSERT INTO file.t FROM range(100)"));
	REQUIRE_NO_FAIL(reader.Query("CHECKPOINT file"));
	REQUIRE_NO_FAIL(reader.Query("SET GLOBAL debug_force_commit_failure = true"));

	OptimizerExtension extension;
	extension.pre_optimize_function = FailedCommitBehindPartitionStats::Install;
	OptimizerExtension::Register(DBConfig::GetConfig(*reader.context), std::move(extension));
	FailedCommitBehindPartitionStats::writer = &writer;
	auto result = reader.Query("SELECT max(a) FROM file.t");
	REQUIRE(CHECK_COLUMN(*result, 0, {Value::INTEGER(99)}));
}
