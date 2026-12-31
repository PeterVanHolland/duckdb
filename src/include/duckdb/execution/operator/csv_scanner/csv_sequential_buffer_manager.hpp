//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/operator/csv_scanner/csv_sequential_buffer_manager.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/execution/operator/csv_scanner/csv_buffer_manager.hpp"

namespace duckdb {

//! Buffer manager for sequential sources (pipes, compressed or non-utf-8 files)
class CSVSequentialBufferManager : public CSVBufferManager {
public:
	CSVSequentialBufferManager(ClientContext &context, const CSVReaderOptions &options, const OpenFileInfo &file,
	                           bool per_file_single_threaded, unique_ptr<CSVFileHandle> file_handle);

	shared_ptr<CSVBufferHandle> GetBuffer(const idx_t buffer_idx) override;
	CSVBufferResidency GetBufferResidency(const idx_t buffer_idx, shared_ptr<CSVBufferHandle> &handle) override;
	void ResetBuffer(const idx_t buffer_idx) override;
	void SetSingleScanner(bool single_scanner) override;
	bool Done() const override;
	void ResetBufferManager() override;

private:
	void Initialize();
	//! Reads next buffer in reference to cached_buffers.front()
	bool ReadNextAndCacheIt();
	//! Releases the chain's own pin on the predecessor of an accessed buffer
	void UnpinPrevious(const idx_t pos);
	//! Releases the buffer that a single scanner leaves behind when it asks for this one
	void ReleaseBehindSingleScanner(const idx_t pos);
	//! Releases a buffer once the one before it is released, with the lock held
	void ReleaseBufferInternal(const idx_t buffer_idx);

	//! The last buffer it was accessed
	shared_ptr<CSVBuffer> last_buffer;
	idx_t global_csv_pos = 0;
	//! If this buffer manager is done (i.e., no more buffers to read beyond the ones that were cached
	bool done = false;
	unordered_set<idx_t> reset_when_possible;
	bool is_pipe;
	//! Whether one scanner reads the file in the scan that runs
	bool single_scanner = false;
};

} // namespace duckdb
