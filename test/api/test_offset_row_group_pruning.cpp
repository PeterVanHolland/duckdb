#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/storage/table/row_group_order_options.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"

using namespace duckdb;

// The optimizer chooses the row groups whose rows an OFFSET skips. These tests change the table before its scan starts
namespace {

//! Runs a statement of another connection between the planning and the scan of a query
struct StatementBehindPlanning : OptimizerExtensionInfo {
	explicit StatementBehindPlanning(Connection &writer_p) : writer(writer_p) {
	}

	Connection &writer;
	string statement;

	static void Run(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &) {
		auto &info = static_cast<StatementBehindPlanning &>(*input.info);
		// the plan of this statement comes here as well
		string statement;
		std::swap(statement, info.statement);
		if (!statement.empty()) {
			REQUIRE_NO_FAIL(info.writer.Query(statement));
		}
	}

	static shared_ptr<StatementBehindPlanning> Register(Connection &reader, Connection &writer) {
		auto info = make_shared_ptr<StatementBehindPlanning>(writer);
		OptimizerExtension extension;
		extension.optimize_function = Run;
		extension.optimizer_info = info;
		OptimizerExtension::Register(DBConfig::GetConfig(*reader.context), std::move(extension));
		return info;
	}
};

void AttachSmallRowGroups(Connection &con, const string &name) {
	auto path = TestCreatePath(name);
	DeleteDatabase(path);
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS data (ROW_GROUP_SIZE 2048)"));
}

idx_t SkippedRowGroupCount(Connection &con, const string &query) {
	auto plan = TestExtractPlan(con, query);
	reference<LogicalOperator> op = *plan;
	while (op.get().type != LogicalOperatorType::LOGICAL_GET) {
		op = *op.get().children[0];
	}
	return op.get().Cast<LogicalGet>().row_group_order_options->skipped_row_groups.size();
}

} // namespace

TEST_CASE("An offset skips the same rows when another connection changes the table", "[api][offset_pruning]") {
	DuckDB db(nullptr);
	Connection reader(db);
	Connection writer(db);
	AttachSmallRowGroups(reader, "offset_changed_table.db");
	auto behind_planning = StatementBehindPlanning::Register(reader, writer);

	struct Change {
		string statement;
		string order;
		int64_t offset;
		int64_t expected;
	};
	const vector<Change> changes = {{"INSERT INTO data.t VALUES (-1)", "ASC", 2048, 2048},
	                                {"INSERT INTO data.t VALUES (5000)", "DESC", 2500, 2499},
	                                {"INSERT INTO data.t FROM range(-5000, 0)", "ASC", 2048, 2048},
	                                {"UPDATE data.t SET i = -1 WHERE i = 4999", "ASC", 2048, 2048}};
	for (auto &change : changes) {
		CAPTURE(change.statement);
		REQUIRE_NO_FAIL(reader.Query("CREATE OR REPLACE TABLE data.t AS FROM range(5000) r(i)"));
		const string query =
		    "SELECT i FROM data.t ORDER BY i " + change.order + " LIMIT 1 OFFSET " + to_string(change.offset);
		REQUIRE(SkippedRowGroupCount(reader, query) == 1);
		behind_planning->statement = change.statement;
		auto result = reader.Query(query);
		REQUIRE(behind_planning->statement.empty());
		REQUIRE(CHECK_COLUMN(*result, 0, {Value::BIGINT(change.expected)}));
	}
}

TEST_CASE("An offset skips the same rows when a checkpoint could merge row groups", "[api][offset_pruning]") {
	DuckDB db(nullptr);
	Connection reader(db);
	Connection writer(db);
	AttachSmallRowGroups(reader, "offset_checkpoint.db");
	auto behind_planning = StatementBehindPlanning::Register(reader, writer);

	// an INSERT behind a checkpoint fills a new row group, and the open transaction prevents their merge
	REQUIRE_NO_FAIL(writer.Query("CREATE TABLE data.t (i BIGINT)"));
	reader.BeginTransaction();
	REQUIRE_NO_FAIL(reader.Query("FROM data.t"));
	REQUIRE_NO_FAIL(writer.Query("INSERT INTO data.t FROM range(0, 100)"));
	REQUIRE_NO_FAIL(writer.Query("CHECKPOINT data"));
	REQUIRE_NO_FAIL(writer.Query("INSERT INTO data.t FROM range(100, 200)"));
	reader.Commit();

	const string query = "SELECT i FROM data.t ORDER BY i LIMIT 1 OFFSET 100";
	REQUIRE(SkippedRowGroupCount(reader, query) == 1);
	behind_planning->statement = "CHECKPOINT data";
	auto result = reader.Query(query);
	REQUIRE(behind_planning->statement.empty());
	REQUIRE(CHECK_COLUMN(*result, 0, {Value::BIGINT(100)}));

	// a checkpoint merges them when the query has ended
	REQUIRE_NO_FAIL(writer.Query("DELETE FROM data.t WHERE i = 0"));
	REQUIRE_NO_FAIL(writer.Query("CHECKPOINT data"));
	REQUIRE(SkippedRowGroupCount(reader, query) == 0);
	result = writer.Query("SELECT count(DISTINCT row_group_id) FROM pragma_storage_info('data.t')");
	REQUIRE(CHECK_COLUMN(*result, 0, {1}));
}

TEST_CASE("An offset skips no row group while row groups can be merged", "[api][offset_pruning]") {
	DuckDB db(nullptr);
	Connection con(db);
	AttachSmallRowGroups(con, "offset_vacuum_lock.db");
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE data.t AS FROM range(5000) r(i)"));
	const string query = "SELECT i FROM data.t ORDER BY i LIMIT 1 OFFSET 2048";
	REQUIRE(SkippedRowGroupCount(con, query) == 1);

	con.BeginTransaction();
	auto &transaction_manager = DuckTransactionManager::Get(Catalog::GetCatalog(*con.context, "data").GetAttached());
	con.Commit();
	{
		auto vacuum_lock = transaction_manager.TryGetVacuumLock();
		REQUIRE(bool(vacuum_lock));
		REQUIRE(SkippedRowGroupCount(con, query) == 0);
		auto result = con.Query(query);
		REQUIRE(CHECK_COLUMN(*result, 0, {Value::BIGINT(2048)}));
	}

	// the transaction of the query holds the lock to its end
	con.BeginTransaction();
	REQUIRE_NO_FAIL(con.Query(query));
	REQUIRE(!transaction_manager.TryGetVacuumLock());
	con.Commit();
	REQUIRE(bool(transaction_manager.TryGetVacuumLock()));
}
