#include "catch.hpp"
#include "test_helpers.hpp"
#include "result_wait_helpers.hpp"
#include "duckdb/common/file_system.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/parsed_data/attach_info.hpp"

#include <chrono>
#include <thread>

using namespace duckdb;

static void AttachInAnotherModeWhileAttaching(bool other_alias) {
	auto path = TestCreatePath(other_alias ? "attach_in_progress_alias.db" : "attach_in_progress.db");
	DuckDB db(nullptr);
	Connection con(db);
	Connection waiting_con(db);
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS setup"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE setup.t(i INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("DETACH setup"));
	if (other_alias) {
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS a (READ_ONLY)"));
	}

	// an attach that has registered its path and not created its database yet
	auto &db_manager = DatabaseManager::Get(*con.context);
	AttachInfo info;
	info.name = Identifier("b");
	info.path = FileSystem::GetFileSystem(*con.context).CanonicalizePath(path);
	unordered_map<string, Value> attach_kv;
	AttachOptions options(*con.context, attach_kv, AccessMode::READ_ONLY);
	REQUIRE(db_manager.InsertDatabasePath(info, options) == InsertDatabasePathResult::SUCCESS);

	duckdb::unique_ptr<QueryResult> waiting_result;
	duckdb::unique_ptr<QueryResult> attach_result;
	{
		DrainWatchdog watchdog(waiting_con);
		std::thread waiting(
		    [&]() { waiting_result = waiting_con.Query("ATTACH IF NOT EXISTS '" + path + "' AS b (READ_WRITE)"); });
		// the head start lets the other connection wait for the name before its database appears
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		attach_result = con.Query("ATTACH '" + path + "' AS b (READ_ONLY)");
		waiting.join();
	}
	options.stored_database_path.reset();

	REQUIRE_NO_FAIL(*attach_result);
	REQUIRE(waiting_result->HasError());
	REQUIRE(StringUtil::Contains(waiting_result->GetError(), "already attached in READ_ONLY mode"));
}

TEST_CASE("Test ATTACH IF NOT EXISTS in another access mode while the name is being attached", "[api]") {
	AttachInAnotherModeWhileAttaching(false);
	AttachInAnotherModeWhileAttaching(true);
}
