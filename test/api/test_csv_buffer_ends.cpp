#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/execution/operator/csv_scanner/csv_buffer_manager.hpp"
#include "duckdb/execution/operator/csv_scanner/csv_reader_options.hpp"
#include "duckdb/execution/operator/csv_scanner/csv_state_machine.hpp"
#include "duckdb/execution/operator/csv_scanner/csv_state_machine_cache.hpp"
#include "test_helpers.hpp"

#include <fstream>

using namespace duckdb;

static shared_ptr<CSVStateMachine> IgnoredErrorsStateMachine(ClientContext &context, CSVReaderOptions &options,
                                                             const char quote, const char escape) {
	options.ignore_errors.Set(true);
	options.dialect_options.state_machine_options =
	    CSVStateMachineOptions(";", quote, escape, '\0', NewLineIdentifier::SINGLE_N);
	auto &cache = CSVStateMachineCache::Get(context);
	return make_shared_ptr<CSVStateMachine>(cache.Get(options.dialect_options.state_machine_options), options);
}

TEST_CASE("CSV buffer manager: a scan that ignores errors reads a buffer end on from the buffers before it", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	// a quoted value with line breaks reaches from the second buffer of 32 bytes into the fifth
	string content;
	for (idx_t row = 0; row < 4; row++) {
		content += "123456;\n";
	}
	content += "\"aaaaaa\n";
	for (idx_t line = 0; line < 28; line++) {
		content += "5;6\n";
	}
	content += "b\";8\n8;9\n";
	auto path = TestCreatePath("csv_buffer_ends.csv");
	{
		std::ofstream file(path, std::ios::binary);
		file << content;
	}
	CSVReaderOptions options;
	options.buffer_size_option.Set(32);
	auto state_machine = IgnoredErrorsStateMachine(*con.context, options, '"', '"');

	auto in_order = CSVBufferManager::Open(*con.context, options, OpenFileInfo(path));
	in_order->ReadBufferEnds(state_machine, 32, 0, 0);
	for (idx_t buffer_idx = 1; buffer_idx < 4; buffer_idx++) {
		REQUIRE(in_order->GetBuffer(buffer_idx));
	}
	CSVBufferEnd expected;
	REQUIRE(in_order->GetBufferEnd(2, expected));
	REQUIRE(expected.exact);
	REQUIRE(expected.state == CSVState::QUOTED_NEW_LINE);
	REQUIRE(in_order->GetBufferEnd(3, expected));
	REQUIRE(expected.exact);
	REQUIRE(expected.state == CSVState::QUOTED_NEW_LINE);

	// the last buffer first, neither end has an exact end before it yet
	auto manager = CSVBufferManager::Open(*con.context, options, OpenFileInfo(path));
	manager->ReadBufferEnds(state_machine, 32, 0, 0);
	REQUIRE(manager->GetBuffer(3));
	REQUIRE(manager->GetBuffer(2));
	CSVBufferEnd end;
	REQUIRE(manager->GetBufferEnd(3, end));
	REQUIRE(end.exact);
	REQUIRE(end.state == expected.state);
}

TEST_CASE("CSV buffer manager: the bytes of a scan that ignores errors settle no state inside quotes", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	CSVReaderOptions options;
	auto quoted = IgnoredErrorsStateMachine(*con.context, options, '"', '"');
	const string bytes = "5;6\n5;6\"";
	auto end = CSVBufferManager::ScanBufferEnd(bytes.c_str(), bytes.size(), DConstants::INVALID_INDEX, *quoted);
	REQUIRE(!end.exact);
	REQUIRE(!end.known);

	// without a quote character every line break ends a row, also behind an escape that works inside quotes alone
	CSVReaderOptions unquoted_options;
	auto unquoted = IgnoredErrorsStateMachine(*con.context, unquoted_options, '\0', '\\');
	const string line = "5;6\\\n5;6";
	end = CSVBufferManager::ScanBufferEnd(line.c_str(), line.size(), DConstants::INVALID_INDEX, *unquoted);
	REQUIRE(end.exact);
	REQUIRE(end.state == CSVState::STANDARD);
}
