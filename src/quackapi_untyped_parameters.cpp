#include "quackapi_untyped_parameters.hpp"

#include "duckdb/main/config.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/bound_parameter_map.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/planner_extension.hpp"

namespace duckdb {

namespace {

//! Counts the places where a plan uses its parameters. False as soon as one of them has no type.
bool CountTypedUses(const Expression &expression, idx_t &uses) {
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_PARAMETER) {
		uses++;
		return expression.GetReturnType().id() != LogicalTypeId::UNKNOWN;
	}
	bool typed = true;
	ExpressionIterator::EnumerateChildren(
	    expression, [&](const Expression &child) { typed = typed && CountTypedUses(child, uses); });
	return typed;
}

bool CountTypedUses(const LogicalOperator &plan, idx_t &uses) {
	bool typed = true;
	LogicalOperatorVisitor::EnumerateExpressions(
	    plan, [&](const unique_ptr<Expression> *expression) { typed = typed && CountTypedUses(**expression, uses); });
	for (auto &child : plan.children) {
		typed = typed && CountTypedUses(*child, uses);
	}
	return typed;
}

//! Runs after every bind on every connection. Only a statement prepared without values has parameters here: with
//! values they are constants.
void PlanAgainWithValues(PlannerExtensionInput &input, BoundStatement &statement) {
	auto parameters = input.binder.GetParameters();
	if (!parameters || parameters->GetParameters().empty() || !statement.plan) {
		return;
	}
	idx_t uses = 0;
	bool typed = CountTypedUses(*statement.plan, uses);
	// Every use holds on to the parameter's data, so a use that the walk did not see is noticed too.
	idx_t holders = 0;
	for (auto &entry : parameters->GetParameters()) {
		holders += NumericCast<idx_t>(entry.second.use_count()) - 1;
	}
	if (!typed || uses < holders) {
		input.binder.SetAlwaysRequireRebind();
	}
}

} // namespace

void RegisterQuackapiUntypedParameters(DatabaseInstance &db) {
	PlannerExtension extension;
	extension.post_bind_function = PlanAgainWithValues;
	PlannerExtension::Register(DBConfig::GetConfig(db), std::move(extension));
}

} // namespace duckdb
