#include "duckdb/parser/expression/lambda_expression.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/common/types/hash.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/parser/constraints/check_constraint.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/storage/storage_manager.hpp"

namespace duckdb {

LambdaExpression::LambdaExpression() : ParsedExpression(ExpressionType::LAMBDA, ExpressionClass::LAMBDA) {
}

LambdaExpression::LambdaExpression(vector<string> named_parameters_p, unique_ptr<ParsedExpression> expr)
    : ParsedExpression(ExpressionType::LAMBDA, ExpressionClass::LAMBDA), syntax_type(LambdaSyntaxType::LAMBDA_KEYWORD),
      expr(std::move(expr)) {
	if (named_parameters_p.size() == 1) {
		lhs = make_uniq<ColumnRefExpression>(Identifier(named_parameters_p.back()));
		return;
	}
	// Create a dummy row function and insert the children.
	vector<unique_ptr<ParsedExpression>> children;
	for (const auto &name : named_parameters_p) {
		auto child = make_uniq<ColumnRefExpression>(Identifier(name));
		children.push_back(std::move(child));
	}
	lhs = make_uniq<FunctionExpression>("row", std::move(children));
}

LambdaExpression::LambdaExpression(unique_ptr<ParsedExpression> lhs, unique_ptr<ParsedExpression> expr)
    : ParsedExpression(ExpressionType::LAMBDA, ExpressionClass::LAMBDA), syntax_type(LambdaSyntaxType::SINGLE_ARROW),
      lhs(std::move(lhs)), expr(std::move(expr)) {
}

vector<reference<const ParsedExpression>> LambdaExpression::ExtractColumnRefExpressions(string &error_message) const {
	// we return an error message because we can't throw a binder exception here,
	// since we can't distinguish between a lambda function and the JSON operator yet
	vector<reference<const ParsedExpression>> column_refs;

	if (Left().GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		// single column reference
		column_refs.emplace_back(Left());
		return column_refs;
	}

	if (Left().GetExpressionClass() == ExpressionClass::FUNCTION) {
		// list of column references
		auto &func_expr = Left().Cast<FunctionExpression>();
		if (func_expr.FunctionName() != "row") {
			error_message = InvalidParametersErrorMessage();
			return column_refs;
		}

		for (auto &child : func_expr.GetArguments()) {
			if (child.GetExpression().GetExpressionClass() != ExpressionClass::COLUMN_REF) {
				error_message = InvalidParametersErrorMessage();
				return column_refs;
			}
			column_refs.emplace_back(child.GetExpression());
		}
	}

	if (column_refs.empty()) {
		error_message = InvalidParametersErrorMessage();
	}
	return column_refs;
}

string LambdaExpression::InvalidParametersErrorMessage() {
	// FIXME: remove this once we only support the new lambda syntax.
	return "Invalid lambda parameters! Parameters must be unqualified comma-separated names like x or (x, y).";
}

bool LambdaExpression::IsLambdaParameter(const vector<identifier_set_t> &lambda_params,
                                         const Identifier &parameter_name) {
	for (const auto &level : lambda_params) {
		if (level.find(parameter_name) != level.end()) {
			return true;
		}
	}
	return false;
}

static bool IsDoubleArrow(const ParsedExpression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::FUNCTION) {
		return false;
	}
	auto &function = expr.Cast<FunctionExpression>();
	return function.IsOperator() && function.FunctionName() == "->>" && function.GetArguments().size() == 2;
}

//! Whether left ->> right fails or gives NULL for every row, left is then the key or index of an arrow chain
static bool IsArrowChainOperand(const ParsedExpression &left, const ParsedExpression &right) {
	if (left.GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	auto &key = left.Cast<ConstantExpression>().GetLiteral();
	int64_t index;
	if (key.kind != LiteralKind::STRING) {
		// ->> does not bind with an integer literal at its left, a larger number is a JSON scalar
		return key.TryGetInt64(index);
	}
	if (!StringUtil::ValidateJSON(key.text.c_str(), key.text.size()).empty()) {
		return true;
	}
	auto first = key.text[key.text.find_first_not_of(" \t\n\r")];
	if (first == '{' || first == '[' || right.GetExpressionClass() != ExpressionClass::CONSTANT) {
		return false;
	}
	// a JSON scalar has no members, a path in the syntax of JSON can give the scalar itself or a list
	auto &path = right.Cast<ConstantExpression>().GetLiteral();
	if (path.kind != LiteralKind::STRING) {
		return path.TryGetInt64(index);
	}
	return !path.text.empty() && path.text[0] != '$' && path.text[0] != '/';
}

//! Whether right is b ->> c with a b that the ->> gets no value from
static bool IsStoredChainOperand(const ParsedExpression &right) {
	if (!IsDoubleArrow(right)) {
		return false;
	}
	reference<const ParsedExpression> operand = right;
	optional_ptr<const ParsedExpression> path;
	while (IsDoubleArrow(operand.get())) {
		auto &arguments = operand.get().Cast<FunctionExpression>().GetArguments();
		path = arguments[1].GetExpression();
		operand = arguments[0].GetExpression();
	}
	return IsArrowChainOperand(operand.get(), *path);
}

unique_ptr<ParsedExpression> LambdaExpression::RestoreStoredChain() const {
	D_ASSERT(stored_chain);
	auto chain = Right().Copy();
	reference<unique_ptr<ParsedExpression>> operand = chain;
	while (IsDoubleArrow(*operand.get())) {
		operand = operand.get()->Cast<FunctionExpression>().GetArgumentsMutable()[0].GetExpressionMutable();
	}
	operand.get() = make_uniq<LambdaExpression>(Left().Copy(), std::move(operand.get()));
	return chain;
}

void LambdaExpression::MarkStoredChains(ParsedExpression &root) {
	// a work list instead of recursion, the expression tree is user data
	vector<reference<ParsedExpression>> work;
	work.emplace_back(root);
	while (!work.empty()) {
		auto &current = work.back().get();
		work.pop_back();
		if (current.GetExpressionClass() == ExpressionClass::LAMBDA) {
			auto &arrow = current.Cast<LambdaExpression>();
			arrow.stored_chain = arrow.syntax_type != LambdaSyntaxType::LAMBDA_KEYWORD && arrow.expr &&
			                     IsStoredChainOperand(*arrow.expr);
		} else if (current.GetExpressionClass() == ExpressionClass::SUBQUERY) {
			auto &subquery = current.Cast<SubqueryExpression>().SubqueryMutable();
			if (subquery && subquery->node) {
				MarkStoredChains(*subquery->node);
			}
		}
		ParsedExpressionIterator::EnumerateChildren(current,
		                                            [&](ParsedExpression &child) { work.emplace_back(child); });
	}
}

void LambdaExpression::MarkStoredChains(QueryNode &node) {
	ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
	    node, [](unique_ptr<ParsedExpression> &child) { MarkStoredChains(*child); });
}

void LambdaExpression::MarkStoredChains(ParseInfo &info) {
	auto mark_default = [](ColumnDefinition &column) {
		if (column.HasDefaultValue()) {
			MarkStoredChains(column.DefaultValueMutable());
		}
	};
	if (info.info_type == ParseInfoType::ALTER_INFO) {
		auto &alter = info.Cast<AlterInfo>();
		if (alter.type != AlterType::ALTER_TABLE) {
			return;
		}
		auto &alter_table = alter.Cast<AlterTableInfo>();
		optional_ptr<ParsedExpression> expression;
		switch (alter_table.alter_table_type) {
		case AlterTableType::SET_DEFAULT:
			expression = alter_table.Cast<SetDefaultInfo>().expression.get();
			break;
		case AlterTableType::ALTER_COLUMN_TYPE:
			expression = alter_table.Cast<ChangeColumnTypeInfo>().expression.get();
			break;
		case AlterTableType::ADD_COLUMN:
			mark_default(alter_table.Cast<AddColumnInfo>().new_column);
			break;
		case AlterTableType::ADD_FIELD:
			mark_default(alter_table.Cast<AddFieldInfo>().new_field);
			break;
		default:
			break;
		}
		if (expression) {
			MarkStoredChains(*expression);
		}
		return;
	}
	if (info.info_type != ParseInfoType::CREATE_INFO) {
		return;
	}
	auto &create = info.Cast<CreateInfo>();
	switch (create.type) {
	case CatalogType::VIEW_ENTRY: {
		auto &query = create.Cast<CreateViewInfo>().query;
		if (query && query->node) {
			MarkStoredChains(*query->node);
		}
		break;
	}
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
		for (auto &macro : create.Cast<CreateMacroInfo>().macros) {
			if (!macro) {
				continue;
			}
			if (macro->type == MacroType::SCALAR_MACRO) {
				auto &body = macro->Cast<ScalarMacroFunction>().expression;
				if (body) {
					MarkStoredChains(*body);
				}
			} else {
				auto &body = macro->Cast<TableMacroFunction>().query_node;
				if (body) {
					MarkStoredChains(*body);
				}
			}
		}
		break;
	case CatalogType::TABLE_ENTRY: {
		auto &table = create.Cast<CreateTableInfo>();
		for (auto &column : table.columns.Logical()) {
			mark_default(table.columns.GetColumnMutable(column.Logical()));
		}
		for (auto &constraint : table.constraints) {
			if (constraint && constraint->type == ConstraintType::CHECK &&
			    constraint->Cast<CheckConstraint>().expression) {
				MarkStoredChains(*constraint->Cast<CheckConstraint>().expression);
			}
		}
		break;
	}
	default:
		break;
	}
}

void LambdaExpression::FinalizeDeserialization(Deserializer &deserializer) {
	if (syntax_type != LambdaSyntaxType::SINGLE_ARROW) {
		return;
	}
	// arrow lambdas stored before v2.0.0 keep binding, like those stored before v1.3.0
	auto catalog = deserializer.TryGet<Catalog>();
	if (!catalog) {
		return;
	}
	auto &attached = catalog->GetAttached();
	if (!attached.HasStorageManager()) {
		return;
	}
	auto &storage_manager = attached.GetStorageManager();
	if (storage_manager.HasStorageVersion() && storage_manager.GetStorageVersion() < StorageVersion::V2_0_0) {
		syntax_type = LambdaSyntaxType::SINGLE_ARROW_STORAGE;
	}
}

string LambdaExpression::ToString() const {
	if (GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD) {
		return "(" + Left().ToString() + " -> " + Right().ToString() + ")";
	}

	string str = "";
	auto column_refs = ExtractColumnRefExpressions(str);

	str = "(lambda ";
	for (idx_t i = 0; i < column_refs.size(); i++) {
		auto &column_ref = column_refs[i].get();
		auto &cast_column_ref = column_ref.Cast<ColumnRefExpression>();

		if (i == column_refs.size() - 1) {
			str += cast_column_ref.ToString();
			continue;
		}
		str += cast_column_ref.ToString() + ", ";
	}
	return str + ": " + Right().ToString() + ")";
}

} // namespace duckdb
