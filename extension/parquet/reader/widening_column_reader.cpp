#include "reader/widening_column_reader.hpp"

#include <algorithm>

#include "parquet_reader.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/list_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"

namespace duckdb {

WideningColumnReader::WideningColumnReader(const ParquetReader &reader, const ParquetColumnSchema &full_schema,
                                           unique_ptr<ParquetColumnSchema> narrowed_schema_p,
                                           unique_ptr<ColumnReader> child_reader_p)
    : ColumnReader(reader, full_schema), narrowed_schema(std::move(narrowed_schema_p)),
      child_reader(std::move(child_reader_p)), read_cache(reader.allocator, child_reader->Type()),
      read_vector(read_cache) {
	child_reader->SetParent(*this);
}

unique_ptr<ParquetColumnSchema> WideningColumnReader::NarrowSchema(const ParquetColumnSchema &schema,
                                                                   const vector<duckdb::ColumnIndex> &indexes) {
	auto result = make_uniq<ParquetColumnSchema>(schema);
	if (indexes.empty() || schema.children.empty()) {
		return result;
	}
	if (schema.schema_type != ParquetColumnSchemaType::COLUMN) {
		return nullptr;
	}
	for (auto &index : indexes) {
		if (!index.HasPrimaryIndex() || index.IsPushdownExtract() ||
		    index.GetPrimaryIndex() >= schema.children.size()) {
			return nullptr;
		}
	}
	switch (schema.type.id()) {
	case LogicalTypeId::STRUCT: {
		// keep the selected fields in the order of the full struct
		vector<reference<const duckdb::ColumnIndex>> selected(indexes.begin(), indexes.end());
		std::sort(selected.begin(), selected.end(), [](const duckdb::ColumnIndex &a, const duckdb::ColumnIndex &b) {
			return a.GetPrimaryIndex() < b.GetPrimaryIndex();
		});
		vector<ParquetColumnSchema> children;
		child_list_t<LogicalType> child_types;
		vector<idx_t> narrowed_from;
		for (idx_t i = 0; i < selected.size(); i++) {
			auto child_idx = selected[i].get().GetPrimaryIndex();
			if (i > 0 && selected[i - 1].get().GetPrimaryIndex() == child_idx) {
				return nullptr;
			}
			auto child = NarrowSchema(schema.children[child_idx], selected[i].get().GetChildIndexes());
			if (!child) {
				return nullptr;
			}
			child_types.emplace_back(StructType::GetChildName(schema.type, child_idx), child->type);
			children.push_back(std::move(*child));
			narrowed_from.push_back(child_idx);
		}
		result->type = LogicalType::STRUCT(std::move(child_types));
		result->children = std::move(children);
		// PROBE: a pre-nest predicate is bound against the full element struct and re-pointed at this one
		result->narrowed_from = std::move(narrowed_from);
		result->full_type = schema.type;
		return result;
	}
	case LogicalTypeId::LIST: {
		// a list has a single child: its element (index 0)
		if (indexes.size() != 1 || schema.children.size() != 1) {
			return nullptr;
		}
		auto child = NarrowSchema(schema.children[0], indexes[0].GetChildIndexes());
		if (!child) {
			return nullptr;
		}
		result->type = LogicalType::LIST(child->type);
		result->children.clear();
		result->children.push_back(std::move(*child));
		return result;
	}
	default:
		return nullptr;
	}
}

static void SetAllNull(Vector &target, idx_t count) {
	ConstantVector::SetNull(target, count_t(count));
	target.Flatten();
}

//! Make `result` (of the full type) hold `source` (of the narrowed type): the fields that were read are referenced,
//! the fields that were not read are all NULL
static void WidenInto(Vector &source, Vector &result, idx_t count) {
	auto &full_type = result.GetType();
	if (source.GetType() == full_type) {
		result.Reference(source);
		return;
	}
	if (source.GetVectorType() != VectorType::FLAT_VECTOR) {
		source.Flatten();
	}
	// not every reader sets the size of the vector it reads into (e.g. the list reader)
	FlatVector::SetSize(source, count);
	switch (full_type.InternalType()) {
	case PhysicalType::STRUCT: {
		auto &source_types = StructType::GetChildTypes(source.GetType());
		auto &result_types = StructType::GetChildTypes(full_type);
		auto &source_entries = StructVector::GetEntries(source);
		auto &result_entries = StructVector::GetEntries(result);
		idx_t source_idx = 0;
		for (idx_t result_idx = 0; result_idx < result_types.size(); result_idx++) {
			if (source_idx < source_types.size() && source_types[source_idx].first == result_types[result_idx].first) {
				WidenInto(source_entries[source_idx], result_entries[result_idx], count);
				source_idx++;
			} else {
				SetAllNull(result_entries[result_idx], count);
			}
		}
		if (source_idx != source_types.size()) {
			throw InternalException("WideningColumnReader: narrowed struct fields do not match the full struct");
		}
		FlatVector::SetValidity(result, FlatVector::Validity(source));
		FlatVector::SetSize(result, count);
		return;
	}
	case PhysicalType::LIST: {
		auto list_size = ListVector::GetListSize(source);
		ListVector::Reserve(result, list_size);
		ListVector::SetListSize(result, list_size);
		{
			auto writer = FlatVector::Writer<list_entry_t>(result, count);
			for (auto entry : source.Values<list_entry_t>()) {
				if (entry.IsValid()) {
					writer.WriteValue(entry.GetValueUnsafe());
				} else {
					writer.WriteNull();
				}
			}
		}
		WidenInto(ListVector::GetChildMutable(source), ListVector::GetChildMutable(result), list_size);
		return;
	}
	default:
		throw InternalException("WideningColumnReader: unsupported type %s", full_type.ToString());
	}
}

void WideningColumnReader::InitializeRead(idx_t row_group_idx_p, idx_t row_group_num_rows,
                                          const duckdb_parquet::ColumnChunkList &columns, TProtocol &protocol_p) {
	child_reader->InitializeRead(row_group_idx_p, row_group_num_rows, columns, protocol_p);
}

idx_t WideningColumnReader::Read(ColumnReaderInput &input, Vector &result) {
	read_vector.ResetFromCache(read_cache);
	auto amount = child_reader->Read(input, read_vector);
	WidenInto(read_vector, result, amount);
	return amount;
}

void WideningColumnReader::Skip(idx_t num_values) {
	child_reader->Skip(num_values);
}

idx_t WideningColumnReader::GroupRowsAvailable() {
	return child_reader->GroupRowsAvailable();
}

idx_t WideningColumnReader::FileOffset() const {
	return child_reader->FileOffset();
}

void WideningColumnReader::GatherColumnChunks(unordered_set<idx_t> &column_chunks) {
	child_reader->GatherColumnChunks(column_chunks);
}

void WideningColumnReader::RegisterPrefetch(ThriftFileTransport &transport, bool allow_merge) {
	child_reader->RegisterPrefetch(transport, allow_merge);
}

void WideningColumnReader::InitializePageIndex(const ParquetRowGroupPageIndex &page_index) {
	child_reader->InitializePageIndex(page_index);
}

} // namespace duckdb
