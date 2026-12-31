#include "catch.hpp"
#include "duckdb/execution/operator/csv_scanner/csv_error.hpp"
#include "duckdb/execution/operator/csv_scanner/csv_validator.hpp"
#include "duckdb/execution/operator/csv_scanner/string_value_scanner.hpp"
#include "duckdb/function/table/read_csv.hpp"
#include "test_exception_matcher.hpp"
#include "test_helpers.hpp"

using namespace duckdb; // NOLINT

TEST_CASE("The CSV error handler raises the earliest stored error with its own exception class", "[csv]") {
	CSVErrorHandler handler;
	// three scan ranges of ten lines each
	const LinesPerBoundary second_range(1, 5);
	const LinesPerBoundary third_range(2, 0);

	SECTION("a cast error behind which another range stored its error first") {
		handler.Error(CSVError("a row with too many columns", TOO_MANY_COLUMNS, third_range));
		handler.Error(CSVError("a value that does not convert", CAST_ERROR, second_range));
		// the lines of the ranges before the errors are not known yet
		REQUIRE_NOTHROW(handler.ErrorIfNeeded());
		handler.Insert(0, 10);
		handler.Insert(1, 10);
		REQUIRE_THROWS_MATCHES(
		    handler.ErrorIfNeeded(), std::exception,
		    ExceptionMatches(ExceptionType::CONVERSION, Catch::Contains("CSV Error on Line: 16") &&
		                                                    Catch::Contains("a value that does not convert")));
	}
	SECTION("a row with too many columns behind which another range stored its error first") {
		handler.Error(CSVError("a value that does not convert", CAST_ERROR, third_range));
		handler.Error(CSVError("a row with too many columns", TOO_MANY_COLUMNS, second_range));
		handler.Insert(0, 10);
		handler.Insert(1, 10);
		REQUIRE_THROWS_MATCHES(
		    handler.ErrorIfAny(), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("CSV Error on Line: 16") &&
		                                                       Catch::Contains("a row with too many columns")));
	}
	SECTION("an error that can be raised at once while an earlier one is stored") {
		handler.Error(CSVError("a value that does not convert", CAST_ERROR, second_range));
		handler.Insert(0, 10);
		handler.Insert(1, 10);
		REQUIRE_THROWS_MATCHES(
		    handler.Error(CSVError("a row with too many columns", TOO_MANY_COLUMNS, third_range)), std::exception,
		    ExceptionMatches(ExceptionType::CONVERSION, Catch::Contains("CSV Error on Line: 16") &&
		                                                    Catch::Contains("a value that does not convert")));
	}
}

TEST_CASE("The CSV error handler raises a stored error only in front of the first range that is not verified",
          "[csv]") {
	CSVErrorHandler handler;
	CSVValidator validator;
	// the scans of the second file of a read, the third one starts before the second one ended
	validator.Insert(4, ValidatorLine(0, 0, 100, false));
	validator.Insert(5, ValidatorLine(1, 100, 300, false));
	validator.Insert(6, ValidatorLine(2, 200, 300, false));
	const auto unverified = validator.FirstUnverifiedBoundary();
	REQUIRE(unverified.IsValid());
	REQUIRE(unverified.GetIndex() == 2);
	const LinesPerBoundary third_range(2, 0);

	SECTION("an error of the range that does not line up is left to the validator") {
		handler.Error(CSVError("a row with too many columns", TOO_MANY_COLUMNS, third_range));
		handler.Insert(0, 10);
		handler.Insert(1, 10);
		REQUIRE_NOTHROW(handler.ErrorIfAny(unverified));
		REQUIRE_THROWS_MATCHES(validator.Verify(), std::exception,
		                       ExceptionMatches(ExceptionType::NOT_IMPLEMENTED,
		                                        Catch::Contains("does not support a full read on this file")));
	}
	SECTION("an error in front of it is raised, also when the one behind it computes an earlier line") {
		// the row of the second range lies behind the lines that its scan counted
		const LinesPerBoundary second_range(1, 11);
		handler.Error(CSVError("a row with too many columns", TOO_MANY_COLUMNS, third_range));
		handler.Error(CSVError("a value that does not convert", CAST_ERROR, second_range));
		handler.Insert(0, 10);
		handler.Insert(1, 10);
		REQUIRE_THROWS_MATCHES(
		    handler.ErrorIfAny(unverified), std::exception,
		    ExceptionMatches(ExceptionType::CONVERSION, Catch::Contains("CSV Error on Line: 22") &&
		                                                    Catch::Contains("a value that does not convert")));
	}
}

TEST_CASE("The CSV validator does not verify a range that stopped inside a quoted value", "[csv]") {
	CSVErrorHandler handler;
	CSVValidator validator;
	// the second and the fourth range stopped inside a value, the third one read nothing
	validator.Insert(4, ValidatorLine(0, 0, 100, false));
	validator.Insert(5, ValidatorLine(1, 100, 250, true));
	validator.Insert(6, ValidatorLine(2, 250, 250, false));
	validator.Insert(7, ValidatorLine(3, 251, 350, true));
	validator.Insert(8, ValidatorLine(4, 400, 450, false));
	const auto unverified = validator.FirstUnverifiedBoundary();
	REQUIRE(unverified.IsValid());
	REQUIRE(unverified.GetIndex() == 1);
	handler.Error(CSVError("a value that does not convert", CAST_ERROR, LinesPerBoundary(1, 5)));
	handler.Insert(0, 10);
	REQUIRE_NOTHROW(handler.ErrorIfAny(unverified));
	REQUIRE_THROWS_MATCHES(
	    validator.Verify(), std::exception,
	    ExceptionMatches(ExceptionType::NOT_IMPLEMENTED, Catch::Contains("does not support a full read on this file")));
}

TEST_CASE("A CSV scanner tells the validator that it stopped inside a quoted value", "[csv]") {
	DuckDB db(nullptr);
	Connection con(db);
	// line 76 starts in the second scan range of 400 bytes and its quoted value ends in the second buffer
	const auto path = TestCreatePath("csv_scan_stopped_in_quotes.csv");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT (repeat('12,345678' || chr(10), 75) || '12,\"' || repeat('x', 344) || "
	                          "'\"' || chr(10) || repeat('12,345678' || chr(10), 200))::BLOB) TO '" +
	                          path + "' (FORMAT BLOB)"));
	CSVReaderOptions options;
	options.auto_detect = false;
	options.file_path = path;
	options.dialect_options.state_machine_options.delimiter = {","};
	options.dialect_options.state_machine_options.quote = '"';
	options.dialect_options.state_machine_options.escape = '"';
	options.dialect_options.header = false;
	options.dialect_options.num_cols = 2;
	options.buffer_size_option = 1000;
	options.maximum_line_size = 400;
	MultiFileOptions file_options;
	auto file_scan = make_shared_ptr<CSVFileScan>(*con.context, options.file_path, options, file_options);
	file_scan->InitializeProjection();
	DataChunk chunk;
	chunk.Initialize(Allocator::DefaultAllocator(), {LogicalType::VARCHAR, LogicalType::VARCHAR});

	CSVIterator boundary;
	boundary.SetCurrentBoundaryToPosition(false, options);
	for (idx_t range_idx = 0; range_idx < 2; range_idx++) {
		StringValueScanner scanner(range_idx, file_scan->buffer_manager, file_scan->state_machine,
		                           make_shared_ptr<CSVErrorHandler>(), file_scan, false, boundary, STANDARD_VECTOR_SIZE,
		                           false);
		while (!scanner.FinishedIterator()) {
			chunk.Reset();
			scanner.Flush(chunk);
		}
		// the first range ends at a line break, the second one at the end of the first buffer
		REQUIRE(scanner.GetValidationLine().stopped_in_quotes == (range_idx == 1));
		REQUIRE(boundary.Next(*file_scan->buffer_manager, options));
	}
}
