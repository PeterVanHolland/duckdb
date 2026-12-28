#include "duckdb/parser/catalog_name_stripper.hpp"

#include "duckdb/common/reference_map.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_data/alter_info.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/delete_query_node.hpp"
#include "duckdb/parser/query_node/insert_query_node.hpp"
#include "duckdb/parser/query_node/merge_query_node.hpp"
#include "duckdb/parser/query_node/update_query_node.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/delete_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/insert_statement.hpp"
#include "duckdb/parser/statement/merge_into_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/statement/update_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

namespace duckdb {

static void StripCatalogFromName(QualifiedName &name, const Identifier &catalog_name) {
	if (name.Catalog() == catalog_name) {
		name.StripCatalog();
	} else if (name.Catalog().empty() && name.Schema() == catalog_name) {
		name = QualifiedName(Identifier(), Identifier(), name.Name());
	}
}

static void StripCatalogFromTable(TableRef &ref, const Identifier &catalog_name,
                                  const CatalogNameStripper::unqualified_table_t &unqualified_table) {
	if (ref.type != TableReferenceType::BASE_TABLE) {
		return;
	}
	auto &base = ref.Cast<BaseTableRef>();
	auto &qualified_name = base.GetQualifiedName();
	auto name = qualified_name;
	StripCatalogFromName(name, catalog_name);
	bool qualified = !qualified_name.Catalog().empty() || !qualified_name.Schema().empty();
	if (unqualified_table && qualified && name.Catalog().empty() && name.Schema().empty()) {
		name = unqualified_table(base);
	}
	base.SetQualifiedName(std::move(name));
}

QualifiedName CatalogNameStripper::StripFunctionName(const QualifiedName &name, const Identifier &catalog_name,
                                                     const unqualified_function_t &unqualified_function,
                                                     bool table_function) {
	// keep the whole schema path, which a nested schema makes longer than one schema
	auto result = name;
	StripCatalogFromName(result, catalog_name);
	if (unqualified_function && result.Schema().empty() && !(result == name)) {
		// the name alone could be another function
		return unqualified_function(name, table_function);
	}
	return result;
}

template <class T>
static bool StripCatalogFromFunction(T &function, const Identifier &catalog_name, bool strip,
                                     const CatalogNameStripper::unqualified_function_t &unqualified_function = nullptr,
                                     bool table_function = false) {
	// the callback is asked only when the name is stored
	auto name = CatalogNameStripper::StripFunctionName(function.GetQualifiedName(), catalog_name,
	                                                   strip ? unqualified_function : nullptr, table_function);
	if (name == function.GetQualifiedName()) {
		return false;
	}
	if (strip) {
		function.SetQualifiedName(std::move(name));
	}
	return true;
}

//! Whether the name of the expression itself starts with the catalog, which is stripped on request
static bool
StripLeadingCatalogInternal(ParsedExpression &expr, const Identifier &catalog_name, bool strip,
                            const CatalogNameStripper::unqualified_function_t &unqualified_function = nullptr,
                            bool table_function = false) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		auto &col_ref = expr.Cast<ColumnRefExpression>();
		// a reference with two names is table.column or column.field and never starts with a catalog,
		// with more names only the first one goes and the rest, which may be struct fields, stays
		if (col_ref.ColumnNames().size() < 3 || col_ref.ColumnNames()[0] != catalog_name) {
			return false;
		}
		if (strip) {
			auto &names = col_ref.ColumnNamesMutable();
			names.erase(names.begin());
		}
		return true;
	}
	case ExpressionClass::FUNCTION:
		return StripCatalogFromFunction(expr.Cast<FunctionExpression>(), catalog_name, strip, unqualified_function,
		                                table_function);
	default:
		return false;
	}
}

static void StripUnboundType(LogicalType &type, const Identifier &catalog_name,
                             const CatalogNameStripper::unqualified_table_t &unqualified_table,
                             const CatalogNameStripper::leading_catalog_t &leading_catalog,
                             const CatalogNameStripper::unqualified_function_t &unqualified_function) {
	if (type.id() != LogicalTypeId::UNBOUND) {
		return;
	}
	auto type_expr = UnboundType::GetTypeExpression(type)->Copy();
	CatalogNameStripper::Strip(*type_expr, catalog_name, unqualified_table, leading_catalog, unqualified_function);
	type = LogicalType::UNBOUND(std::move(type_expr));
}

void CatalogNameStripper::StripMacroFunction(MacroFunction &macro, const Identifier &catalog_name,
                                             const unqualified_table_t &unqualified_table,
                                             const leading_catalog_t &leading_catalog,
                                             const unqualified_function_t &unqualified_function) {
	for (auto &type : macro.types) {
		StripUnboundType(type, catalog_name, unqualified_table, leading_catalog, unqualified_function);
	}
	StripUnboundType(macro.return_type, catalog_name, unqualified_table, leading_catalog, unqualified_function);
	for (auto &default_param : macro.default_parameters) {
		Strip(*default_param.second, catalog_name, unqualified_table, leading_catalog, unqualified_function);
	}
	if (macro.type == MacroType::SCALAR_MACRO) {
		Strip(*macro.Cast<ScalarMacroFunction>().expression, catalog_name, unqualified_table, leading_catalog,
		      unqualified_function);
	} else if (macro.type == MacroType::TABLE_MACRO) {
		Strip(*macro.Cast<TableMacroFunction>().query_node, catalog_name, unqualified_table, leading_catalog,
		      unqualified_function);
	}
}

void CatalogNameStripper::Strip(QualifiedName &name, const Identifier &catalog_name) {
	StripCatalogFromName(name, catalog_name);
}

void CatalogNameStripper::StripLeadingCatalog(ParsedExpression &expr, const Identifier &catalog_name,
                                              const unqualified_function_t &unqualified_function) {
	StripLeadingCatalogInternal(expr, catalog_name, true, unqualified_function);
}

void CatalogNameStripper::Strip(ParsedExpression &expr, const Identifier &catalog_name,
                                const unqualified_table_t &unqualified_table, const leading_catalog_t &leading_catalog,
                                const unqualified_function_t &unqualified_function) {
	// a callback decides for a column reference or a function whose name starts with the catalog
	if (!leading_catalog || (StripLeadingCatalogInternal(expr, catalog_name, false) && leading_catalog(expr))) {
		StripLeadingCatalogInternal(expr, catalog_name, true, unqualified_function);
	}
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF:
		return;
	case ExpressionClass::WINDOW:
		// a window function is never a call on a column, so its name goes at once
		StripCatalogFromFunction(expr.Cast<WindowExpression>(), catalog_name, true, unqualified_function);
		break;
	case ExpressionClass::SUBQUERY: {
		auto &subquery = expr.Cast<SubqueryExpression>();
		Strip(*subquery.SubqueryMutable()->node, catalog_name, unqualified_table, leading_catalog,
		      unqualified_function);
		if (subquery.GetChild()) {
			Strip(*subquery.GetChildMutable(), catalog_name, unqualified_table, leading_catalog, unqualified_function);
		}
		return;
	}
	case ExpressionClass::CAST:
		// the cast target is not an expression child, so the children enumeration below only visits the cast value
		Strip(expr.Cast<CastExpression>().TargetTypeMutable(), catalog_name, unqualified_table, leading_catalog,
		      unqualified_function);
		break;
	case ExpressionClass::TYPE: {
		auto &type_expr = expr.Cast<TypeExpression>();
		if (type_expr.GetCatalog() == catalog_name) {
			type_expr.SetCatalog("");
		} else if (type_expr.GetCatalog().empty() && type_expr.GetSchema() == catalog_name) {
			type_expr.SetSchema("");
		}
		break;
	}
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) {
		Strip(child, catalog_name, unqualified_table, leading_catalog, unqualified_function);
	});
}

void CatalogNameStripper::Strip(TableRef &ref, const Identifier &catalog_name) {
	ParsedExpressionIterator::EnumerateTableRefChildren(
	    ref, [&](unique_ptr<ParsedExpression> &expr) { Strip(*expr, catalog_name); },
	    [&](TableRef &child) { StripCatalogFromTable(child, catalog_name, nullptr); });
}

void CatalogNameStripper::Strip(QueryNode &node, const Identifier &catalog_name,
                                const unqualified_table_t &unqualified_table, const leading_catalog_t &leading_catalog,
                                const unqualified_function_t &unqualified_function) {
	// a table function is never a call on a column either, its name goes before the callback is asked
	reference_set_t<ParsedExpression> table_functions;
	if (leading_catalog || unqualified_function) {
		ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
		    node, [](unique_ptr<ParsedExpression> &) {},
		    [&](TableRef &child) {
			    if (child.type != TableReferenceType::TABLE_FUNCTION) {
				    return;
			    }
			    auto &function = child.Cast<TableFunctionRef>().function;
			    if (function && function->GetExpressionClass() == ExpressionClass::FUNCTION) {
				    table_functions.insert(*function);
			    }
		    },
		    [](QueryNode &) {});
	}
	ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
	    node,
	    [&](unique_ptr<ParsedExpression> &expr) {
		    if (table_functions.find(*expr) == table_functions.end()) {
			    Strip(*expr, catalog_name, unqualified_table, leading_catalog, unqualified_function);
			    return;
		    }
		    StripLeadingCatalogInternal(*expr, catalog_name, true, unqualified_function, true);
		    ParsedExpressionIterator::EnumerateChildren(*expr, [&](ParsedExpression &child) {
			    Strip(child, catalog_name, unqualified_table, leading_catalog, unqualified_function);
		    });
	    },
	    [&](TableRef &child) { StripCatalogFromTable(child, catalog_name, unqualified_table); },
	    [&](QueryNode &child) {
		    if (child.type == QueryNodeType::INSERT_QUERY_NODE) {
			    // the name of the target table is what ToString() serializes - also for an INSERT nested in a CTE
			    StripCatalogFromName(child.Cast<InsertQueryNode>().qualified_name, catalog_name);
		    }
		    for (auto &macro : child.cte_map.macros) {
			    for (auto &function : macro.functions) {
				    StripMacroFunction(*function, catalog_name, unqualified_table, leading_catalog,
				                       unqualified_function);
			    }
		    }
	    });
}

void CatalogNameStripper::Strip(CreateInfo &info, const Identifier &catalog_name) {
	if (info.type == CatalogType::SCHEMA_ENTRY) {
		// the name is [catalog, parent schemas..., new schema, <empty name>] - the catalog is only ever
		// the leading component, so the two-part fallback must not be applied
		if (info.Cast<CreateSchemaInfo>().SchemaCatalog() == catalog_name) {
			info.StripCatalogQualification();
		}
		return;
	}
	auto name = info.GetQualifiedName();
	StripCatalogFromName(name, catalog_name);
	info.SetQualifiedName(std::move(name));
	// a definition body is shipped verbatim, so any catalog qualifier the user wrote in it still has to go
	switch (info.type) {
	case CatalogType::TABLE_ENTRY: {
		auto &table_info = info.Cast<CreateTableInfo>();
		if (table_info.query) {
			Strip(*table_info.query->node, catalog_name);
		}
		break;
	}
	case CatalogType::VIEW_ENTRY: {
		auto &view_info = info.Cast<CreateViewInfo>();
		if (view_info.query) {
			Strip(*view_info.query->node, catalog_name);
		}
		break;
	}
	case CatalogType::TYPE_ENTRY: {
		auto &type_info = info.Cast<CreateTypeInfo>();
		if (type_info.query && type_info.query->type == StatementType::SELECT_STATEMENT) {
			Strip(*type_info.query->Cast<SelectStatement>().node, catalog_name);
		}
		break;
	}
	case CatalogType::INDEX_ENTRY: {
		auto &index_info = info.Cast<CreateIndexInfo>();
		for (auto &expr : index_info.parsed_expressions) {
			Strip(*expr, catalog_name);
		}
		for (auto &expr : index_info.expressions) {
			Strip(*expr, catalog_name);
		}
		break;
	}
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY: {
		auto &macro_info = info.Cast<CreateMacroInfo>();
		for (auto &macro : macro_info.macros) {
			StripMacroFunction(*macro, catalog_name);
		}
		break;
	}
	default:
		break;
	}
}

void CatalogNameStripper::Strip(AlterInfo &info, const Identifier &catalog_name) {
	auto name = info.GetQualifiedName();
	StripCatalogFromName(name, catalog_name);
	info.SetQualifiedName(std::move(name));
}

void CatalogNameStripper::Strip(SQLStatement &statement, const Identifier &catalog_name) {
	switch (statement.type) {
	case StatementType::SELECT_STATEMENT:
		Strip(*statement.Cast<SelectStatement>().node, catalog_name);
		break;
	case StatementType::INSERT_STATEMENT:
		Strip(*statement.Cast<InsertStatement>().node, catalog_name);
		break;
	case StatementType::DELETE_STATEMENT:
		Strip(*statement.Cast<DeleteStatement>().node, catalog_name);
		break;
	case StatementType::UPDATE_STATEMENT:
		Strip(*statement.Cast<UpdateStatement>().node, catalog_name);
		break;
	case StatementType::MERGE_INTO_STATEMENT:
		Strip(*statement.Cast<MergeIntoStatement>().node, catalog_name);
		break;
	case StatementType::CREATE_STATEMENT:
		Strip(*statement.Cast<CreateStatement>().info, catalog_name);
		break;
	case StatementType::DROP_STATEMENT: {
		auto &info = *statement.Cast<DropStatement>().info;
		auto name = info.GetQualifiedName();
		StripCatalogFromName(name, catalog_name);
		info.SetQualifiedName(std::move(name));
		break;
	}
	case StatementType::ALTER_STATEMENT:
		Strip(*statement.Cast<AlterStatement>().info, catalog_name);
		break;
	default:
		break;
	}
}

} // namespace duckdb
