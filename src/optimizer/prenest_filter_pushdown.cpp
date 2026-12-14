#include "duckdb/optimizer/prenest_filter_pushdown.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/function/scalar/prenest_guard.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/optimizer/remove_unused_columns.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_comprehension_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_unnest_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/filter/prenest_filter_spec.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_unnest.hpp"

//===--------------------------------------------------------------------===//
// Ordering dependency: this pass must run AFTER OptimizerType::EXPRESSION_REWRITER
//===--------------------------------------------------------------------===//
// This pass only ever inspects the TOP-LEVEL AND conjuncts of a LogicalFilter. It
// does not descend into a disjunction and it never performs a DNF rewrite, so a
// predicate written as
//
//     (A AND C) OR (B AND C)
//
// is invisible to it as written - there is no top-level conjunct to classify.
//
// Such predicates are nevertheless extracted in practice, because DuckDB's own
// DistributivityRule (src/optimizer/rule/distributivity.cpp, registered in
// optimizer.cpp as part of the EXPRESSION_REWRITER pass) has already lifted the
// common factor out by the time we run:
//
//     (A AND C) OR (B AND C)   ==>   C AND (A OR B)
//
// leaving C as a plain top-level conjunct that we then classify normally. TPC-H
// q19 is the case that exercises this: its WHERE is a three-way OR, and the two
// conjuncts common to all three branches reach us already flattened.
//
// The soundness condition for that rewrite - a factor may only be lifted when it
// appears in EVERY branch - is enforced there, not here, by intersecting the
// expression set of each branch (distributivity.cpp, "we want to find expressions
// that occur in each of the children of the OR"). This pass deliberately does not
// duplicate that check: it never sees a partial factor in the first place.
//
// Consequences worth knowing:
//   * The dependency is on ORDER, not on correctness. Running with the rewriter
//     disabled (SET disabled_optimizers='expression_rewriter') simply means the OR
//     stays intact, nothing is classified, and no predicate is pushed. Results stay
//     correct; only the optimization is lost. That direction is covered by
//     test/sql/optimizer/prenest/prenest_distributivity_dependency.test.
//   * A factor lifted this way can still fail to reach the scan for an unrelated
//     reason - see IsPushablePredicate. q19's `l_shipmode IN ('AIR','AIR REG')` is
//     lifted as a common factor and does reach the scan: it arrives as a
//     CONJUNCTION_OR of comparisons, which the reader evaluates directly.
//===--------------------------------------------------------------------===//

namespace duckdb {

namespace {

//! One step of the access path from a scan's root column down to a list or field:
//! either "descend into the LIST element" or "take struct field <name>".
struct PrenestPathEntry {
	bool element;
	string name;
};

//! Reduces a struct-extract chain to (column reference, field names). Reuses
//! BaseColumnPruner::HandleExtractRecursive so a get_field chain is interpreted
//! exactly the way the nested-projection column pruner interprets it.
class ExtractChainReducer : public BaseColumnPruner {
public:
	//! Returns false unless `expr` is a plain column reference or a pure chain of
	//! struct field accesses on one.
	bool Reduce(unique_ptr<Expression> &expr, ColumnBinding &binding, vector<string> &field_path,
	            LogicalType &leaf_type) {
		if (expr->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			auto &ref = expr->Cast<BoundColumnRefExpression>();
			binding = ref.Binding();
			leaf_type = ref.GetReturnType();
			return true;
		}
		optional_ptr<unique_ptr<Expression>> colref;
		vector<ReferencedExtractComponent> components;
		ColumnIndex root(0);
		reference<ColumnIndex> path_ref(root);
		if (!HandleExtractRecursive(expr, colref, path_ref, components)) {
			return false;
		}
		if (!colref || root.ChildIndexCount() != 1) {
			return false;
		}
		auto &colref_expr = (*colref)->Cast<BoundColumnRefExpression>();
		binding = colref_expr.Binding();
		return IndexPathToNames(colref_expr.GetReturnType(), root.GetChildIndex(0), field_path, leaf_type);
	}

private:
	//! Translate the index path produced by the pruner into field names. Anything
	//! that is not a plain STRUCT field access along the way (a VARIANT extract,
	//! for instance) makes this fail, which keeps such chains out of the probe.
	static bool IndexPathToNames(const LogicalType &root_type, const ColumnIndex &path, vector<string> &names,
	                             LogicalType &leaf_type) {
		reference<const ColumnIndex> current(path);
		auto type = root_type;
		while (true) {
			if (type.id() != LogicalTypeId::STRUCT || !current.get().HasPrimaryIndex()) {
				return false;
			}
			auto &children = StructType::GetChildTypes(type);
			auto index = current.get().GetPrimaryIndex();
			if (index >= children.size()) {
				return false;
			}
			names.push_back(children[index].first.GetIdentifierName());
			type = children[index].second;
			auto &child_indexes = current.get().GetChildIndexes();
			if (child_indexes.empty()) {
				break;
			}
			if (child_indexes.size() != 1) {
				return false;
			}
			current = child_indexes[0];
		}
		leaf_type = std::move(type);
		return true;
	}
};

//! Whether the reader may evaluate this predicate. IsElementEvaluable below decides what has a
//! per-element MEANING; this decides what is safe to move EARLIER. The pre-nest filter runs
//! during list assembly, so it sees elements of rows a row-level filter would have removed
//! first - a predicate that throws on one of those would turn a working query into an error.
//! PrenestFilter::Apply also catches, but that is the net, not the design: these classes are
//! the ones that cannot throw on their own, so a CAST or a FUNCTION stays above the UNNEST.
//!
//! On this base a comparison, a BETWEEN and a CAST are no longer expression classes of their own:
//! all three are BOUND_FUNCTION, told apart by their expression type. So the class alone no longer
//! decides; within BOUND_FUNCTION only the built-in comparisons and BETWEEN are let through, which
//! is exactly the set the old BOUND_COMPARISON / BOUND_BETWEEN classes covered, while a CAST
//! (OPERATOR_CAST) and every other function are still kept above the UNNEST.
static bool IsComparisonOrBetween(const Expression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	if (BoundComparisonExpression::IsComparison(expr)) {
		return true;
	}
	return expr.GetExpressionType() == ExpressionType::COMPARE_BETWEEN &&
	       BoundBetweenExpression::HasValidBindData(expr.Cast<BoundFunctionExpression>());
}

bool IsPushablePredicate(const Expression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_CONJUNCTION:
	case ExpressionClass::BOUND_CONSTANT:
	case ExpressionClass::BOUND_OPERATOR:
	case ExpressionClass::BOUND_REF:
		break;
	case ExpressionClass::BOUND_FUNCTION:
		if (IsComparisonOrBetween(expr)) {
			break;
		}
		// a CAST or any other function: both can throw at evaluation time
		return false;
	default:
		return false;
	}
	auto pushable = true;
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
		if (!IsPushablePredicate(child)) {
			pushable = false;
		}
	});
	return pushable;
}

//! Whether an expression means anything when evaluated against a single list element.
//! Adapted from CanEvaluateOnElement in the pushdown_unnest.cpp removed in fff6e6276e:
//! subqueries, window and aggregate expressions have no per-element meaning, and a volatile
//! function would be evaluated over a different set of values than it is today.
bool IsElementEvaluable(const Expression &expr) {
	// (BETWEEN, CAST and the comparisons are BOUND_FUNCTION on this base, see IsPushablePredicate)
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_CASE:
	case ExpressionClass::BOUND_COLUMN_REF:
	case ExpressionClass::BOUND_CONJUNCTION:
	case ExpressionClass::BOUND_CONSTANT:
	case ExpressionClass::BOUND_FUNCTION:
	case ExpressionClass::BOUND_OPERATOR:
	case ExpressionClass::BOUND_REF:
		break;
	default:
		// BOUND_SUBQUERY, BOUND_WINDOW, BOUND_AGGREGATE, BOUND_LAMBDA, BOUND_PARAMETER, ...
		return false;
	}
	if (expr.IsVolatile()) {
		return false;
	}
	auto evaluable = true;
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
		if (!IsElementEvaluable(child)) {
			evaluable = false;
		}
	});
	return evaluable;
}

bool FindStructChild(const LogicalType &struct_type, const string &name, idx_t &result) {
	if (struct_type.id() != LogicalTypeId::STRUCT) {
		return false;
	}
	auto &children = StructType::GetChildTypes(struct_type);
	for (idx_t i = 0; i < children.size(); i++) {
		if (children[i].first == name) {
			result = i;
			return true;
		}
	}
	return false;
}

bool ReferencesUnnest(const Expression &expr, TableIndex unnest_index) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		return expr.Cast<BoundColumnRefExpression>().Binding().table_index == unnest_index;
	}
	auto found = false;
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
		if (ReferencesUnnest(child, unnest_index)) {
			found = true;
		}
	});
	return found;
}

bool HasColumnRef(const Expression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		return true;
	}
	auto found = false;
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) {
		if (HasColumnRef(child)) {
			found = true;
		}
	});
	return found;
}

//! Whether a value of this type can contain a LIST. Dropping elements changes the list, and
//! with it every value that contains it, so a value whose origin we could not trace is only
//! safe when no list can be hiding inside it. Unknown NESTED types answer true: the point of
//! the check is that we do not know what we are looking at.
bool CanContainList(const LogicalType &type) {
	switch (type.id()) {
	case LogicalTypeId::LIST:
	case LogicalTypeId::ARRAY:
	case LogicalTypeId::MAP:
		return true;
	case LogicalTypeId::STRUCT:
		for (auto &child : StructType::GetChildTypes(type)) {
			if (CanContainList(child.second)) {
				return true;
			}
		}
		return false;
	case LogicalTypeId::UNION:
		for (idx_t i = 0; i < UnionType::GetMemberCount(type); i++) {
			if (CanContainList(UnionType::GetMemberType(type, i))) {
				return true;
			}
		}
		return false;
	default:
		return type.IsNested();
	}
}

//! A statement-level operator that wraps a query rather than being part of it. These do not
//! override LogicalOperator::GetColumnBindings, so the default hands back the synthetic
//! ColumnBinding(0, 0) - a binding that belongs to nobody but happens to resolve, via
//! FindDefiningOperator(0), to whichever scan was given table index 0. SafeToTruncate would
//! then read that scan's first column as "the query's output" and refuse every pushdown.
//!
//! Descending past them is not merely a workaround for EXPLAIN. For DML, COPY TO and CREATE
//! TABLE AS the wrapped query's output is what gets written, so the child's bindings are
//! exactly the set that has to stay observable; for EXPLAIN nothing is exposed at all, and
//! using the child's bindings makes `EXPLAIN <query>` decide the same way as `<query>`, which
//! is what makes a plan-shape test meaningful.
bool IsStatementWrapper(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_EXPLAIN:
	case LogicalOperatorType::LOGICAL_INSERT:
	case LogicalOperatorType::LOGICAL_DELETE:
	case LogicalOperatorType::LOGICAL_UPDATE:
	case LogicalOperatorType::LOGICAL_MERGE_INTO:
	case LogicalOperatorType::LOGICAL_CREATE_TABLE:
	case LogicalOperatorType::LOGICAL_COPY_TO_FILE:
		return true;
	default:
		// LOGICAL_PRAGMA and friends are leaves - they never wrap a query, so the synthetic
		// binding they inherit has no scan under it to be mistaken for.
		return false;
	}
}

//! The operator whose output is what the statement actually produces.
LogicalOperator &ResultProducer(LogicalOperator &plan) {
	auto current = &plan;
	while (IsStatementWrapper(*current) && current->children.size() == 1) {
		current = current->children[0].get();
	}
	return *current;
}

//! The bare name of the list a source points at - this is what the reader matches against
//! the parquet schema node, which knows nothing about paths.
string LastSegment(const string &source) {
	auto pos = source.rfind('.');
	auto name = pos == string::npos ? source : source.substr(pos + 1);
	while (name.size() >= 2 && name.compare(name.size() - 2, 2, "[]") == 0) {
		name = name.substr(0, name.size() - 2);
	}
	return name;
}

//! "c_orders[].o_lineitems": a field step is its name, an element step is "[]" appended to
//! the field it descends into. Spelling the element steps out keeps the path round-trippable
//! AT THE STRING LEVEL, which matters because a plain struct field produces two adjacent
//! names with no element step between them. It is not round-trippable at the STEP level -
//! see ParsePath.
string RenderPath(const vector<PrenestPathEntry> &path) {
	string result;
	for (auto &step : path) {
		if (step.element) {
			result += "[]";
			continue;
		}
		if (!result.empty()) {
			result += ".";
		}
		result += step.name;
	}
	return result;
}

//! The inverse of RenderPath, and not a faithful one: the encoding is not injective. A field
//! whose own name contains '.' or ends in "[]" renders to a string another node also renders
//! to, and parsing that string back splits it at the wrong places - a column literally named
//! "a.b" comes back as two steps. Escaping would fix it and is deliberately not done; the two
//! consumers are expected to notice instead, and both do:
//!
//!   - the reader counts how many schema nodes a path matches and attaches nothing unless
//!     there is exactly one (parquet_reader.cpp, CountPathMatches)
//!   - SafeToTruncate compares STEP LISTS, so a mis-split target matches no UNNEST, nothing
//!     lands in `iterated`, and the lookup at the end of the function refuses
//!
//! Both halves are covered by prenest_schema_shapes.test (s3a refused by the optimizer, s3b by
//! the reader) and by prenest_name_collision.test.
vector<PrenestPathEntry> ParsePath(const string &rendered) {
	vector<PrenestPathEntry> result;
	for (auto &segment : StringUtil::Split(rendered, ".")) {
		auto name = segment;
		idx_t elements = 0;
		while (name.size() >= 2 && name.compare(name.size() - 2, 2, "[]") == 0) {
			name = name.substr(0, name.size() - 2);
			elements++;
		}
		result.push_back(PrenestPathEntry {false, name});
		for (idx_t i = 0; i < elements; i++) {
			result.push_back(PrenestPathEntry {true, string()});
		}
	}
	return result;
}

//===--------------------------------------------------------------------===//
// Extractor
//===--------------------------------------------------------------------===//
class PrenestFilterExtractor {
public:
	PrenestFilterExtractor(ClientContext &context_p, bool guard_enabled_p)
	    : context(context_p), guard_enabled(guard_enabled_p) {
	}

	PrenestPushdownStats Run(unique_ptr<LogicalOperator> &plan) {
		root = plan.get();
		CollectOperators(*plan);
		FormComprehensions(plan);
		AbsorbAtScan(plan);
		RollUp(plan);
		StripLeftovers(plan);
		UnwrapUnarmedGuards(*plan);
		return stats;
	}

private:
	//===------------------------------------------------------------------===//
	// Pass 1 - three-way classification at a Filter sitting on an UNNEST
	//===------------------------------------------------------------------===//
	void FormComprehensions(unique_ptr<LogicalOperator> &op) {
		// Top-down. Classifying a Filter inserts a new Filter below the UNNEST it sat on, and
		// that new Filter has to meet the next UNNEST down in turn - which only happens if the
		// parent is handled before we descend.
		Classify(op);
		for (auto &child : op->children) {
			FormComprehensions(child);
		}
	}

	void Classify(unique_ptr<LogicalOperator> &op) {
		if (op->type != LogicalOperatorType::LOGICAL_FILTER || op->children.empty()) {
			return;
		}
		// Binders are named against the UNNEST directly beneath the Filter. Comprehensions
		// carry an absolute source, so for those we may look through Projections to find the
		// next UNNEST down - that is what lets a comprehension keep descending.
		auto direct = op->children[0]->type == LogicalOperatorType::LOGICAL_UNNEST;
		auto cursor = op->children[0].get();
		while ((cursor->type == LogicalOperatorType::LOGICAL_PROJECTION ||
		        cursor->type == LogicalOperatorType::LOGICAL_FILTER) &&
		       !cursor->children.empty()) {
			cursor = cursor->children[0].get();
		}
		if (cursor->type != LogicalOperatorType::LOGICAL_UNNEST) {
			return;
		}
		auto &unnest = cursor->Cast<LogicalUnnest>();

		// Classify each conjunct of the Filter into one of three buckets:
		//   comprehensions - already a BoundComprehensionExpression, from a deeper UNNEST
		//   binders        - predicates referencing THIS UNNEST's output element
		//   passthroughs   - predicates with no relation to this UNNEST
		vector<idx_t> comprehensions;
		vector<idx_t> binders;
		for (idx_t i = 0; i < op->expressions.size(); i++) {
			auto &expr = op->expressions[i];
			if (expr->GetExpressionClass() == ExpressionClass::BOUND_COMPREHENSION) {
				comprehensions.push_back(i);
			} else if (direct && ReferencesUnnest(*expr, unnest.unnest_index)) {
				binders.push_back(i);
			} else {
				// A passthrough could move below the UNNEST, but FilterPushdown has already
				// placed it; moving it again would only duplicate that work. Classifying it
				// is what matters - it is not a binder, so it never blocks comprehension
				// formation. That is what replaces the old plan-wide use counter.
				stats.passthroughs++;
			}
		}
		if (comprehensions.empty() && binders.empty()) {
			return;
		}

		// Is this UNNEST shaped like a comprehension binder? Exactly one list to iterate, so
		// the binder is unambiguous. (DuckDB has no struct-unnest inside LogicalUnnest - UNNEST
		// over a STRUCT is expanded by the binder - so the LIST check covers both of
		// DataFusion's `can_form_comprehension` conditions.)
		auto can_form = unnest.expressions.size() == 1 &&
		                unnest.expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_UNNEST &&
		                unnest.expressions[0]->Cast<BoundUnnestExpression>().Child()->GetReturnType().id() ==
		                    LogicalTypeId::LIST;
		string source;
		if (can_form) {
			can_form = ResolveSource(unnest, source);
		}

		vector<unique_ptr<Expression>> formed;
		// Incoming comprehensions descend past this UNNEST. When this UNNEST iterates a
		// nameable list we wrap them in a generator level for it - NestedFilterBody::Recurse -
		// so the nesting reads the way the plan does. The wrap is what "deep" means; the
		// source each carries is already absolute, so an unwrappable level (can_form false)
		// can simply let them through rather than stranding them.
		for (auto i : comprehensions) {
			auto lifted = std::move(op->expressions[i]);
			if (can_form) {
				lifted = make_uniq<BoundComprehensionExpression>(source, nullptr, std::move(lifted));
				stats.levels_lifted++;
			}
			formed.push_back(std::move(lifted));
		}
		if (can_form) {
			auto element_type =
			    ListType::GetChildType(unnest.expressions[0]->Cast<BoundUnnestExpression>().Child()->GetReturnType());
			for (auto i : binders) {
				auto flat = Flatten(*op->expressions[i], ColumnBinding(unnest.unnest_index, ProjectionIndex(0)), element_type);
				if (!flat) {
					stats.binders_not_formable++;
					continue;
				}
				auto comprehension = make_uniq<BoundComprehensionExpression>(source, std::move(flat));
				if (guard_enabled) {
					// The binder stays in this Filter (see below), but guarded: if the comprehension
					// becomes a spec at the scan and every reader applies it, the Filter has nothing
					// left to drop and skips the evaluation. Unarmed guards are unwrapped at the end.
					auto guard = make_shared_ptr<PrenestGuard>();
					comprehension->guard = guard;
					op->expressions[i] = PrenestGuardExpression::Wrap(std::move(op->expressions[i]), guard);
				}
				formed.push_back(std::move(comprehension));
				stats.comprehensions_formed++;
			}
		} else {
			stats.binders_not_formable += binders.size();
		}

		// drop the comprehensions we moved out (binders stay - see below)
		vector<unique_ptr<Expression>> kept;
		for (auto &expr : op->expressions) {
			if (expr) {
				kept.push_back(std::move(expr));
			}
		}
		op->expressions = std::move(kept);

		if (formed.empty()) {
			CollapseIfEmpty(op);
			return;
		}
		// The binder itself is deliberately NOT removed from the Filter above. DataFusion moves
		// it, because it has a Filtered UNNEST operator to consume the comprehension; with no
		// consumer the predicate would simply be lost. Leaving it in place makes the whole rule
		// additive - whatever becomes of the comprehension below, the rows are still filtered
		// here - so a mis-pushed predicate costs performance, never correctness.
		auto filter = make_uniq<LogicalFilter>();
		filter->expressions = std::move(formed);
		filter->children.push_back(std::move(unnest.children[0]));
		filter->ResolveOperatorTypes();
		unnest.children[0] = std::move(filter);
		CollapseIfEmpty(op);
	}

	//! A Filter we emptied of comprehensions has nothing left to do
	static void CollapseIfEmpty(unique_ptr<LogicalOperator> &op) {
		if (op->type == LogicalOperatorType::LOGICAL_FILTER && op->expressions.empty() && !op->children.empty()) {
			op = std::move(op->children[0]);
		}
	}

	//! Rewrite `expr` so the element's fields are referenced directly instead of through
	//! struct_extract chains: `struct_extract(l, 'l_quantity') < 24` becomes `#l_quantity < 24`,
	//! the reference indexed by position in the element struct. Returns nullptr when the
	//! predicate cannot be evaluated against one element alone.
	unique_ptr<Expression> Flatten(const Expression &expr, ColumnBinding element_binding,
	                               const LogicalType &element_type) {
		if (!IsElementEvaluable(expr)) {
			return nullptr;
		}
		auto copy = expr.Copy();
		auto failed = false;
		FlattenInPlace(copy, element_binding, element_type, failed);
		if (failed || !copy) {
			return nullptr;
		}
		// Anything still referencing a column refers to something other than this element (a
		// column of the child plan, a correlated reference) and is not available per element.
		if (HasColumnRef(*copy)) {
			return nullptr;
		}
		return copy;
	}

	void FlattenInPlace(unique_ptr<Expression> &expr, ColumnBinding element_binding, const LogicalType &element_type,
	                    bool &failed) {
		ExtractChainReducer reducer;
		ColumnBinding found;
		vector<string> field_path;
		LogicalType leaf_type;
		if (reducer.Reduce(expr, found, field_path, leaf_type) && found == element_binding) {
			if (field_path.size() != 1) {
				// the whole element, or a field nested deeper than the element struct: the
				// pre-nest filter is only defined over direct children of the element
				failed = true;
				return;
			}
			idx_t child_index;
			if (!FindStructChild(element_type, field_path[0], child_index)) {
				failed = true;
				return;
			}
			expr = make_uniq<BoundReferenceExpression>(Identifier(field_path[0]), leaf_type, child_index);
			return;
		}
		ExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<Expression> &child) {
			FlattenInPlace(child, element_binding, element_type, failed);
		});
	}

	//===------------------------------------------------------------------===//
	// source resolution - the root-relative dotted path of the unnested list
	//===------------------------------------------------------------------===//
	bool ResolveSource(LogicalUnnest &unnest, string &result) {
		vector<PrenestPathEntry> path;
		if (!ResolveExpressionPath(unnest.expressions[0]->Cast<BoundUnnestExpression>().ChildMutable(), path)) {
			return false;
		}
		result = RenderPath(path);
		return true;
	}

	//! Resolve what an expression denotes, as a path relative to a scan's root column.
	//! `struct_extract(o, 'o_lineitems')` becomes c_orders -> element -> o_lineitems.
	bool ResolveExpressionPath(unique_ptr<Expression> &expr, vector<PrenestPathEntry> &result,
	                           optional_ptr<LogicalGet> *owner = nullptr) {
		ExtractChainReducer reducer;
		ColumnBinding binding;
		vector<string> prefix;
		LogicalType leaf_type;
		if (!reducer.Reduce(expr, binding, prefix, leaf_type)) {
			return false;
		}
		vector<PrenestPathEntry> path;
		for (auto &name : prefix) {
			path.push_back(PrenestPathEntry {false, name});
		}
		if (!ResolveBindingPath(binding, path, owner)) {
			return false;
		}
		result = std::move(path);
		return true;
	}

	//! Walk `binding` down to a scan column, prepending each step to `path`.
	bool ResolveBindingPath(ColumnBinding binding, vector<PrenestPathEntry> &path,
	                        optional_ptr<LogicalGet> *owner = nullptr) {
		ExtractChainReducer reducer;
		for (idx_t guard = 0; guard < MAX_RESOLVE_DEPTH; guard++) {
			auto defining = FindDefiningOperator(binding.table_index);
			if (!defining) {
				return false;
			}
			auto &op = *defining;
			if (op.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = op.Cast<LogicalGet>();
				auto &column_ids = get.GetColumnIds();
				if (binding.column_index >= column_ids.size() || !column_ids[binding.column_index].HasPrimaryIndex()) {
					return false;
				}
				auto root_index = column_ids[binding.column_index].GetPrimaryIndex();
				if (root_index >= get.names.size()) {
					return false;
				}
				path.insert(path.begin(), PrenestPathEntry {false, get.names[root_index].GetIdentifierName()});
				if (owner) {
					*owner = get;
				}
				return true;
			}
			optional_ptr<unique_ptr<Expression>> source;
			auto through_unnest = false;
			if (op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
				auto &proj = op.Cast<LogicalProjection>();
				if (binding.column_index >= proj.expressions.size()) {
					return false;
				}
				source = proj.expressions[binding.column_index];
			} else if (op.type == LogicalOperatorType::LOGICAL_UNNEST) {
				auto &other = op.Cast<LogicalUnnest>();
				if (binding.column_index >= other.expressions.size() ||
				    other.expressions[binding.column_index]->GetExpressionClass() != ExpressionClass::BOUND_UNNEST) {
					return false;
				}
				source = other.expressions[binding.column_index]->Cast<BoundUnnestExpression>().ChildMutable();
				through_unnest = true;
			} else {
				return false;
			}
			ColumnBinding next;
			vector<string> names;
			LogicalType next_leaf;
			if (!reducer.Reduce(*source, next, names, next_leaf)) {
				return false;
			}
			vector<PrenestPathEntry> new_path;
			for (auto &name : names) {
				new_path.push_back(PrenestPathEntry {false, name});
			}
			if (through_unnest) {
				new_path.push_back(PrenestPathEntry {true, string()});
			}
			for (auto &step : path) {
				new_path.push_back(step);
			}
			path = std::move(new_path);
			binding = next;
		}
		return false;
	}

	optional_ptr<LogicalOperator> FindDefiningOperator(TableIndex table_index) {
		auto entry = operators.find(table_index.index);
		if (entry == operators.end() || ambiguous.find(table_index.index) != ambiguous.end()) {
			return nullptr;
		}
		return entry->second;
	}

	void CollectOperators(LogicalOperator &op) {
		TableIndex table_index;
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_PROJECTION:
			table_index = op.Cast<LogicalProjection>().table_index;
			break;
		case LogicalOperatorType::LOGICAL_UNNEST:
			table_index = op.Cast<LogicalUnnest>().unnest_index;
			break;
		case LogicalOperatorType::LOGICAL_GET:
			table_index = op.Cast<LogicalGet>().table_index;
			break;
		default:
			break;
		}
		if (table_index.IsValid()) {
			auto entry = operators.find(table_index.index);
			if (entry == operators.end()) {
				operators.insert(make_pair(table_index.index, optional_ptr<LogicalOperator>(op)));
			} else {
				ambiguous.insert(table_index.index);
			}
		}
		for (auto &child : op.children) {
			CollectOperators(*child);
		}
	}

	//===------------------------------------------------------------------===//
	// Pass 2 - a comprehension that reached the scan becomes a PrenestFilterSpec
	//===------------------------------------------------------------------===//
	void AbsorbAtScan(unique_ptr<LogicalOperator> &op) {
		// Top-down, and each scan is handled once from the highest Filter above it: comprehensions
		// for different levels of the same scan end up in SEPARATE stacked Filters (one per
		// forming UNNEST), and the innermost-list choice has to see all of them at once.
		if (!Absorbed(op)) {
			for (auto &child : op->children) {
				AbsorbAtScan(child);
			}
		}
	}

	//! Collect the Filters that stand between `op` and a scan, passing through Projections and
	//! other Filters. Returns false when `op` does not head such a chain.
	bool CollectScanFilters(LogicalOperator &op, vector<LogicalOperator *> &filters, optional_ptr<LogicalGet> &get) {
		if (op.type != LogicalOperatorType::LOGICAL_FILTER || op.children.empty()) {
			return false;
		}
		auto cursor = &op;
		while (cursor->type == LogicalOperatorType::LOGICAL_FILTER ||
		       cursor->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			if (cursor->type == LogicalOperatorType::LOGICAL_FILTER) {
				filters.push_back(cursor);
			}
			if (cursor->children.empty()) {
				return false;
			}
			cursor = cursor->children[0].get();
		}
		// anything else in the way (in particular another UNNEST) means a different list level
		if (cursor->type != LogicalOperatorType::LOGICAL_GET) {
			return false;
		}
		get = cursor->Cast<LogicalGet>();
		return true;
	}

	//! One list's worth of extraction: the conditions to push, and the comprehensions they
	//! came from. Kept together so a group that is later rejected can be undone as a unit.
	struct PendingSpec {
		string source;
		PrenestFilterSpec spec;
		//! the per-level predicates behind spec.conditions, kept separately so they can be
		//! AND-combined once the group is known to be accepted
		vector<unique_ptr<Expression>> predicates;
		vector<pair<LogicalOperator *, idx_t>> consumed;
	};

	bool Absorbed(unique_ptr<LogicalOperator> &op) {
		vector<LogicalOperator *> filters;
		optional_ptr<LogicalGet> get_ptr;
		if (!CollectScanFilters(*op, filters, get_ptr) || !get_ptr->bind_data) {
			return false;
		}
		auto &get = *get_ptr;

		// Every comprehension standing above this scan, wherever in the Filter stack it sits.
		vector<pair<LogicalOperator *, idx_t>> candidates;
		for (auto *filter : filters) {
			for (idx_t i = 0; i < filter->expressions.size(); i++) {
				if (filter->expressions[i]->GetExpressionClass() == ExpressionClass::BOUND_COMPREHENSION) {
					candidates.push_back(make_pair(filter, i));
				}
			}
		}
		if (candidates.empty()) {
			return false;
		}

		// Group the candidates by the list they name. DataFusion groups by a fingerprint of the
		// parent element struct's field-name set (prenest_specs.rs, `fingerprint`), because a
		// flattened leaf predicate there carries only a bare column name and the list has to be
		// guessed back out of the file schema. We do not have that problem: `source` is the exact
		// root-relative path, resolved through the plan's own bindings and already scoped to this
		// scan. Keying on the path is a strict refinement of the fingerprint - it never merges two
		// lists that happen to share an element struct shape, and never mis-attributes a field
		// name that occurs in two structs.
		vector<string> group_order;
		unordered_map<string, vector<idx_t>> groups;
		for (idx_t i = 0; i < candidates.size(); i++) {
			auto &innermost =
			    candidates[i].first->expressions[candidates[i].second]->Cast<BoundComprehensionExpression>().Innermost();
			if (!innermost.predicate) {
				continue;
			}
			auto entry = groups.find(innermost.source);
			if (entry == groups.end()) {
				group_order.push_back(innermost.source);
				groups.insert(make_pair(innermost.source, vector<idx_t> {i}));
			} else {
				entry->second.push_back(i);
			}
		}

		// Decide first, move afterwards: nothing may be moved out of a Filter until the whole set
		// of specs is known to be accepted, or an early return would leave null entries behind.
		// Each group is judged on its own - an inexpressible or unsafe list costs only itself.
		vector<PendingSpec> pending;
		for (auto &source : group_order) {
			PendingSpec entry;
			entry.source = source;
			for (auto i : groups[source]) {
				auto &innermost = candidates[i]
				                      .first->expressions[candidates[i].second]
				                      ->Cast<BoundComprehensionExpression>()
				                      .Innermost();
				if (!IsPushablePredicate(*innermost.predicate)) {
					continue;
				}
				entry.consumed.push_back(candidates[i]);
				// A copy: the comprehension - and the plan holding it - is gone by the time a
				// reader runs.
				entry.predicates.push_back(innermost.predicate->Copy());
				if (innermost.guard) {
					entry.spec.guards.push_back(innermost.guard);
				}
			}
			if (entry.predicates.empty()) {
				continue;
			}
			// Per spec, not per scan: dropping elements of one list says nothing about whether
			// dropping elements of another is observable, so each target gets its own containment
			// check. A list that fails is simply left out; the rest still go.
			auto target_path = ParsePath(source);
			if (!SafeToTruncate(get, target_path)) {
				stats.refused_list_read_elsewhere++;
				continue;
			}
			entry.spec.list_path = source;
			entry.spec.list_name = LastSegment(source);
			entry.spec.predicate = CombineAnd(std::move(entry.predicates));
			pending.push_back(std::move(entry));
		}

		if (pending.empty()) {
			return false;
		}
		// NOTE: no name-collision guard here any more. The reader identifies a list by its full
		// path (PrenestFilterSpec::list_path), and two groups of one scan cannot share a path -
		// the grouping key IS the path. A path that is not unique WITHIN THE FILE (possible only
		// when a field name itself contains '.' or "[]", which makes the rendering ambiguous) is
		// refused by the reader, which counts the nodes a path matches and attaches nothing
		// unless there is exactly one. Both halves of the old guard are therefore covered where
		// the information actually is.

		vector<PrenestFilterSpec> specs;
		vector<pair<LogicalOperator *, idx_t>> consumed;
		for (auto &entry : pending) {
			specs.push_back(std::move(entry.spec));
			for (auto &c : entry.consumed) {
				consumed.push_back(c);
			}
		}
		if (!get.bind_data || !get.bind_data.write().TrySetPrenestFilter(specs)) {
			return false;
		}
		// Only now are the readers asked to apply these predicates, so only now may the Filters
		// that still hold them skip them (while no reader reports a fallback).
		for (auto &spec : specs) {
			for (auto &guard : spec.guards) {
				guard->armed = true;
				stats.guards_armed++;
			}
		}
		stats.absorbed_at_scan++;
		stats.specs_pushed += specs.size();
		// taking the consumed ones out keeps the roll-up from also claiming them, so the plan
		// reports where each comprehension actually ended up
		for (auto *filter : filters) {
			vector<unique_ptr<Expression>> kept;
			for (idx_t i = 0; i < filter->expressions.size(); i++) {
				auto is_consumed = false;
				for (auto &entry : consumed) {
					if (entry.first == filter && entry.second == i) {
						is_consumed = true;
						break;
					}
				}
				if (!is_consumed) {
					kept.push_back(std::move(filter->expressions[i]));
				}
			}
			filter->expressions = std::move(kept);
		}
		DropEmptyFilters(op);
		return true;
	}

	//! Remove Filters we emptied, anywhere in the chain we just processed.
	static void DropEmptyFilters(unique_ptr<LogicalOperator> &op) {
		if (!op->children.empty()) {
			DropEmptyFilters(op->children[0]);
		}
		if (op->type == LogicalOperatorType::LOGICAL_FILTER && op->expressions.empty() && !op->children.empty()) {
			op = std::move(op->children[0]);
		}
	}

	//! AND the per-level predicates of one group into the single expression the reader runs.
	static unique_ptr<Expression> CombineAnd(vector<unique_ptr<Expression>> predicates) {
		if (predicates.empty()) {
			return nullptr;
		}
		// returns a lone predicate as is
		return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(predicates));
	}

	//! Dropping elements changes the list itself, so every value that CONTAINS that list
	//! changes too. The safe condition is therefore about paths, not about how often a
	//! binding is named: no expression may read a value whose path is the target list or an
	//! ancestor of it, unless that read is an UNNEST iterating it.
	//!
	//!   o                        -> c_orders.element        ancestor of the list  -> refuse
	//!   o.o_lineitems            -> the list itself         -> only an UNNEST may read it
	//!   o.o_orderpriority        -> c_orders.element.o_orderpriority   disjoint -> allow
	//!   l / l.l_quantity         -> below the list          -> allow, that is the point
	//!
	//! Reads deeper than the list are fine: they see exactly the elements that survive.
	bool SafeToTruncate(LogicalGet &get, const vector<PrenestPathEntry> &target) {
		ContainerReadScanner scanner(*this, get, target);
		scanner.VisitOperator(*root);
		if (scanner.illegal > 0) {
			return false;
		}
		// The plan's own output is read by whoever ran the query, and no expression in the
		// plan reads it, so it has to be checked separately - otherwise a query that simply
		// selects the enclosing value would see the truncation. Ask the operator that really
		// produces the result, not a statement wrapper above it (see IsStatementWrapper).
		auto &producer = ResultProducer(*root);
		auto result_bindings = producer.GetColumnBindings();
		if (result_bindings.size() != producer.types.size()) {
			// the two are supposed to line up; if they do not we cannot tell what any output
			// column holds, and guessing is what this whole function exists to avoid
			return false;
		}
		for (idx_t i = 0; i < result_bindings.size(); i++) {
			vector<PrenestPathEntry> path;
			optional_ptr<LogicalGet> owner;
			if (ResolveBindingPath(result_bindings[i], path, &owner)) {
				if (owner.get() == &get && IsAncestorOrSame(path, target)) {
					return false;
				}
				continue;
			}
			// An output we could not trace. Same reasoning as in ContainerReadScanner::Scan:
			// only safe when no list can be hiding in it.
			if (CanContainList(producer.types[i])) {
				return false;
			}
		}
		// Each level of the chain must be iterated exactly once. Two UNNESTs over the same
		// list would both see the truncation, but only one of them carries the predicate.
		for (auto &entry : scanner.iterated) {
			if (entry.second != 1) {
				return false;
			}
		}
		// the list itself has to be iterated, otherwise nothing would apply the predicate
		return scanner.iterated.find(RenderPath(target)) != scanner.iterated.end();
	}

	//! true when `candidate` is the same path as `target` or an ancestor of it
	static bool IsAncestorOrSame(const vector<PrenestPathEntry> &candidate,
	                             const vector<PrenestPathEntry> &target) {
		if (candidate.size() > target.size()) {
			return false;
		}
		for (idx_t i = 0; i < candidate.size(); i++) {
			if (candidate[i].element != target[i].element) {
				return false;
			}
			if (!candidate[i].element && !StringUtil::CIEquals(candidate[i].name, target[i].name)) {
				return false;
			}
		}
		return true;
	}

	//! Finds every read of the target list or of a value containing it, and separates the
	//! UNNESTs that iterate it from everything else.
	class ContainerReadScanner : public LogicalOperatorVisitor {
	public:
		ContainerReadScanner(PrenestFilterExtractor &owner_p, LogicalGet &get_p,
		                     const vector<PrenestPathEntry> &target_p)
		    : owner(owner_p), get(get_p), target(target_p) {
		}
		idx_t illegal = 0;
		unordered_map<string, idx_t> iterated;

		void VisitOperator(LogicalOperator &op) override {
			// NOTE: children first, then this operator's own expressions - the base class
			// visits in that order, so the flag has to be set after the recursion or the
			// deepest child would leave its own value behind.
			VisitOperatorChildren(op);
			// A Projection expression that is exactly an access path does not consume the
			// value, it re-exports it under a new binding - and ResolveExpressionPath already
			// resolves through projections, so whoever really reads it is counted at its own
			// site. Counting the forward too would reject every chain that passes through a
			// projection, which is every nested UNNEST.
			forwarding = op.type == LogicalOperatorType::LOGICAL_PROJECTION;
			VisitOperatorExpressions(op);
			forwarding = false;
		}

	protected:
		void VisitExpression(unique_ptr<Expression> *expression) override {
			if (forwarding) {
				vector<PrenestPathEntry> path;
				optional_ptr<LogicalGet> path_owner;
				if (owner.ResolveExpressionPath(*expression, path, &path_owner)) {
					return;
				}
			}
			Scan(*expression);
		}

	private:
		void Scan(unique_ptr<Expression> &expr) {
			if (expr->GetExpressionClass() == ExpressionClass::BOUND_UNNEST) {
				// an UNNEST reads the list in order to iterate it - that is the one read the
				// truncation is meant for
				auto &child = expr->Cast<BoundUnnestExpression>().ChildMutable();
				vector<PrenestPathEntry> path;
				optional_ptr<LogicalGet> path_owner;
				if (owner.ResolveExpressionPath(child, path, &path_owner) && path_owner.get() == &get &&
				    IsAncestorOrSame(path, target)) {
					iterated[RenderPath(path)]++;
					return;
				}
				Scan(child);
				return;
			}
			vector<PrenestPathEntry> path;
			optional_ptr<LogicalGet> path_owner;
			if (owner.ResolveExpressionPath(expr, path, &path_owner)) {
				// a whole access path: judge it here rather than descending into the
				// struct_extract chain that spells it out
				if (path_owner.get() == &get && IsAncestorOrSame(path, target)) {
					illegal++;
				}
				return;
			}
			// The path could not be traced. ResolveBindingPath only walks GET, PROJECTION and
			// UNNEST, so any other operator that re-binds a value - a set operation, a
			// materialized or recursive CTE reference, a delim get - ends the walk, and every
			// check that depends on it goes silent. A column reference we cannot trace is a
			// value of unknown origin: if a list can be hiding in it, we cannot rule out that
			// it is this one. Refusing costs a pushdown; allowing costs the answer.
			if (expr->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
			    CanContainList(expr->GetReturnType())) {
				illegal++;
				return;
			}
			ExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<Expression> &child) { Scan(child); });
		}

		PrenestFilterExtractor &owner;
		//! Paths are only comparable within one scan: two independent scans of the same file
		//! render the same path but are different lists.
		LogicalGet &get;
		const vector<PrenestPathEntry> &target;
		bool forwarding = false;
	};

	//===------------------------------------------------------------------===//
	// Pass 3 - roll the remaining comprehensions up into the nearest UNNEST above
	//===------------------------------------------------------------------===//
	void RollUp(unique_ptr<LogicalOperator> &op) {
		for (auto &child : op->children) {
			RollUp(child);
		}
		if (op->type != LogicalOperatorType::LOGICAL_UNNEST || op->children.empty()) {
			return;
		}
		auto &unnest = op->Cast<LogicalUnnest>();
		if (unnest.expressions.size() != 1) {
			return;
		}
		ExtractFrom(unnest, unnest.children[0]);
	}

	//! Walk down through Projections to the immediate Filter, stopping at anything else
	//! (another UNNEST or a scan) - the bottom-up order handles those separately.
	void ExtractFrom(LogicalUnnest &unnest, unique_ptr<LogicalOperator> &op) {
		if (op->type == LogicalOperatorType::LOGICAL_PROJECTION && !op->children.empty()) {
			ExtractFrom(unnest, op->children[0]);
			return;
		}
		if (op->type != LogicalOperatorType::LOGICAL_FILTER) {
			return;
		}
		vector<unique_ptr<Expression>> remaining;
		for (auto &expr : op->expressions) {
			if (expr->GetExpressionClass() != ExpressionClass::BOUND_COMPREHENSION) {
				remaining.push_back(std::move(expr));
				continue;
			}
			// The host UNNEST IS the binder for this level, so that layer is implicit and gets
			// stripped. A Filter level leaves its bare per-element predicate behind; a Recurse
			// level leaves its self predicate (if it has one) plus the inner comprehension,
			// which is now one level shallower and names a deeper list.
			auto &comprehension = expr->Cast<BoundComprehensionExpression>();
			if (comprehension.predicate) {
				unnest.filters.push_back(std::move(comprehension.predicate));
				stats.rolled_up++;
			}
			if (comprehension.inner) {
				unnest.filters.push_back(std::move(comprehension.inner));
				stats.rolled_up++;
			}
		}
		op->expressions = std::move(remaining);
		if (op->expressions.empty()) {
			op = std::move(op->children[0]);
		}
	}

	//===------------------------------------------------------------------===//
	// Pass 4 - nothing evaluates a comprehension, so none may survive
	//
	// Dropping one costs an optimization and never an answer, because Classify does not remove
	// the predicate it formed the comprehension from - see the comment at "The binder itself is
	// deliberately NOT removed from the Filter above". The rows are still filtered up there,
	// just later. That is also why this only has to sweep Filters: comprehensions are created
	// into a LogicalFilter and moved out to LogicalUnnest::filters, nowhere else.
	//===------------------------------------------------------------------===//
	void StripLeftovers(unique_ptr<LogicalOperator> &op) {
		for (auto &child : op->children) {
			StripLeftovers(child);
		}
		if (op->type != LogicalOperatorType::LOGICAL_FILTER) {
			return;
		}
		vector<unique_ptr<Expression>> remaining;
		for (auto &expr : op->expressions) {
			if (expr->GetExpressionClass() == ExpressionClass::BOUND_COMPREHENSION) {
				stats.dropped++;
				continue;
			}
			remaining.push_back(std::move(expr));
		}
		op->expressions = std::move(remaining);
		if (op->expressions.empty() && !op->children.empty()) {
			op = std::move(op->children[0]);
		}
	}

	//===------------------------------------------------------------------===//
	// Pass 5 - a guard whose comprehension did not become a spec can never hold; give its
	// Filter back the plain predicate
	//===------------------------------------------------------------------===//
	static void UnwrapUnarmedGuards(LogicalOperator &op) {
		for (auto &child : op.children) {
			UnwrapUnarmedGuards(*child);
		}
		if (op.type != LogicalOperatorType::LOGICAL_FILTER) {
			return;
		}
		for (auto &expr : op.expressions) {
			auto guard = PrenestGuardExpression::Match(*expr);
			if (guard && !guard->armed) {
				expr = PrenestGuardExpression::Unwrap(std::move(expr));
			}
		}
	}

private:
	static constexpr idx_t MAX_RESOLVE_DEPTH = 64;

	ClientContext &context;
	bool guard_enabled;
	optional_ptr<LogicalOperator> root;
	unordered_map<idx_t, optional_ptr<LogicalOperator>> operators;
	unordered_set<idx_t> ambiguous;
	PrenestPushdownStats stats;
};

} // namespace

PrenestPushdownTotals &PrenestPushdownTotals::GetTotals() {
	static PrenestPushdownTotals totals;
	return totals;
}

void PrenestPushdownTotals::Add(const PrenestPushdownStats &run) {
	comprehensions_formed += run.comprehensions_formed;
	binders_not_formable += run.binders_not_formable;
	passthroughs += run.passthroughs;
	levels_lifted += run.levels_lifted;
	absorbed_at_scan += run.absorbed_at_scan;
	specs_pushed += run.specs_pushed;
	rolled_up += run.rolled_up;
	refused_list_read_elsewhere += run.refused_list_read_elsewhere;
	dropped += run.dropped;
	guards_armed += run.guards_armed;
}

void PrenestPushdownTotals::Reset() {
	comprehensions_formed = 0;
	binders_not_formable = 0;
	passthroughs = 0;
	levels_lifted = 0;
	absorbed_at_scan = 0;
	specs_pushed = 0;
	rolled_up = 0;
	refused_list_read_elsewhere = 0;
	dropped = 0;
	guards_armed = 0;
}

idx_t PrenestPushdownTotals::Get(const string &name) const {
	if (name == "comprehensions_formed") {
		return comprehensions_formed.load();
	}
	if (name == "binders_not_formable") {
		return binders_not_formable.load();
	}
	if (name == "passthroughs") {
		return passthroughs.load();
	}
	if (name == "levels_lifted") {
		return levels_lifted.load();
	}
	if (name == "absorbed_at_scan") {
		return absorbed_at_scan.load();
	}
	if (name == "specs_pushed") {
		return specs_pushed.load();
	}
	if (name == "rolled_up") {
		return rolled_up.load();
	}
	if (name == "refused_list_read_elsewhere") {
		return refused_list_read_elsewhere.load();
	}
	if (name == "dropped") {
		return dropped.load();
	}
	if (name == "guards_armed") {
		return guards_armed.load();
	}
	throw InvalidInputException("unknown prenest optimizer counter \"%s\"", name);
}

void PrenestFilterPushdown::Optimize(unique_ptr<LogicalOperator> &plan) {
	Value enabled;
	if (!context.TryGetCurrentSetting("parquet_prenest_auto", enabled)) {
		// the setting only exists once the parquet extension is loaded
		return;
	}
	if (enabled.IsNull() || !BooleanValue::Get(enabled)) {
		return;
	}
	Value guard_setting;
	bool guard_enabled = context.TryGetCurrentSetting("parquet_prenest_guard", guard_setting) &&
	                     !guard_setting.IsNull() && BooleanValue::Get(guard_setting);
	PrenestFilterExtractor extractor(context, guard_enabled);
	PrenestPushdownTotals::GetTotals().Add(extractor.Run(plan));
}

} // namespace duckdb
