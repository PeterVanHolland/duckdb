#include "duckdb/execution/operator/csv_scanner/csv_validator.hpp"
#include <sstream>

namespace duckdb {

void ThreadLines::Insert(idx_t thread_idx, ValidatorLine line_info) {
	D_ASSERT(thread_lines.find(thread_idx) == thread_lines.end());
	thread_lines.insert({thread_idx, line_info});
}

string ThreadLines::Print() const {
	string result;
	for (auto &line : thread_lines) {
		result += "{start_pos: " + std::to_string(line.second.start_pos) +
		          ", end_pos: " + std::to_string(line.second.end_pos) + "}";
	}
	return result;
}

optional_idx ThreadLines::FirstUnverifiedBoundary() const {
	bool initialized = false;
	idx_t last_end_pos = 0;
	optional_idx stopped_in_quotes;
	for (auto &line_info : thread_lines) {
		if (!initialized) {
			// First run, we just set the initialized to true
			initialized = true;
		} else {
			if (line_info.second.start_pos == line_info.second.end_pos) {
				last_end_pos = line_info.second.end_pos;
				continue;
			}
			if (last_end_pos + error_margin < line_info.second.start_pos ||
			    line_info.second.start_pos + error_margin < last_end_pos) {
				// A scan that stopped inside a quoted value may have cut a valid row short
				return stopped_in_quotes.IsValid() ? stopped_in_quotes : line_info.second.boundary_idx;
			}
		}
		last_end_pos = line_info.second.end_pos;
		if (line_info.second.stopped_in_quotes && !stopped_in_quotes.IsValid()) {
			stopped_in_quotes = line_info.second.boundary_idx;
		}
	}
	return optional_idx();
}

void ThreadLines::Verify() const {
	if (FirstUnverifiedBoundary().IsValid()) {
		std::ostringstream error;
		error << "The Parallel CSV Reader currently does not support a full read on this file." << '\n';
		error << "To correctly parse this file, please run with the single threaded error (i.e., parallel = "
		         "false)"
		      << '\n';
		throw NotImplementedException(error.str());
	}
}

void CSVValidator::Insert(idx_t thread_idx, ValidatorLine line_info) {
	thread_lines.Insert(thread_idx, line_info);
}

void CSVValidator::Verify() const {
	thread_lines.Verify();
}

optional_idx CSVValidator::FirstUnverifiedBoundary() const {
	return thread_lines.FirstUnverifiedBoundary();
}

string CSVValidator::Print() const {
	return thread_lines.Print();
}

} // namespace duckdb
