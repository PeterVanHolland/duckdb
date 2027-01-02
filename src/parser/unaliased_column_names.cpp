#include "duckdb/parser/unaliased_column_names.hpp"

#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/pivotref.hpp"

namespace duckdb {

static void AddReferencedNames(QueryNode &query, ColumnNameSet &result);

static void AddReferencedNames(const ParsedExpression &expr, ColumnNameSet &result) {
	if (expr.GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		auto &column_names = expr.Cast<ColumnRefExpression>().ColumnNames();
		result.names.insert(column_names[0]);
		if (column_names.size() == 2 && column_names[0] == "alias") {
			// "alias.name" can be an alias of the select list
			result.names.insert(column_names[1]);
		}
	} else if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		// "name.abs()" can be abs(name)
		auto &path = expr.Cast<FunctionExpression>().GetQualifiedName().Path();
		for (idx_t i = 0; i + 1 < path.size(); i++) {
			if (!path[i].empty()) {
				result.names.insert(path[i]);
			}
		}
		if (path.back() == "query") {
			// its text can use any name
			result.has_every_name = true;
		}
	} else if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		AddReferencedNames(*expr.Cast<SubqueryExpression>().Subquery()->node, result);
	}
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { AddReferencedNames(child, result); });
}

static void AddReferencedNames(MacroFunction &macro, ColumnNameSet &result) {
	if (macro.type == MacroType::SCALAR_MACRO) {
		AddReferencedNames(*macro.Cast<ScalarMacroFunction>().expression, result);
	} else {
		AddReferencedNames(*macro.Cast<TableMacroFunction>().query_node, result);
	}
}

static bool HasTableCalledAlias(const TableRef &ref) {
	if (ref.type == TableReferenceType::JOIN) {
		auto &join = ref.Cast<JoinRef>();
		return HasTableCalledAlias(*join.left) || HasTableCalledAlias(*join.right);
	}
	if (ref.type == TableReferenceType::BASE_TABLE && ref.alias.empty()) {
		return ref.Cast<BaseTableRef>().Table() == "alias";
	}
	return ref.alias == "alias";
}

//! Visits the stars inside of COLUMNS as well
static void VisitStars(const ParsedExpression &expr, const std::function<void(const StarExpression &star)> &callback) {
	if (expr.GetExpressionClass() == ExpressionClass::STAR) {
		callback(expr.Cast<StarExpression>());
	}
	ParsedExpressionIterator::EnumerateChildren(expr,
	                                            [&](const ParsedExpression &child) { VisitStars(child, callback); });
}

//! A star over a table called "alias" stands for "alias.name", which can be an alias of the select list
static void AddStarNames(QueryNode &node, ColumnNameSet &result) {
	bool has_table = false;
	if (node.type == QueryNodeType::SELECT_NODE) {
		auto &select_node = node.Cast<SelectNode>();
		has_table = select_node.from_table && HasTableCalledAlias(*select_node.from_table);
		ParsedExpressionIterator::EnumerateSelectNodeExpressions(select_node, [&](unique_ptr<ParsedExpression> &expr) {
			VisitStars(*expr, [&](const StarExpression &star) {
				if (!has_table && star.RelationName() == "alias") {
					// the alias comes before the table of an outer query
					result.has_every_name = true;
				}
			});
		});
	}
	ParsedExpressionIterator::EnumerateOrderTargets(node, [&](const ParsedExpression &target) {
		VisitStars(target, [&](const StarExpression &star) {
			if (star.RelationName() == "alias" || (has_table && !star.RelationName().IsSet())) {
				result.has_every_name = true;
			}
		});
	});
}

static void AddReferencedNames(QueryNode &query, ColumnNameSet &result) {
	ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
	    query, [&](unique_ptr<ParsedExpression> &expr) { AddReferencedNames(*expr, result); }, [](TableRef &) {},
	    [&](QueryNode &node) {
		    AddStarNames(node, result);
		    for (auto &macro : node.cte_map.macros) {
			    for (auto &function : macro.functions) {
				    AddReferencedNames(*function, result);
			    }
		    }
	    });
}

ReferencedColumnNames::ReferencedColumnNames(optional_ptr<QueryNode> query_p, ColumnNameSet names_p)
    : query(query_p), names(std::move(names_p)) {
}

bool ReferencedColumnNames::Contains(const Identifier &name) {
	if (query) {
		AddReferencedNames(*query, names);
		query = nullptr;
	}
	return names.has_every_name || names.names.count(name) > 0;
}

UnaliasedColumnNames::UnaliasedColumnNames(QueryNode &query) {
	Add(query);
}

UnaliasedColumnNames::UnaliasedColumnNames(optional_ptr<SQLStatement> statement) {
	if (!statement) {
		return;
	}
	switch (statement->type) {
	case StatementType::SELECT_STATEMENT:
		Add(*statement->Cast<SelectStatement>().node);
		break;
	case StatementType::INSERT_STATEMENT:
		Add(*statement->Cast<InsertStatement>().node);
		break;
	case StatementType::DELETE_STATEMENT:
		Add(*statement->Cast<DeleteStatement>().node);
		break;
	case StatementType::UPDATE_STATEMENT:
		Add(*statement->Cast<UpdateStatement>().node);
		break;
	case StatementType::MERGE_INTO_STATEMENT:
		Add(*statement->Cast<MergeIntoStatement>().node);
		break;
	case StatementType::CREATE_STATEMENT: {
		auto &info = *statement->Cast<CreateStatement>().info;
		optional_ptr<SQLStatement> query;
		if (info.type == CatalogType::TABLE_ENTRY) {
			query = info.Cast<CreateTableInfo>().query.get();
		} else if (info.type == CatalogType::VIEW_ENTRY) {
			query = info.Cast<CreateViewInfo>().query.get();
		} else if (info.type == CatalogType::TYPE_ENTRY) {
			query = info.Cast<CreateTypeInfo>().query.get();
		} else if (info.type == CatalogType::MACRO_ENTRY || info.type == CatalogType::TABLE_MACRO_ENTRY) {
			for (auto &macro : info.Cast<CreateMacroInfo>().macros) {
				Add(*macro);
			}
		}
		if (query && query->type == StatementType::SELECT_STATEMENT) {
			Add(*query->Cast<SelectStatement>().node);
		}
		break;
	}
	default:
		break;
	}
}

void UnaliasedColumnNames::AddColumn(ParsedExpression &column, optional_ptr<QueryNode> query) {
	if (!column.HasAlias()) {
		columns.push_back({column, column.GetName(), query});
	}
}

void UnaliasedColumnNames::Add(ParsedExpression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::SUBQUERY) {
		Add(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node, false);
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { Add(child); });
}

void UnaliasedColumnNames::Add(MacroFunction &macro) {
	const auto first_column = columns.size();
	if (macro.type == MacroType::SCALAR_MACRO) {
		Add(*macro.Cast<ScalarMacroFunction>().expression);
	} else if (macro.type == MacroType::TABLE_MACRO) {
		Add(*macro.Cast<TableMacroFunction>().query_node);
	}
	for (idx_t i = first_column; i < columns.size(); i++) {
		auto &column = columns[i];
		ColumnNameSet referenced;
		AddReferencedNames(column.expression.get(), referenced);
		for (auto &parameter : macro.parameters) {
			auto &name = parameter->Cast<ColumnRefExpression>().GetColumnName();
			column.has_parameter = column.has_parameter || referenced.names.count(name) > 0;
		}
	}
}

void UnaliasedColumnNames::Add(QueryNode &query, bool returns_names) {
	ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
	    query, [&](unique_ptr<ParsedExpression> &expr) { Add(*expr); },
	    [&](TableRef &ref) {
		    if (ref.type != TableReferenceType::PIVOT || ref.Cast<PivotRef>().aggregates.size() <= 1) {
			    // the columns of a PIVOT with one aggregate are named after the values
			    return;
		    }
		    for (auto &aggregate : ref.Cast<PivotRef>().aggregates) {
			    AddColumn(*aggregate, nullptr);
		    }
	    },
	    [&](QueryNode &node) {
		    // RETURNING names its columns after the bound expressions
		    if (node.type == QueryNodeType::SELECT_NODE && (returns_names || &node != &query)) {
			    for (auto &column : node.Cast<SelectNode>().select_list) {
				    AddColumn(*column, node);
			    }
		    }
		    for (auto &macro : node.cte_map.macros) {
			    for (auto &function : macro.functions) {
				    Add(*function);
				    AddReferencedNames(*function, macro_names);
			    }
		    }
	    });
}

namespace {
//! What COLUMNS means for the name of an expression
enum class ColumnsUse : uint8_t {
	NONE,
	//! In the filter of an aggregate, as *COLUMNS or with a REPLACE list, which are expanded in the text
	EXPANDED_WITHIN,
	//! The expression returns a column for every column that COLUMNS stands for, with the name of that column
	NAMES_COLUMNS
};
} // namespace

static ColumnsUse GetColumnsUse(const ParsedExpression &expr) {
	if (expr.GetExpressionType() == ExpressionType::OPERATOR_UNPACK) {
		return ColumnsUse::EXPANDED_WITHIN;
	}
	if (StarExpression::IsColumns(expr)) {
		const auto has_replacements = !expr.Cast<StarExpression>().ReplaceList().empty();
		return has_replacements ? ColumnsUse::EXPANDED_WITHIN : ColumnsUse::NAMES_COLUMNS;
	}
	optional_ptr<const ParsedExpression> filter;
	if (expr.GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &function = expr.Cast<FunctionExpression>();
		auto &arguments = function.GetArguments();
		if (arguments.size() > 1 && StarExpression::IsStar(arguments[0].GetExpression())) {
			// a filter such as * LIKE 'a%', which returns columns of the star
			return ColumnsUse::NAMES_COLUMNS;
		}
		filter = function.Filter().get();
	} else if (expr.GetExpressionClass() == ExpressionClass::WINDOW) {
		filter = expr.Cast<WindowExpression>().Filter().get();
	}
	auto result = ColumnsUse::NONE;
	ParsedExpressionIterator::EnumerateChildren(expr, [&](const ParsedExpression &child) {
		auto use = GetColumnsUse(child);
		if (use == ColumnsUse::NAMES_COLUMNS && filter.get() == &child) {
			use = ColumnsUse::EXPANDED_WITHIN;
		}
		result = MaxValue(result, use);
	});
	return result;
}

//! The function "alias" can return the alias of an expression around it
static bool CallsAlias(const ParsedExpression &expr) {
	bool result = expr.GetExpressionClass() == ExpressionClass::FUNCTION &&
	              expr.Cast<FunctionExpression>().FunctionName() == "alias";
	ParsedExpressionIterator::EnumerateChildren(
	    expr, [&](const ParsedExpression &child) { result = result || CallsAlias(child); });
	return result;
}

bool UnaliasedColumnNames::Keep(ParsedExpression &column, const Identifier &name,
                                ReferencedColumnNames &referenced_names) {
	if (column.GetName() == name || column.GetExpressionClass() == ExpressionClass::STAR) {
		return true;
	}
	switch (GetColumnsUse(column)) {
	case ColumnsUse::NAMES_COLUMNS:
		return true;
	case ColumnsUse::EXPANDED_WITHIN:
		return false;
	default:
		break;
	}
	if (CallsAlias(column) || referenced_names.Contains(name)) {
		// the alias would change a value or hide the column that has the name
		return false;
	}
	column.SetAlias(name);
	return true;
}

bool UnaliasedColumnNames::KeepEach() {
	optional_ptr<QueryNode> query;
	ReferencedColumnNames referenced_names(nullptr, macro_names);
	for (auto &column : columns) {
		auto &expression = column.expression.get();
		if (expression.GetName() == column.name) {
			continue;
		}
		if (column.has_parameter) {
			return false;
		}
		if (!column.query) {
			// PIVOT uses the text of an aggregate as it is written, also with COLUMNS in it
			expression.SetAlias(column.name);
			continue;
		}
		if (column.query != query) {
			query = column.query;
			referenced_names = ReferencedColumnNames(query, macro_names);
		}
		if (!Keep(expression, column.name, referenced_names)) {
			return false;
		}
	}
	return true;
}

bool UnaliasedColumnNames::Keep() {
	if (KeepEach()) {
		return true;
	}
	// columns with the same expression must still have the same name
	for (auto &column : columns) {
		column.expression.get().SetAlias(Identifier());
	}
	return false;
}

} // namespace duckdb
