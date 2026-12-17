#include "catch.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/string_util.hpp"
#include "test_helpers.hpp"

using namespace duckdb;

namespace {

//! Serves the files below one local directory, a read without a position returns at most 16 bytes
class ShortReadFileSystem : public LocalFileSystem {
public:
	explicit ShortReadFileSystem(string directory_p) : directory(std::move(directory_p)) {
	}

	string GetName() const override {
		return "ShortReadFileSystem";
	}

	bool CanHandleFile(const string &path) override {
		return StringUtil::StartsWith(path, directory);
	}

	int64_t Read(FileHandle &handle, void *buffer, int64_t nr_bytes) override {
		return LocalFileSystem::Read(handle, buffer, MinValue<int64_t>(nr_bytes, 16));
	}

private:
	const string directory;
};

} // namespace

TEST_CASE("IMPORT DATABASE reads its scripts from a file system that returns short reads", "[api]") {
	auto export_path = TestJoinPath(LocalTestDirectoryPath(), "import_short_read");
	DuckDB source(nullptr);
	Connection source_con(source);
	REQUIRE_NO_FAIL(source_con.Query("CREATE TABLE short_read_numbers AS SELECT range AS i FROM range(5)"));
	REQUIRE_NO_FAIL(source_con.Query("CREATE TABLE short_read_texts AS SELECT 'row ' || range AS s FROM range(3)"));
	REQUIRE_NO_FAIL(source_con.Query(StringUtil::Format("EXPORT DATABASE %s (FORMAT csv)", SQLString(export_path))));

	DuckDB db(nullptr);
	Connection con(db);
	FileSystem::GetFileSystem(*con.context).RegisterSubSystem(make_uniq<ShortReadFileSystem>(export_path));
	REQUIRE_NO_FAIL(con.Query(StringUtil::Format("IMPORT DATABASE %s", SQLString(export_path))));
	auto result = con.Query("SELECT (SELECT sum(i) FROM short_read_numbers), (SELECT max(s) FROM short_read_texts)");
	REQUIRE(CHECK_COLUMN(result, 0, {10}));
	REQUIRE(CHECK_COLUMN(result, 1, {"row 2"}));
}
