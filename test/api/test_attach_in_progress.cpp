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

static void CreateDatabaseFile(Connection &con, const string &path) {
	REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS setup"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE setup.t(i INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("DETACH setup"));
}

// registers the path under the name b, like an attach that has not created its database yet
static void RegisterAttachInProgress(Connection &con, const string &path, AttachOptions &options) {
	auto &db_manager = DatabaseManager::Get(*con.context);
	AttachInfo info;
	info.name = Identifier("b");
	info.path = FileSystem::GetFileSystem(*con.context).CanonicalizePath(path);
	REQUIRE(db_manager.InsertDatabasePath(info, options) == InsertDatabasePathResult::SUCCESS);
}

static void AttachInAnotherModeWhileAttaching(const string &file, bool read_only, bool other_alias) {
	auto path = TestCreatePath(file);
	DuckDB db(nullptr);
	Connection con(db);
	Connection waiting_con(db);
	CreateDatabaseFile(con, path);
	if (other_alias) {
		REQUIRE_NO_FAIL(con.Query("ATTACH '" + path + "' AS a (READ_ONLY)"));
	}

	unordered_map<string, Value> attach_kv;
	AttachOptions options(*con.context, attach_kv, read_only ? AccessMode::READ_ONLY : AccessMode::READ_WRITE);
	RegisterAttachInProgress(con, path, options);
	// a file registered for writing takes no second attach, so there the name appears for another file
	auto attach_path = read_only ? path : TestCreatePath("other_" + file);
	string attached_mode = read_only ? "READ_ONLY" : "READ_WRITE";
	string waiting_mode = read_only ? "READ_WRITE" : "READ_ONLY";

	duckdb::unique_ptr<QueryResult> waiting_result;
	duckdb::unique_ptr<QueryResult> attach_result;
	{
		DrainWatchdog watchdog(waiting_con);
		std::thread waiting([&]() {
			waiting_result = waiting_con.Query("ATTACH IF NOT EXISTS '" + path + "' AS b (" + waiting_mode + ")");
		});
		// the head start lets the other connection wait for the name before its database appears
		std::this_thread::sleep_for(std::chrono::milliseconds(500));
		attach_result = con.Query("ATTACH '" + attach_path + "' AS b (" + attached_mode + ")");
		waiting.join();
	}
	options.stored_database_path.reset();

	REQUIRE_NO_FAIL(*attach_result);
	REQUIRE(waiting_result->HasError());
	REQUIRE(StringUtil::Contains(waiting_result->GetError(), "already attached in " + attached_mode + " mode"));
}

TEST_CASE("Test ATTACH IF NOT EXISTS in another access mode while the name is being attached", "[api]") {
	SECTION("Read-only attach in progress") {
		AttachInAnotherModeWhileAttaching("attach_in_progress.db", true, false);
	}
	SECTION("Read-only attach in progress beside another alias") {
		AttachInAnotherModeWhileAttaching("attach_in_progress_alias.db", true, true);
	}
	SECTION("Read-write attach in progress") {
		AttachInAnotherModeWhileAttaching("attach_in_progress_read_write.db", false, false);
	}
}
