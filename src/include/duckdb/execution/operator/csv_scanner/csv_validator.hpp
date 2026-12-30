//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/operator/csv_scanner/csv_validator.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/map.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/common/typedefs.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

//! Information used to validate
struct ValidatorLine {
	ValidatorLine(idx_t boundary_idx_p, idx_t start_pos_p, idx_t end_pos_p, bool stopped_in_quotes_p)
	    : boundary_idx(boundary_idx_p), start_pos(start_pos_p), end_pos(end_pos_p),
	      stopped_in_quotes(stopped_in_quotes_p) {
	}
	//! The boundary of its file that the scan read
	const idx_t boundary_idx;
	const idx_t start_pos;
	const idx_t end_pos;
	//! Whether the scan stopped inside a quoted value before the end of the file
	const bool stopped_in_quotes;
};

struct ThreadLines {
	ThreadLines() {};
	//! Validate everything is as it should be, returns true if it's all good, false o.w.
	void Verify() const;
	//! The first boundary whose scan may differ from a single threaded read, set when the scans do not line up
	optional_idx FirstUnverifiedBoundary() const;

	void Insert(idx_t thread, ValidatorLine line_info);

	string Print() const;

private:
	map<idx_t, ValidatorLine> thread_lines;
	//! We allow up to 2 bytes of error margin (basically \r\n)
	static constexpr idx_t error_margin = 2;
};

//! The validator works by double-checking that threads started and ended in the right positions
struct CSVValidator {
	CSVValidator() {
	}
	//! Validate that all lines are good
	void Verify() const;
	//! The first boundary whose scan may differ from a single threaded read, set when the scans do not line up
	optional_idx FirstUnverifiedBoundary() const;

	//! Inserts line_info to a given thread index
	void Insert(idx_t thread, ValidatorLine line_info);

	string Print() const;

private:
	//! Thread lines for this file
	ThreadLines thread_lines;
};

} // namespace duckdb
