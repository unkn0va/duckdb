#include "duckdb/execution/operator/filter/physical_filter.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/scalar/prenest_guard.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/parallel/thread_context.hpp"
namespace duckdb {

PhysicalFilter::PhysicalFilter(PhysicalPlan &physical_plan, vector<LogicalType> types,
                               vector<unique_ptr<Expression>> select_list, idx_t estimated_cardinality)
    : CachingPhysicalOperator(physical_plan, PhysicalOperatorType::FILTER, std::move(types), estimated_cardinality) {
	D_ASSERT(!select_list.empty());
	// A conjunct wrapped in a PrenestGuard is kept unwrapped in `expression`; the guard decides per
	// chunk whether it has to be evaluated at all (see ExecuteInternal). Evaluating the wrapper itself
	// would cost a selection pass per row even when the guard holds.
	vector<shared_ptr<PrenestGuard>> guards(select_list.size());
	for (idx_t i = 0; i < select_list.size(); i++) {
		guards[i] = PrenestGuardExpression::Match(*select_list[i]);
		if (guards[i]) {
			prenest_guards.push_back(guards[i]);
		}
	}
	if (!prenest_guards.empty()) {
		vector<unique_ptr<Expression>> unguarded;
		for (idx_t i = 0; i < select_list.size(); i++) {
			if (guards[i]) {
				select_list[i] = PrenestGuardExpression::Unwrap(std::move(select_list[i]));
			} else {
				unguarded.push_back(select_list[i]->Copy());
			}
		}
		if (!unguarded.empty()) {
			unguarded_expression = CombineConjuncts(std::move(unguarded));
		}
	}
	expression = CombineConjuncts(std::move(select_list));
}

unique_ptr<Expression> PhysicalFilter::CombineConjuncts(vector<unique_ptr<Expression>> conjuncts) {
	// a conjunction of the select list; a lone conjunct is returned as is
	return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(conjuncts));
}

class FilterState : public CachingOperatorState {
public:
	FilterState(ExecutionContext &context, Expression &expr, optional_ptr<Expression> unguarded_expr)
	    : executor(context.client, expr), sel(STANDARD_VECTOR_SIZE) {
		if (unguarded_expr) {
			unguarded_executor = make_uniq<ExpressionExecutor>(context.client, *unguarded_expr);
		}
	}

	ExpressionExecutor executor;
	//! the conjuncts without a PrenestGuard, used while every guard holds
	unique_ptr<ExpressionExecutor> unguarded_executor;
	SelectionVector sel;

public:
	void Finalize(const PhysicalOperator &op, ExecutionContext &context) override {
		context.thread.profiler.Flush(op);
	}

	bool SupportsReuse() const override {
		return true;
	}

	void Reset() override {
		ResetCachingState();
	}
};

void PhysicalFilter::InitializeOutputChunk(Allocator &allocator, DataChunk &chunk) const {
	// every output column only references or slices the input
	chunk.Initialize(allocator, types, vector<bool>(types.size(), false));
}

unique_ptr<OperatorState> PhysicalFilter::GetOperatorState(ExecutionContext &context) const {
	return make_uniq<FilterState>(context, *expression, unguarded_expression.get());
}

OperatorResultType PhysicalFilter::ExecuteInternal(ExecutionContext &context, DataChunk &input, DataChunk &chunk,
                                                   GlobalOperatorState &gstate, OperatorState &state_p) const {
	auto &state = state_p.Cast<FilterState>();
	auto executor = &state.executor;
	if (!prenest_guards.empty()) {
		bool holds = true;
		for (auto &guard : prenest_guards) {
			holds = holds && guard->Holds();
		}
		if (holds) {
			// every reader applied the guarded conjuncts to the rows of this chunk
			if (!state.unguarded_executor) {
				chunk.Reference(input);
				return OperatorResultType::NEED_MORE_INPUT;
			}
			executor = state.unguarded_executor.get();
		}
	}
	idx_t result_count = executor->SelectExpression(input, state.sel);
	if (result_count == input.size()) {
		// nothing was filtered: skip adding any selection vectors
		chunk.Reference(input);
	} else if (result_count > 0) {
		chunk.Slice(input, state.sel, result_count);
	}
	return OperatorResultType::NEED_MORE_INPUT;
}

InsertionOrderPreservingMap<string> PhysicalFilter::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	result["__expression__"] = expression->GetName().GetIdentifierName();
	if (!prenest_guards.empty()) {
		result["Pre-nest Guarded"] = to_string(prenest_guards.size());
	}
	SetEstimatedCardinality(result, estimated_cardinality);
	return result;
}

} // namespace duckdb
