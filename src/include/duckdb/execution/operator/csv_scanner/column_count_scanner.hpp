//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/operator/csv_scanner/column_count_scanner.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/execution/operator/csv_scanner/csv_buffer_manager.hpp"
#include "duckdb/execution/operator/csv_scanner/csv_state_machine.hpp"
#include "duckdb/execution/operator/csv_scanner/scanner_boundary.hpp"
#include "duckdb/execution/operator/csv_scanner/string_value_scanner.hpp"
#include "duckdb/execution/operator/csv_scanner/base_scanner.hpp"
#include "duckdb/common/shared_ptr.hpp"

namespace duckdb {

//! Result of a sniffed tuples using the column count scanner
struct ColumnCount {
	//! Number of columns found in a row
	idx_t number_of_columns = 0;
	//! Where this row starts in the file
	idx_t position = 0;
	//! If all values from this row onwards are null
	bool last_value_always_empty = true;
	//! If this row is potentially a comment
	bool is_comment = false;
	//! The same for the current chunk only, is_comment stays set for the rows of later chunks
	bool is_comment_in_chunk = false;
	//! If this row is potentially a mid-line comment
	bool is_mid_comment = false;
	//! If the comment of this row starts where a value starts
	bool comment_starts_value = false;
	//! If the reader returns no values in front of the comment of this row
	bool is_dropped = false;
	//! Number of columns up to the last one with a value
	idx_t filled_columns = 0;
	//! Number of empty lines before this value
	idx_t empty_lines = 0;

	//! If this line of the current chunk counts only as a comment
	bool IsCommentLine() const {
		return is_comment_in_chunk && !is_mid_comment;
	}
	//! If this row has as many columns, or one more without a value
	bool HasColumns(const idx_t num_cols) const {
		return number_of_columns == num_cols || number_of_columns == num_cols + last_value_always_empty;
	}
};

class ColumnCountResult : public ScannerResult {
public:
	static constexpr bool BLOCK_SCAN = false;

	ColumnCountResult(CSVStates &states, CSVStateMachine &state_machine, idx_t result_size,
	                  CSVErrorHandler &error_handler);
	inline ColumnCount &operator[](size_t index) {
		return column_counts[index];
	}

	vector<ColumnCount> column_counts;
	idx_t current_column_count = 0;
	//! Number of columns in front of the current one, up to the last one with a value
	idx_t filled_columns = 0;
	//! Where the current value starts in the current buffer, wraps around if it has text in an earlier one
	idx_t value_start = 0;
	bool error = false;
	idx_t result_position = 0;
	//! The first line that can be a row, lines in front of it have too few columns
	idx_t first_row = 0;
	//! If a row counts as a comment line because of a comment behind a closing quote
	bool comment_behind_quote = false;
	//! If the comment of the current line stands behind a closing quote
	bool quote_before_comment = false;
	//! If the reader returns the values in front of the comment of the current line
	bool values_before_comment = false;

	idx_t cur_buffer_idx = 0;
	idx_t current_buffer_size = 0;
	//! How many rows fit a given column count
	map<idx_t, idx_t> rows_per_column_count;
	CSVErrorHandler &error_handler;
	map<idx_t, shared_ptr<CSVBufferHandle>> buffer_handles;
	idx_t empty_lines = 0;
	//! If the comment of the current line starts where a value starts
	bool comment_starts_value = false;
	//! Adds a Value to the result
	static inline void AddValue(ColumnCountResult &result, idx_t buffer_pos);
	//! Adds a Row to the result
	static inline bool AddRow(ColumnCountResult &result, idx_t buffer_pos);
	//! Behavior when hitting an invalid state
	static inline void InvalidState(ColumnCountResult &result);
	//! Handles QuotedNewline State
	static inline void QuotedNewLine(ColumnCountResult &result);
	//! Handles EmptyLine states
	static inline bool EmptyLine(ColumnCountResult &result, idx_t buffer_pos);
	//! Handles unset comment
	static inline bool UnsetComment(ColumnCountResult &result, idx_t buffer_pos);

	static inline void SetComment(ColumnCountResult &result, idx_t buffer_pos);
	//! Returns true if the current value has only spaces up to this position
	bool IsBlankValue(idx_t buffer_pos) const;
	//! Returns true if a comment starts where a value starts, in the rows from this one on
	bool AnyCommentStartsValue(idx_t first_row) const;

	//! Returns the column count
	idx_t GetMostFrequentColumnCount() const;

	inline void InternalAddRow();
};

//! Scanner that goes over the CSV and figures out how many columns each row has. Used for dialect sniffing
class ColumnCountScanner : public BaseScanner {
public:
	ColumnCountScanner(shared_ptr<CSVBufferManager> buffer_manager, const shared_ptr<CSVStateMachine> &state_machine,
	                   shared_ptr<CSVErrorHandler> error_handler, idx_t result_size = STANDARD_VECTOR_SIZE,
	                   CSVIterator iterator = {});

	ColumnCountResult &ParseChunk() override;

	ColumnCountResult &GetResult() override;

	unique_ptr<StringValueScanner> UpgradeToStringValueScanner();

	//! If the current chunk keeps every row of another candidate
	bool KeepsRows(ColumnCountScanner &other);

	//! If this candidate only stays as long as it keeps the rows of the first candidate
	bool needs_every_row = false;

private:
	void Initialize() override;

	void FinalizeChunkProcess() override;

	//! Where the lines that the user skips end with this dialect
	idx_t GetSkipEnd();

	ColumnCountResult result;
	optional_idx skip_end;

	idx_t column_count;
	idx_t result_size;
};

} // namespace duckdb
