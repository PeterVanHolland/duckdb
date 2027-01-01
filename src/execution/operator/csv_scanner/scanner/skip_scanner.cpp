#include "duckdb/execution/operator/csv_scanner/skip_scanner.hpp"
#include "duckdb/execution/operator/csv_scanner/column_count_scanner.hpp"

namespace duckdb {

SkipResult::SkipResult(CSVStates &states, CSVStateMachine &state_machine, idx_t rows_to_skip_p, bool skip_header_p)
    : ScannerResult(states, state_machine, STANDARD_VECTOR_SIZE), skip_header(skip_header_p),
      rows_to_skip(rows_to_skip_p) {
}

bool SkipResult::AtHeader() const {
	return skip_header && row_count + 1 == rows_to_skip;
}

void SkipResult::AddValue(SkipResult &result, const idx_t buffer_pos) {
	// nop
}

inline void SkipResult::InternalAddRow() {
	row_count++;
}

void SkipResult::QuotedNewLine(SkipResult &result) {
	// nop
}

void SkipResult::SetComment(SkipResult &result, idx_t buffer_pos) {
	// The rule of the sniffer, which counts the lines to skip: a comment behind a delimiter does not start the line
	if (!result.states.WasStandard() && !result.states.WasState(CSVState::DELIMITER) &&
	    !result.states.IsDelimiterBytes()) {
		result.cur_line_starts_as_comment = true;
	}
	result.comment = true;
}

bool SkipResult::UnsetComment(SkipResult &result, idx_t buffer_pos) {
	// If we are unsetting a comment, it means this row started with a comment char.
	bool done = false;
	if (!result.cur_line_starts_as_comment) {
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
	if (result.AtHeader() && result.state_machine.dialect_options.num_cols != 1) {
		// Only a file with one column has rows that are an empty line
		return false;
	}
	return AddRow(result, buffer_pos);
}

SkipScanner::SkipScanner(shared_ptr<CSVBufferManager> buffer_manager, const shared_ptr<CSVStateMachine> &state_machine,
                         shared_ptr<CSVErrorHandler> error_handler, idx_t rows_to_skip, bool skip_header)
    : BaseScanner(std::move(buffer_manager), state_machine, std::move(error_handler)),
      result(states, *state_machine, rows_to_skip, skip_header) {
}

SkipResult &SkipScanner::ParseChunk() {
	ParseChunkInternal(result);
	return result;
}

SkipResult &SkipScanner::GetResult() {
	return result;
}

void SkipScanner::Initialize() {
	states.Initialize();
	if (result.AtHeader()) {
		// No row comes before the header, so it starts behind the byte order mark
		StringUtil::SkipBOM(buffer_handle_ptr, cur_buffer_handle->actual_size, iterator.pos.buffer_pos);
	}
}

void SkipScanner::FinalizeChunkProcess() {
	// We continue skipping until we skipped enough rows, or we have nothing else to read.
	while (!FinishedFile() && result.row_count < result.rows_to_skip) {
		cur_buffer_handle = buffer_manager->GetBuffer(++iterator.pos.buffer_idx);
		if (cur_buffer_handle) {
			iterator.pos.buffer_pos = 0;
			buffer_handle_ptr = cur_buffer_handle->Ptr();
			Process(result);
		}
	}
	// Skip the LF of a CRLF pair, which the next buffer holds when the CR ended this one
	if (states.IsCarriageReturn() && cur_buffer_handle && iterator.pos.buffer_pos >= cur_buffer_handle->actual_size &&
	    !cur_buffer_handle->is_last_buffer) {
		cur_buffer_handle = buffer_manager->GetBuffer(++iterator.pos.buffer_idx);
		if (cur_buffer_handle) {
			iterator.pos.buffer_pos = 0;
			buffer_handle_ptr = cur_buffer_handle->Ptr();
		}
	}
	if (states.IsCarriageReturn() && cur_buffer_handle && iterator.pos.buffer_pos < cur_buffer_handle->actual_size &&
	    buffer_handle_ptr[iterator.pos.buffer_pos] == '\n') {
		iterator.pos.buffer_pos++;
	}
	iterator.done = FinishedFile();
}
} // namespace duckdb
