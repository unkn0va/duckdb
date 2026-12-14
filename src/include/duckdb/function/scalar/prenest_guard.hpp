//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/function/scalar/prenest_guard.hpp
//
// PROBE CODE. The guard that lets the Filter above an UNNEST skip a predicate
// the readers have already applied before nesting - see PrenestGuard.
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/function/function.hpp"
#include "duckdb/planner/filter/prenest_filter_spec.hpp"

namespace duckdb {

//! Bind data of __internal_prenest_guard(). A null guard (a user call, or a plan that went
//! through serialization) never holds, so the wrapped predicate is evaluated as usual.
struct PrenestGuardBindData : public FunctionData {
	explicit PrenestGuardBindData(shared_ptr<PrenestGuard> guard_p) : guard(std::move(guard_p)) {
	}

	shared_ptr<PrenestGuard> guard;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<PrenestGuardBindData>(guard);
	}
	bool Equals(const FunctionData &other) const override {
		return guard == other.Cast<PrenestGuardBindData>().guard;
	}
};

struct PrenestGuardExpression {
	//! CASE WHEN __internal_prenest_guard() THEN true ELSE <predicate> END
	static unique_ptr<Expression> Wrap(unique_ptr<Expression> predicate, shared_ptr<PrenestGuard> guard);
	//! The guard of a Wrap()ped expression, or nullptr when `expr` is not one
	static shared_ptr<PrenestGuard> Match(const Expression &expr);
	//! The predicate a Wrap()ped expression holds; `expr` must Match()
	static unique_ptr<Expression> Unwrap(unique_ptr<Expression> expr);
};

} // namespace duckdb
