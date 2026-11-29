//===----------------------------------------------------------------------===//
//                         DuckDB
//
// reader/widening_column_reader.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "column_reader.hpp"
#include "duckdb/common/types/vector_cache.hpp"

namespace duckdb {

//! Reads a nested column through a reader of a narrowed schema (only the selected sub-fields), and hands the result
//! up in the full type of the column, with the sub-fields that were not selected set to NULL
class WideningColumnReader : public ColumnReader {
public:
	static constexpr const PhysicalType TYPE = PhysicalType::INVALID;

public:
	WideningColumnReader(const ParquetReader &reader, const ParquetColumnSchema &full_schema,
	                     unique_ptr<ParquetColumnSchema> narrowed_schema, unique_ptr<ColumnReader> child_reader);

	//! A copy of `schema` that keeps only the sub-fields `indexes` selects, or nullptr for an unsupported shape
	static unique_ptr<ParquetColumnSchema> NarrowSchema(const ParquetColumnSchema &schema,
	                                                    const vector<duckdb::ColumnIndex> &indexes);

public:
	void InitializeRead(idx_t row_group_idx_p, idx_t row_group_num_rows, const duckdb_parquet::ColumnChunkList &columns,
	                    TProtocol &protocol_p) override;
	idx_t Read(ColumnReaderInput &input, Vector &result) override;
	void Skip(idx_t num_values) override;
	idx_t GroupRowsAvailable() override;
	idx_t FileOffset() const override;
	void GatherColumnChunks(unordered_set<idx_t> &column_chunks) override;
	void RegisterPrefetch(ThriftFileTransport &transport, bool allow_merge) override;
	void InitializePageIndex(const ParquetRowGroupPageIndex &page_index) override;

private:
	//! Declared before child_reader, which refers to it, so that it is destroyed after it
	unique_ptr<ParquetColumnSchema> narrowed_schema;
	unique_ptr<ColumnReader> child_reader;
	VectorCache read_cache;
	Vector read_vector;
};

} // namespace duckdb
