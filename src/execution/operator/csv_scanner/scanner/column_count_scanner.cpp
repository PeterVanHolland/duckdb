#include "duckdb/execution/operator/csv_scanner/column_count_scanner.hpp"

namespace duckdb {

ColumnCountResult::ColumnCountResult(CSVStates &states, CSVStateMachine &state_machine, idx_t result_size,
                                     CSVErrorHandler &error_handler)
    : ScannerResult(states, state_machine, result_size), error_handler(error_handler) {
	column_counts.reserve(result_size);
	// the first entry is read even when there are no rows
	column_counts.resize(1);
}

void ColumnCountResult::AddValue(ColumnCountResult &result, idx_t buffer_pos) {
	result.current_column_count++;
	// a delimiter of several bytes hides the state in front of it
	const auto &delimiter = result.state_machine.state_machine_options.delimiter;
	const bool is_empty =
	    result.states.WasState(CSVState::DELIMITER) ||
	    (result.states.IsDelimiterBytes() && buffer_pos + 1 == result.value_start + delimiter.GetValue().size());
	if (!is_empty) {
		result.filled_columns = result.current_column_count;
	}
	result.value_start = buffer_pos + 1;
}

inline void ColumnCountResult::InternalAddRow() {
	if (result_position == column_counts.size()) {
		column_counts.emplace_back();
	}
	const idx_t column_count = current_column_count + 1;
	column_counts[result_position].number_of_columns = column_count;
	// a comment or the end of the file can stand directly behind the last delimiter
	const bool empty_last_value = (comment && comment_starts_value) || states.IsDelimiter() ||
	                              (states.WasState(CSVState::DELIMITER) && states.EmptyLastValue());
	column_counts[result_position].filled_columns = empty_last_value ? filled_columns : column_count;
	column_counts[result_position].empty_lines = empty_lines;
	rows_per_column_count[column_count]++;
	current_column_count = 0;
	filled_columns = 0;
	column_counts[result_position].is_comment_in_chunk = false;
	column_counts[result_position].is_mid_comment = false;
	column_counts[result_position].is_dropped = comment && !values_before_comment;
	column_counts[result_position].position =
	    last_position.GetGlobalPosition(state_machine.options.buffer_size_option.GetValue());
}

idx_t ColumnCountResult::GetMostFrequentColumnCount() const {
	if (rows_per_column_count.empty()) {
		return 1;
	}
	idx_t column_count = 0;
	idx_t current_max = 0;
	for (auto &rpc : rows_per_column_count) {
		if (rpc.second > current_max) {
			current_max = rpc.second;
			column_count = rpc.first;
		} else if (rpc.second == current_max) {
			// We pick the largest to untie
			if (rpc.first > column_count) {
				column_count = rpc.first;
			}
		}
	}
	return column_count;
}

bool ColumnCountResult::AddRow(ColumnCountResult &result, idx_t buffer_pos) {
	const LinePosition cur_position(result.cur_buffer_idx, buffer_pos + 1, result.current_buffer_size);
	if (cur_position - result.last_position > result.state_machine.options.maximum_line_size.GetValue() &&
	    buffer_pos != NumericLimits<idx_t>::Maximum()) {
		LinesPerBoundary lines_per_batch;
		FullLinePosition current_line_position;
		current_line_position.begin = result.last_position;
		current_line_position.end = cur_position;
		bool mock = false;
		string csv_row = current_line_position.ReconstructCurrentLine(mock, result.buffer_handles, true);
		auto error = CSVError::LineSizeError(
		    result.state_machine.options, lines_per_batch, csv_row,
		    result.last_position.GetGlobalPosition(result.state_machine.options.buffer_size_option.GetValue(), false),
		    result.state_machine.options.file_path);
		result.error_handler.Error(error);
		result.error = true;
	}
	result.InternalAddRow();
	result.value_start = cur_position.buffer_pos;
	result.last_position = cur_position;
	if (!result.states.EmptyLastValue()) {
		idx_t col_count_idx = result.result_position;
		for (idx_t i = 0; i < result.result_position + 1; i++) {
			if (!result.column_counts[col_count_idx].last_value_always_empty) {
				break;
			}
			result.column_counts[col_count_idx--].last_value_always_empty = false;
		}
	}
	result.result_position++;
	if (result.result_position >= result.result_size) {
		// We sniffed enough rows
		return true;
	}
	return false;
}

bool ColumnCountResult::IsBlankValue(const idx_t buffer_pos) const {
	const auto buffer_ptr = buffer_handles.at(cur_buffer_idx)->Ptr();
	return value_start <= buffer_pos &&
	       std::all_of(buffer_ptr + value_start, buffer_ptr + buffer_pos, StringUtil::CharacterIsSpace);
}

bool ColumnCountResult::AnyCommentStartsValue(const idx_t first_row) const {
	for (idx_t i = first_row; i < result_position; i++) {
		if (column_counts[i].comment_starts_value) {
			return true;
		}
	}
	return false;
}

void ColumnCountResult::SetComment(ColumnCountResult &result, idx_t buffer_pos) {
	if (!result.states.WasStandard() && !result.states.WasState(CSVState::DELIMITER) &&
	    !result.states.IsDelimiterBytes()) {
		result.cur_line_starts_as_comment = true;
	}
	if (!result.comment) {
		// the scanner sets a comment again at the end of a buffer
		const bool is_blank = result.IsBlankValue(buffer_pos);
		result.comment_starts_value = result.current_column_count > 0 && is_blank;
		result.quote_before_comment = result.states.IsUnquoted();
		// the reader drops a line when its last value holds only spaces
		result.values_before_comment = !is_blank || result.states.WasState(CSVState::DELIMITER);
	}
	result.comment = true;
}

bool ColumnCountResult::UnsetComment(ColumnCountResult &result, idx_t buffer_pos) {
	// If we are unsetting a comment, it means this row started with a comment char.
	// We add the row but tag it as a comment
	bool done = result.AddRow(result, buffer_pos);
	auto &row = result.column_counts[result.result_position - 1];
	if (result.cur_line_starts_as_comment) {
		row.is_comment = true;
		row.is_comment_in_chunk = true;
		const auto &options = result.state_machine.options;
		const auto &comment = options.dialect_options.state_machine_options.comment;
		const bool has_line_break = buffer_pos != NumericLimits<idx_t>::Maximum();
		if (!has_line_break && result.values_before_comment && !comment.IsSetByUser() && !options.columns_set) {
			// such a last line is both a comment and a row while the comment character and the columns are unknown
			row.is_mid_comment = true;
			row.last_value_always_empty = result.comment_starts_value;
		} else {
			result.comment_behind_quote = result.comment_behind_quote || result.quote_before_comment;
		}
	} else {
		row.is_mid_comment = true;
	}
	row.comment_starts_value = result.comment_starts_value;
	result.comment = false;
	result.cur_line_starts_as_comment = false;
	return done;
}

void ColumnCountResult::InvalidState(ColumnCountResult &result) {
	result.result_position = 0;
	result.error = true;
}

bool ColumnCountResult::EmptyLine(ColumnCountResult &result, idx_t buffer_pos) {
	result.empty_lines++;
	// the next line starts behind the empty line, the empty lines before a row are not part of its size
	result.last_position = {result.cur_buffer_idx, buffer_pos + 1, result.current_buffer_size};
	return false;
}

void ColumnCountResult::QuotedNewLine(ColumnCountResult &result) {
	// nop
}

ColumnCountScanner::ColumnCountScanner(shared_ptr<CSVBufferManager> buffer_manager,
                                       const shared_ptr<CSVStateMachine> &state_machine,
                                       shared_ptr<CSVErrorHandler> error_handler_p, idx_t result_size_p,
                                       CSVIterator iterator)
    : BaseScanner(std::move(buffer_manager), state_machine, std::move(error_handler_p), true, nullptr, iterator),
      result(states, *state_machine, result_size_p, *error_handler), column_count(1), result_size(result_size_p) {
	sniffing = true;
	idx_t actual_size = 0;
	if (cur_buffer_handle) {
		actual_size = cur_buffer_handle->actual_size;
		result.buffer_handles[cur_buffer_handle->buffer_idx] = cur_buffer_handle;
	}
	result.last_position = {iterator.pos.buffer_idx, iterator.pos.buffer_pos, actual_size};
	result.value_start = iterator.pos.buffer_pos;
	result.current_buffer_size = actual_size;
	result.cur_buffer_idx = iterator.pos.buffer_idx;
}

unique_ptr<StringValueScanner> ColumnCountScanner::UpgradeToStringValueScanner() {
	idx_t rows_to_skip = state_machine->dialect_options.skip_rows.GetValue();
	auto iterator = SkipCSVRows(buffer_manager, state_machine, rows_to_skip);
	if (iterator.done) {
		CSVIterator it {};
		return make_uniq<StringValueScanner>(0U, buffer_manager, state_machine, error_handler, nullptr, true, it,
		                                     result_size);
	}
	return make_uniq<StringValueScanner>(0U, buffer_manager, state_machine, error_handler, nullptr, true, iterator,
	                                     result_size);
}

//! If the reader returns a row with more columns when the values behind the last column are empty
static bool DropsEmptyValues(const CSVReaderOptions &options) {
	return options.IgnoreExtraColumns() ||
	       std::find(options.null_str.begin(), options.null_str.end(), "") != options.null_str.end();
}

//! If the reader refuses a row because it has too few columns
static bool LacksColumns(const ColumnCount &row, const idx_t num_cols, const CSVReaderOptions &options) {
	return row.number_of_columns < num_cols && !options.null_padding.GetValue();
}

//! Reads the lines of a candidate again and tells which ones the reader does not return with every value
class LostLineReader {
public:
	explicit LostLineReader(const ColumnCountScanner &candidate)
	    : options(candidate.state_machine->options), num_cols(candidate.state_machine->dialect_options.num_cols),
	      scanner(candidate.buffer_manager, candidate.state_machine, make_shared_ptr<CSVErrorHandler>(true),
	              STANDARD_VECTOR_SIZE, GetStart(candidate)),
	      result(scanner.GetResult()) {
	}

	//! Where the next line starts, invalid behind the last one
	idx_t NextLine() {
		while (next_row == result.result_position && !result.error && !scanner.FinishedFile()) {
			scanner.ParseChunk();
			next_row = 0;
		}
		return next_row < result.result_position ? result[next_row].position : DConstants::INVALID_INDEX;
	}

	//! If the line at this position gets lost, quotes can join it with the lines in front of it
	bool LosesLine(const idx_t position) {
		while (NextLine() <= position) {
			const auto &row = result[next_row++];
			const bool has_more_values =
			    row.number_of_columns > num_cols && (row.filled_columns > num_cols || !DropsEmptyValues(options));
			is_lost = row.is_dropped || has_more_values || LacksColumns(row, num_cols, options);
		}
		return is_lost || result.error;
	}

private:
	static CSVIterator GetStart(const ColumnCountScanner &candidate) {
		const auto &skip_rows = candidate.state_machine->options.dialect_options.skip_rows;
		return BaseScanner::SkipCSVRows(candidate.buffer_manager, candidate.state_machine,
		                                skip_rows.IsSetByUser() ? skip_rows.GetValue() : 0);
	}

	const CSVReaderOptions &options;
	const idx_t num_cols;
	ColumnCountScanner scanner;
	ColumnCountResult &result;
	idx_t next_row = 0;
	bool is_lost = true;
};

//! If the reader returns a line that it loses with the other candidate
static bool RecoversLine(const ColumnCountScanner &candidate, const ColumnCountScanner &other) {
	LostLineReader lines(candidate);
	LostLineReader other_lines(other);
	for (idx_t line = other_lines.NextLine(); line != DConstants::INVALID_INDEX; line = other_lines.NextLine()) {
		if (other_lines.LosesLine(line) && !lines.LosesLine(line)) {
			return true;
		}
	}
	return false;
}

bool ColumnCountScanner::KeepsRows(ColumnCountScanner &other) {
	auto &options = state_machine->options;
	auto &dialect = state_machine->state_machine_options;
	auto &other_dialect = other.state_machine->state_machine_options;
	if (dialect.delimiter != other_dialect.delimiter || (other.ever_quoted && dialect.quote != other_dialect.quote)) {
		return false;
	}
	if (result.comment_behind_quote) {
		// the scan reads a row that counts as a comment line here
		return false;
	}
	if (!options.DialectError(dialect).empty()) {
		return false;
	}
	const idx_t num_cols = state_machine->dialect_options.num_cols;
	const idx_t other_num_cols = other.state_machine->dialect_options.num_cols;
	bool other_reads_every_value = num_cols > other_num_cols && DropsEmptyValues(options);
	for (idx_t i = other.result.first_row; i < other.result.result_position; i++) {
		auto &other_row = other.result.column_counts[i];
		if (other_row.IsCommentLine()) {
			continue;
		}
		if (LacksColumns(other_row, other_num_cols, options) && !options.ignore_errors.GetValue()) {
			// the other candidate returns nothing, its scan fails at this row
			return true;
		}
		other_reads_every_value = other_reads_every_value && other_row.filled_columns <= other_num_cols;
	}
	idx_t line = 0;
	// the lines in front of the first row are read as well with padding or when the user gives the lines to skip
	const bool skip_set_by_user = options.dialect_options.skip_rows.IsSetByUser();
	const bool reads_every_line = skip_set_by_user || options.null_padding.GetValue();
	for (idx_t other_line = reads_every_line ? 0 : other.result.first_row; other_line < other.result.result_position;
	     other_line++) {
		auto &other_row = other.result.column_counts[other_line];
		if (!other_row.IsCommentLine() && LacksColumns(other_row, other_num_cols, options)) {
			continue;
		}
		while (line < result.result_position && result.column_counts[line].position < other_row.position) {
			line++;
		}
		// quotes can join a line with the one in front of it
		if (line == result.result_position || result.column_counts[line].position != other_row.position) {
			return false;
		}
		auto &row = result.column_counts[line];
		// a row with too many columns is read when the values behind the last column are NULL
		const bool has_columns = (row.number_of_columns <= num_cols && !LacksColumns(row, num_cols, options)) ||
		                         row.number_of_columns + other_num_cols == other_row.number_of_columns + num_cols;
		// a comment behind a row hides text that the other candidate reads
		const bool has_text = !row.is_mid_comment || other_row.is_mid_comment;
		if (other_row.IsCommentLine() || (!row.IsCommentLine() && has_columns && has_text)) {
			continue;
		}
		// more columns or a line that only this candidate returns outweigh a last line without a line break
		if (row.is_comment_in_chunk && row.is_mid_comment &&
		    (num_cols > other_num_cols || (num_cols == other_num_cols && RecoversLine(*this, other)))) {
			continue;
		}
		// a comment can be the row that gave the other candidate its number of columns
		const bool is_comment =
		    num_cols != other_num_cols && row.is_comment_in_chunk && (row.IsCommentLine() || row.HasColumns(num_cols));
		// with too few columns the other candidate reads only a part of the row
		const bool is_part = num_cols > other_num_cols && other_row.number_of_columns > other_num_cols;
		if (other_reads_every_value || (!is_comment && !is_part)) {
			return false;
		}
	}
	if (line + 1 == result.result_position && !(result.last_position == other.result.last_position)) {
		// quotes join the last line with the next one
		return false;
	}
	// quotes can also join two lines that the user skips
	return !skip_set_by_user || !ever_quoted || GetSkipEnd() == other.GetSkipEnd();
}

idx_t ColumnCountScanner::GetSkipEnd() {
	if (!skip_end.IsValid()) {
		auto &options = state_machine->options;
		const auto end = SkipCSVRows(buffer_manager, state_machine, options.dialect_options.skip_rows.GetValue()).pos;
		skip_end = end.buffer_idx * options.buffer_size_option.GetValue() + end.buffer_pos;
	}
	return skip_end.GetIndex();
}

ColumnCountResult &ColumnCountScanner::ParseChunk() {
	result.result_position = 0;
	column_count = 1;
	if (cur_buffer_handle) {
		result.current_buffer_size = cur_buffer_handle->actual_size;
	}
	result.first_row = 0;
	ParseChunkInternal(result);
	return result;
}

ColumnCountResult &ColumnCountScanner::GetResult() {
	return result;
}

void ColumnCountScanner::Initialize() {
	states.Initialize();
}

void ColumnCountScanner::FinalizeChunkProcess() {
	if (result.result_position == result.result_size || result.error) {
		// We are done
		return;
	}
	// We run until we have a full chunk, or we are done scanning
	while (!FinishedFile() && result.result_position < result.result_size && !result.error) {
		if (iterator.pos.buffer_pos == cur_buffer_handle->actual_size) {
			// Move to next buffer
			cur_buffer_handle = buffer_manager->GetBuffer(++iterator.pos.buffer_idx);

			if (!cur_buffer_handle) {
				buffer_handle_ptr = nullptr;
				const auto &user_options = state_machine->options.dialect_options.state_machine_options;
				// a quote the user set and reads as a value when it never closes is no sign of a wrong dialect
				const bool open_quote_is_value = user_options.UnterminatedAsValue() && user_options.quote.IsSetByUser();
				if (states.IsQuotedCurrent() && !states.IsUnquoted() &&
				    !state_machine->state_machine_options.LineRecords() && !open_quote_is_value) {
					// the file ended inside a quote that never closed, which only line records accept as a NULL field
					result.error = true;
					return;
				}
				if (states.EmptyLine() || states.NewRow() || states.IsCurrentNewRow() || states.IsNotSet()) {
					return;
				}
				// This means we reached the end of the file, we must add a last line if there is any to be added
				if (result.comment) {
					// If it's a comment we add the last line via unset comment
					result.UnsetComment(result, NumericLimits<idx_t>::Maximum());
				} else {
					// OW, we do a regular AddRow
					result.AddRow(result, NumericLimits<idx_t>::Maximum());
				}
				return;
			} else {
				// a value with text in this buffer starts in front of the next one
				const bool is_blank = result.IsBlankValue(result.current_buffer_size);
				result.value_start = is_blank ? 0 : result.value_start - result.current_buffer_size;
				result.buffer_handles[iterator.pos.buffer_idx] = cur_buffer_handle;
				result.cur_buffer_idx = iterator.pos.buffer_idx;
				result.current_buffer_size = cur_buffer_handle->actual_size;
				// Do a quick check that the line is still sane
				const LinePosition cur_position(result.cur_buffer_idx, 0, result.current_buffer_size);
				LinesPerBoundary lines_per_batch;
				if (cur_position - result.last_position > result.state_machine.options.maximum_line_size.GetValue()) {
					FullLinePosition current_line_position;
					current_line_position.begin = result.last_position;
					current_line_position.end = cur_position;
					bool mock = false;
					string csv_row = current_line_position.ReconstructCurrentLine(mock, result.buffer_handles, true);
					auto error =
					    CSVError::LineSizeError(result.state_machine.options, lines_per_batch, csv_row,
					                            result.last_position.GetGlobalPosition(
					                                result.state_machine.options.buffer_size_option.GetValue(), false),
					                            result.state_machine.options.file_path);
					error_handler->Error(error);
					result.error = true;
					return;
				}
			}
			if (result.buffer_handles.size() > 2) {
				// pop lowest value
				result.buffer_handles.erase(result.buffer_handles.begin());
			}
			iterator.pos.buffer_pos = 0;
			buffer_handle_ptr = cur_buffer_handle->Ptr();
		}
		Process(result);
	}
}
} // namespace duckdb
