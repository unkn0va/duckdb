#include "duckdb/function/scalar/prenest_guard.hpp"

#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/function/scalar/generic_functions.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

namespace duckdb {

namespace {

unique_ptr<FunctionData> PrenestGuardBind(ClientContext &, ScalarFunction &, vector<unique_ptr<Expression>> &) {
	// called by name from SQL: there is no guard, so it never holds
	return make_uniq<PrenestGuardBindData>(nullptr);
}

void PrenestGuardFunction(DataChunk &, ExpressionState &state, Vector &result) {
	auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
	bool holds = false;
	if (func_expr.bind_info) {
		auto &data = func_expr.bind_info->Cast<PrenestGuardBindData>();
		holds = data.guard && data.guard->Holds();
	}
	result.Reference(Value::BOOLEAN(holds));
}

void PrenestGuardSerialize(Serializer &, const optional_ptr<FunctionData>, const ScalarFunction &) {
	// the guard is shared runtime state between a scan and a Filter of one plan; it cannot be
	// carried through a round trip, and the deserialized side must then not hold
}

unique_ptr<FunctionData> PrenestGuardDeserialize(Deserializer &, ScalarFunction &) {
	return make_uniq<PrenestGuardBindData>(nullptr);
}

} // namespace

ScalarFunction InternalPrenestGuardFun::GetFunction() {
	ScalarFunction function(Name, {}, LogicalType::BOOLEAN, PrenestGuardFunction, PrenestGuardBind);
	function.SetSerializeCallback(PrenestGuardSerialize);
	function.SetDeserializeCallback(PrenestGuardDeserialize);
	// never constant-folded: its value changes while the query runs
	function.SetVolatile();
	return function;
}

unique_ptr<Expression> PrenestGuardExpression::Wrap(unique_ptr<Expression> predicate, shared_ptr<PrenestGuard> guard) {
	auto guard_call =
	    make_uniq<BoundFunctionExpression>(LogicalType::BOOLEAN, InternalPrenestGuardFun::GetFunction(),
	                                       vector<unique_ptr<Expression>>(),
	                                       make_uniq<PrenestGuardBindData>(std::move(guard)));
	auto alias = predicate->alias;
	auto result = make_uniq<BoundCaseExpression>(std::move(guard_call),
	                                             make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)),
	                                             std::move(predicate));
	result->alias = std::move(alias);
	return std::move(result);
}

shared_ptr<PrenestGuard> PrenestGuardExpression::Match(const Expression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_CASE) {
		return nullptr;
	}
	auto &case_expr = expr.Cast<BoundCaseExpression>();
	if (case_expr.case_checks.size() != 1 || !case_expr.else_expr) {
		return nullptr;
	}
	auto &when = *case_expr.case_checks[0].when_expr;
	if (when.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return nullptr;
	}
	auto &func = when.Cast<BoundFunctionExpression>();
	if (func.function.name != InternalPrenestGuardFun::Name || !func.bind_info) {
		return nullptr;
	}
	return func.bind_info->Cast<PrenestGuardBindData>().guard;
}

unique_ptr<Expression> PrenestGuardExpression::Unwrap(unique_ptr<Expression> expr) {
	D_ASSERT(Match(*expr));
	auto &case_expr = expr->Cast<BoundCaseExpression>();
	return std::move(case_expr.else_expr);
}

} // namespace duckdb
