#include "duckdb/execution/operator/csv_scanner/column_count_scanner.hpp"

namespace duckdb {

ColumnCountResult::ColumnCountResult(CSVStates &states, CSVStateMachine &state_machine, idx_t result_size,
                                     CSVErrorHandler &error_handler)
    : ScannerResult(states, state_machine, result_size), error_handler(error_handler) {
	column_counts.resize(result_size);
}

void ColumnCountResult::AddValue(ColumnCountResult &result, idx_t buffer_pos) {
	result.current_column_count++;
	result.quoted = false;
	result.value_start = buffer_pos + 1;
}

inline void ColumnCountResult::InternalAddRow() {
	const idx_t column_count = current_column_count + 1;
	column_counts[result_position].number_of_columns = column_count;
	column_counts[result_position].empty_lines = empty_lines;
	rows_per_column_count[column_count]++;
	current_column_count = 0;
	quoted = false;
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

bool ColumnCountResult::QuotesJoinLines(const idx_t num_cols) const {
	const auto entry = rows_per_column_count.find(num_cols);
	if (multi_line_values == 0 || entry == rows_per_column_count.end()) {
		return false;
	}
	const auto &options = state_machine.state_machine_options;
	if (options.UnquotedEscapes() && !options.EscapeQuotesOnly()) {
		// An escape can join lines without quotes too
		return false;
	}
	if (multi_line_values > 2 && quoted_new_lines <= 2 * multi_line_values) {
		// With several apostrophes in text it is rare that each one is closed on one of the next lines
		return false;
	}
	idx_t lines = entry->second;
	if (num_cols > 1) {
		lines += quoted_new_lines;
	} else if (multi_line_values != quoted_values) {
		// Every line is a row of a file with one column, so all of its quoted values must join lines
		return false;
	}
	// Quotes on every line are no apostrophes, only the header can be without them
	return quoted_values == 1 || quoted_values + 1 < lines;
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
		result.comment_starts_value = result.current_column_count > 0 && result.IsBlankValue(buffer_pos);
	}
	result.comment = true;
}

bool ColumnCountResult::UnsetComment(ColumnCountResult &result, idx_t buffer_pos) {
	// If we are unsetting a comment, it means this row started with a comment char.
	// We add the row but tag it as a comment
	bool done = result.AddRow(result, buffer_pos);
	if (result.cur_line_starts_as_comment) {
		result.column_counts[result.result_position - 1].is_comment = true;
	} else {
		result.column_counts[result.result_position - 1].is_mid_comment = true;
	}
	result.column_counts[result.result_position - 1].comment_starts_value = result.comment_starts_value;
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

void ColumnCountResult::SetQuoted(ColumnCountResult &result, idx_t quoted_position) {
	if (!result.quoted) {
		result.quoted = true;
		result.quoted_values++;
	}
	if (result.states.WasState(CSVState::ESCAPE) &&
	    result.buffer_handles.at(result.cur_buffer_idx)->Ptr()[quoted_position] == '\n') {
		// A line break behind an escape character does not get to QuotedNewLine
		QuotedNewLine(result);
	}
}

void ColumnCountResult::QuotedNewLine(ColumnCountResult &result) {
	result.quoted_new_lines++;
	if (result.last_multi_line_value != result.quoted_values) {
		result.last_multi_line_value = result.quoted_values;
		result.multi_line_values++;
	}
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

bool ColumnCountScanner::OpenQuoteHidesRows(const idx_t num_cols) const {
	// Counting the columns misses an open quote if the last character is an escape
	return states.IsState(CSVState::ESCAPE) && !state_machine->state_machine_options.LineRecords() && num_cols == 1 &&
	       result.quoted_values == 1 && result.quoted_new_lines >= result.result_position;
}

ColumnCountResult &ColumnCountScanner::ParseChunk() {
	result.result_position = 0;
	column_count = 1;
	if (cur_buffer_handle) {
		result.current_buffer_size = cur_buffer_handle->actual_size;
	}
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
				result.value_start = result.IsBlankValue(result.current_buffer_size) ? 0 : DConstants::INVALID_INDEX;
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
