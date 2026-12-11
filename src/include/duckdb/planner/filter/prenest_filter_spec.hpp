//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/filter/prenest_filter_spec.hpp
//
// PROBE CODE. The format-agnostic description of an element-level pre-nest
// predicate: a conjunction over the element struct of one LIST column. The
// optimizer produces it, a file reader that supports pre-nest filtering
// consumes it (currently only Parquet).
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/atomic.hpp"
#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/planner/expression.hpp"

namespace duckdb {

class Deserializer;
class Serializer;

//! Lets the Filter above an UNNEST skip a predicate that the readers have already applied.
//!
//! The optimizer keeps that predicate in the Filter (so a reader that cannot apply it costs
//! performance, never correctness) but wraps it as
//!     CASE WHEN __internal_prenest_guard() THEN true ELSE <predicate> END
//! and the guard function returns Holds(). It holds only when
//!   - `armed`: the comprehension formed from the predicate became a PrenestFilterSpec at the
//!     scan, i.e. the readers were asked to apply it; and
//!   - not `fallback`: no reader has emitted rows of that list without applying it.
//!
//! `fallback` is sticky and is set by the reader thread before it returns any row that was not
//! filtered. The Filter evaluates a chunk in the same thread that produced it (the optimizer only
//! pairs a Filter with a scan through Filters, Projections and UNNESTs, all streaming operators
//! of one pipeline), so by program order that thread sees the flag before such a row reaches the
//! Filter. Another thread may see it late or early - early only costs an evaluation, and late is
//! harmless because its own rows came from its own reader, which did filter them.
struct PrenestGuard {
	atomic<bool> armed {false};
	atomic<bool> fallback {false};

	bool Holds() const {
		return armed.load(std::memory_order_relaxed) && !fallback.load(std::memory_order_relaxed);
	}
	void ReportFallback() {
		fallback.store(true, std::memory_order_relaxed);
	}
};

//! One "<field> <cmp> <literal>" term of the `parquet_prenest_filter` setting. The literal
//! stays a string here - the reader casts it to the field's real type once it knows the element
//! type, and compiles the term into the same expression shape `predicate` carries. The
//! optimizer does not produce these: it has the bound expression already.
struct PrenestRawCondition {
	string field;
	ExpressionType comparison;
	string literal;

	void Serialize(Serializer &serializer) const;
	static PrenestRawCondition Deserialize(Deserializer &deserializer);
};

//! A pre-nest predicate carried from the bind/optimize phase down to the readers.
//! Empty means "nothing was injected" and the reader keeps its normal behaviour.
struct PrenestFilterSpec {
	//! Root-relative path of the target LIST, in the optimizer's RenderPath spelling:
	//! field names joined by '.', with "[]" appended for each list-element step, e.g.
	//! "c_orders[].o_lineitems". This is what identifies the list to the reader - a bare
	//! name cannot, because one name may occur at several depths in a file.
	//!
	//! Empty when the predicate came from the `parquet_prenest_filter` setting, which
	//! speaks names rather than paths; the reader resolves it against the file schema.
	string list_path;
	//! Last segment of `list_path`. Not an identifier - two different lists can share it.
	//! Kept because it is what the counters are keyed on and what the setting accepts.
	string list_name;
	//! set only on the `parquet_prenest_filter` path, which speaks strings
	vector<PrenestRawCondition> conditions;
	//! The predicate the reader actually evaluates, over the element STRUCT: its leaves are
	//! BoundReferenceExpressions indexed by position in that struct, which is how
	//! PrenestFilterPushdown::Flatten leaves them. Shared rather than owned because
	//! ParquetOptions is copied by value to every reader of the scan; the expression is
	//! read-only during execution and each reader builds its own ExpressionExecutor over it,
	//! which is how DuckDB's physical operators share expressions between threads.
	//!
	//! Null when the predicate came from the `parquet_prenest_filter` setting, which is a
	//! string; the reader compiles that into the same shape in PrenestFilter::Bind.
	shared_ptr<Expression> predicate;
	//! The guards of the Filter predicates this spec was formed from (see PrenestGuard). A reader
	//! that ends up not applying the spec reports it to every one of them. Not serialized: after a
	//! plan round trip the guard functions have no state either, so their Filters evaluate as usual.
	vector<shared_ptr<PrenestGuard>> guards;

	bool empty() const {
		return conditions.empty() && !predicate;
	}

	//! Carried through plan serialization so that the round trip DuckDB performs under
	//! verify_serializer does not quietly drop the spec and turn the pre-nest path off.
	void Serialize(Serializer &serializer) const;
	static PrenestFilterSpec Deserialize(Deserializer &deserializer);
};

} // namespace duckdb
