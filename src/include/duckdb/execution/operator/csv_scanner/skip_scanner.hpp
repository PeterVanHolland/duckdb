//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/operator/csv_scanner/skip_scanner.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/execution/operator/csv_scanner/csv_buffer_manager.hpp"
#include "duckdb/execution/operator/csv_scanner/csv_state_machine.hpp"
#include "duckdb/execution/operator/csv_scanner/scanner_boundary.hpp"
#include "duckdb/execution/operator/csv_scanner/string_value_scanner.hpp"
#include "duckdb/execution/operator/csv_scanner/base_scanner.hpp"

namespace duckdb {

//! What a dialect finds in the lines that it skips
struct SkippedLines {
	//! Number of line breaks inside quotes
	idx_t quoted_new_lines = 0;
	//! Whether a value behind one with a line break is quoted as well
	bool quoted_again = false;
	//! Whether the lines to skip, counted without quotes, end with a row, and no quoted value follows
	bool lines_end_row = false;
	//! Whether the last quoted value is the first one of its row
	bool starts_row = false;
	//! Number of columns of the last row
	idx_t column_count = 0;
	//! Largest number of columns of a row
	idx_t max_column_count = 0;
	//! Number of empty lines
	idx_t empty_lines = 0;
	//! Number of rows up to the last one with a quote that is text
	idx_t text_rows = 0;
	//! Whether a line ends with another line break than the file
	bool mixed_line_breaks = false;
	//! Where the lines end
	CSVPosition end;
};

class SkipResult : public ScannerResult {
public:
	static constexpr bool BLOCK_SCAN = false;

	SkipResult(CSVStates &states, CSVStateMachine &state_machine, idx_t rows_to_skip, const CSVIterator &iterator,
	           const char *const &buffer_ptr);

	SkippedLines skipped_lines;
	//! Whether a comment line was passed, which does not count as a row
	bool any_comment = false;
	//! Number of columns of the current row
	idx_t column_count = 1;
	//! Position of the quote that opens the current value, and number of line breaks behind it
	CSVPosition quote;
	idx_t quoted_new_lines = 0;
	//! Position of the last quote that closed a value
	CSVPosition closing_quote;
	//! A quote in front of this position is text
	CSVPosition text_end;
	const CSVIterator &iterator;
	const char *const &buffer_ptr;

	idx_t row_count = 0;
	idx_t rows_to_skip;

	//! Adds a Value to the result
	static inline void AddValue(SkipResult &result, const idx_t buffer_pos);
	//! Adds a Row to the result
	static inline bool AddRow(SkipResult &result, const idx_t buffer_pos);
	//! Behavior when hitting an invalid state
	static inline void InvalidState(SkipResult &result);
	//! Handles EmptyLine states
	static inline bool EmptyLine(SkipResult &result, const idx_t buffer_pos);
	//! Handles QuotedNewline State
	static inline void QuotedNewLine(SkipResult &result);
	//! Handles the quotes of a value
	static inline void SetQuoted(SkipResult &result, idx_t quoted_position);
	static inline void SetUnquoted(SkipResult &result);
	static inline void SetEscaped(SkipResult &result);
	//! Code to set comment
	static inline void SetComment(SkipResult &result, idx_t buffer_pos);
	//! Code to unset comment
	static inline bool UnsetComment(SkipResult &result, idx_t buffer_pos);
	//! Internal code to add a row
	inline void InternalAddRow();
	//! Ends the current value
	inline void EndValue();
	//! Ends the current row, also one that is a comment
	inline void EndRow();
	//! Whether the last character was read inside quotes
	bool InsideQuotes() const;
};

//! Scanner used to skip lines in a CSV File
class SkipScanner : public BaseScanner {
public:
	SkipScanner(shared_ptr<CSVBufferManager> buffer_manager, const shared_ptr<CSVStateMachine> &state_machine,
	            shared_ptr<CSVErrorHandler> error_handler, idx_t rows_to_skip, const CSVIterator &start = {});

	SkipResult &ParseChunk() override;

	SkipResult &GetResult() override;

private:
	void Initialize() override;

	void FinalizeChunkProcess() override;

	//! Moves to a position of a buffer, if that buffer exists
	void MoveTo(idx_t buffer_idx, idx_t buffer_pos);
	//! Ends the line at a line break that ends no row for the dialect
	bool EndInvalidLine();
	//! Number of bytes from the quote of the current value to the current position
	idx_t QuotedBytes() const;
	//! Whether the quote of the current value is text, because the dialect reads no value behind it
	bool QuoteIsText() const;
	//! Goes back to the quote of the current value and reads it as text
	void ReadQuoteAsText();
	//! The position in the current buffer up to which the lines are read in one go
	idx_t EndOfStep();

	SkipResult result;
	//! The end of the current step, which stays when a quote is read as text
	idx_t end_of_step = 0;
	//! Where the scan turned back to a quote for the last time
	CSVPosition last_stop;
};

} // namespace duckdb
