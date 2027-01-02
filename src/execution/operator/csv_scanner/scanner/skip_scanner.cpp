#include "duckdb/execution/operator/csv_scanner/skip_scanner.hpp"
#include "duckdb/execution/operator/csv_scanner/column_count_scanner.hpp"

namespace duckdb {

SkipResult::SkipResult(CSVStates &states, CSVStateMachine &state_machine, idx_t rows_to_skip_p,
                       const CSVIterator &iterator_p, const char *const &buffer_ptr_p)
    : ScannerResult(states, state_machine, STANDARD_VECTOR_SIZE), iterator(iterator_p), buffer_ptr(buffer_ptr_p),
      rows_to_skip(rows_to_skip_p) {
}

inline void SkipResult::EndValue() {
	if (!quoted) {
		return;
	}
	skipped_lines.quoted_again = skipped_lines.quoted_new_lines > 0;
	skipped_lines.starts_row = column_count == 1;
	skipped_lines.lines_end_row = false;
	skipped_lines.quoted_new_lines += quoted_new_lines;
	quoted_new_lines = 0;
	quoted = false;
}

void SkipResult::AddValue(SkipResult &result, const idx_t buffer_pos) {
	result.EndValue();
	result.column_count++;
}

inline void SkipResult::EndRow() {
	EndValue();
	skipped_lines.column_count = column_count;
	skipped_lines.max_column_count = MaxValue(skipped_lines.max_column_count, column_count);
	column_count = 1;
}

inline void SkipResult::InternalAddRow() {
	EndRow();
	row_count++;
	if (row_count + skipped_lines.quoted_new_lines == rows_to_skip) {
		skipped_lines.lines_end_row = true;
	}
}

void SkipResult::QuotedNewLine(SkipResult &result) {
	result.quoted_new_lines++;
}

void SkipResult::SetQuoted(SkipResult &result, const idx_t quoted_position) {
	if (!result.quoted) {
		result.quote.buffer_idx = result.iterator.pos.buffer_idx;
		result.quote.buffer_pos = quoted_position;
		if (result.quote < result.text_end) {
			result.states.Initialize(CSVState::STANDARD);
			return;
		}
	} else if (!result.states.WasState(CSVState::QUOTED_NEW_LINE) &&
	           StringUtil::CharacterIsNewline(result.buffer_ptr[quoted_position])) {
		// A line break behind an escape counts as well, because a dialect without this escape counts it
		QuotedNewLine(result);
		// The escape can be a line break itself
		if (result.states.IsQuotedCurrent()) {
			result.states.Initialize(CSVState::QUOTED_NEW_LINE);
		}
	}
	ScannerResult::SetQuoted(result, quoted_position);
}

void SkipResult::SetUnquoted(SkipResult &result) {
	// Spaces behind the closing quote have the same state
	if (!result.states.WasState(CSVState::UNQUOTED)) {
		result.closing_quote.buffer_idx = result.iterator.pos.buffer_idx;
		result.closing_quote.buffer_pos = result.iterator.pos.buffer_pos;
	}
}

bool SkipResult::InsideQuotes() const {
	return states.EndsInsideQuotes(state_machine.state_machine_options.ToggleQuotes());
}

void SkipResult::SetEscaped(SkipResult &result) {
	// A quote behind text opens quotes as well when quotes toggle
	if (result.InsideQuotes()) {
		SetQuoted(result, result.iterator.pos.buffer_pos);
	}
}

void SkipResult::SetComment(SkipResult &result, idx_t buffer_pos) {
	// The rule of the sniffer, which counts the lines to skip: a comment behind a delimiter does not start the line
	if (!result.states.WasStandard() && !result.states.WasState(CSVState::DELIMITER) &&
	    !result.states.IsDelimiterBytes()) {
		result.cur_line_starts_as_comment = true;
	}
	result.EndValue();
	result.comment = true;
}

bool SkipResult::UnsetComment(SkipResult &result, idx_t buffer_pos) {
	// If we are unsetting a comment, it means this row started with a comment char.
	bool done = false;
	if (result.cur_line_starts_as_comment) {
		result.EndRow();
		result.any_comment = true;
	} else {
		done = result.AddRow(result, buffer_pos);
	}
	result.comment = false;
	result.cur_line_starts_as_comment = false;
	return done;
}

bool SkipResult::AddRow(SkipResult &result, const idx_t buffer_pos) {
	result.InternalAddRow();
	if (result.row_count >= result.rows_to_skip) {
		// We skipped enough rows
		return true;
	}
	return false;
}

void SkipResult::InvalidState(SkipResult &result) {
	// nop
}

bool SkipResult::EmptyLine(SkipResult &result, const idx_t buffer_pos) {
	result.skipped_lines.empty_lines++;
	return AddRow(result, buffer_pos);
}

SkipScanner::SkipScanner(shared_ptr<CSVBufferManager> buffer_manager, const shared_ptr<CSVStateMachine> &state_machine,
                         shared_ptr<CSVErrorHandler> error_handler, idx_t rows_to_skip, const CSVIterator &start)
    : BaseScanner(std::move(buffer_manager), state_machine, std::move(error_handler), false, nullptr, start),
      result(states, *state_machine, rows_to_skip, iterator, buffer_handle_ptr) {
}

SkipResult &SkipScanner::ParseChunk() {
	Initialize();
	FinalizeChunkProcess();
	return result;
}

SkipResult &SkipScanner::GetResult() {
	return result;
}

void SkipScanner::Initialize() {
	states.Initialize();
}

void SkipScanner::MoveTo(const idx_t buffer_idx, const idx_t buffer_pos) {
	if (iterator.pos.buffer_idx != buffer_idx) {
		end_of_step = 0;
	}
	iterator.pos.buffer_idx = buffer_idx;
	cur_buffer_handle = buffer_manager->GetBuffer(buffer_idx);
	if (cur_buffer_handle) {
		iterator.pos.buffer_pos = buffer_pos;
		buffer_handle_ptr = cur_buffer_handle->Ptr();
	}
}

bool SkipScanner::EndInvalidLine() {
	if (!states.IsInvalid()) {
		return false;
	}
	if (states.WasState(CSVState::CARRIAGE_RETURN)) {
		// A carriage return alone ended the line in front of this character
		iterator.pos.buffer_pos--;
		states.Initialize(CSVState::RECORD_SEPARATOR);
		return true;
	}
	const char last_char = buffer_handle_ptr[iterator.pos.buffer_pos - 1];
	if (!StringUtil::CharacterIsNewline(last_char)) {
		return false;
	}
	SkipResult::AddRow(result, iterator.pos.buffer_pos);
	lines_read++;
	states.Initialize(last_char == '\r' ? CSVState::CARRIAGE_RETURN : CSVState::RECORD_SEPARATOR);
	return true;
}

idx_t SkipScanner::QuotedBytes() const {
	const idx_t buffers = iterator.pos.buffer_idx - result.quote.buffer_idx;
	return buffers * buffer_manager->GetBufferSize() + iterator.pos.buffer_pos - result.quote.buffer_pos;
}

bool SkipScanner::QuoteIsText() const {
	if (states.IsInvalid()) {
		return true;
	}
	if (!cur_buffer_handle) {
		return result.InsideQuotes() && !state_machine->state_machine_options.UnterminatedAsValue();
	}
	if (result.quoted && iterator.pos.buffer_idx > result.quote.buffer_idx && !cur_buffer_handle->is_last_buffer &&
	    iterator.pos.buffer_pos >= cur_buffer_handle->actual_size) {
		// A scan can only go back by one buffer
		return true;
	}
	return states.IsState(CSVState::QUOTED_NEW_LINE) &&
	       QuotedBytes() >= state_machine->options.maximum_line_size.GetValue();
}

void SkipScanner::ReadQuoteAsText() {
	const auto stop = iterator.pos;
	if (states.IsInvalid() ? stop == last_stop : result.quote < last_stop) {
		// A second quote in the same text encloses no value, so only the one that closed both can still open a value
		result.text_end = states.IsInvalid() ? result.closing_quote : stop;
	}
	last_stop = stop;
	result.skipped_lines.text_rows = result.row_count + 1;
	MoveTo(result.quote.buffer_idx, result.quote.buffer_pos + 1);
	states.Initialize(CSVState::STANDARD);
	result.quoted = false;
	result.quoted_new_lines = 0;
}

idx_t SkipScanner::EndOfStep() {
	if (iterator.pos.buffer_pos < end_of_step) {
		return end_of_step;
	}
	// An open quote is followed for one maximum line size
	const auto maximum_line_size = state_machine->options.maximum_line_size.GetValue();
	const idx_t quoted_bytes = result.quoted ? QuotedBytes() : 0;
	end_of_step = iterator.pos.buffer_pos + (quoted_bytes < maximum_line_size ? maximum_line_size - quoted_bytes : 1);
	// A comment that goes on behind the step would count as a comment line, so the step ends behind a line break
	while (end_of_step < cur_buffer_handle->actual_size &&
	       !StringUtil::CharacterIsNewline(buffer_handle_ptr[end_of_step - 1])) {
		end_of_step++;
	}
	return end_of_step;
}

void SkipScanner::FinalizeChunkProcess() {
	// We continue skipping until we skipped enough rows, or we have nothing else to read.
	while (result.row_count < result.rows_to_skip) {
		if (EndInvalidLine()) {
			result.skipped_lines.mixed_line_breaks = true;
			continue;
		}
		if (QuoteIsText()) {
			ReadQuoteAsText();
		} else if (!cur_buffer_handle) {
			break;
		} else if (iterator.pos.buffer_pos >= cur_buffer_handle->actual_size) {
			MoveTo(iterator.pos.buffer_idx + 1, 0);
			continue;
		}
		Process(result, EndOfStep());
	}
	// Skip the LF of a CRLF pair, which the next buffer holds when the CR ended this one
	if (states.IsCarriageReturn() && cur_buffer_handle && iterator.pos.buffer_pos >= cur_buffer_handle->actual_size &&
	    !cur_buffer_handle->is_last_buffer) {
		MoveTo(iterator.pos.buffer_idx + 1, 0);
	}
	if (states.IsCarriageReturn() && cur_buffer_handle && iterator.pos.buffer_pos < cur_buffer_handle->actual_size &&
	    buffer_handle_ptr[iterator.pos.buffer_pos] == '\n') {
		iterator.pos.buffer_pos++;
	}
	iterator.done = FinishedFile();
	result.skipped_lines.end = iterator.pos;
}
} // namespace duckdb
