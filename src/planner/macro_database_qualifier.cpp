#include "duckdb/planner/macro_database_qualifier.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/entry_lookup_info.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/query_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/storage/storage_manager.hpp"

namespace duckdb {

MacroDatabaseQualifier::MacroDatabaseQualifier(Binder &binder_p, Catalog &catalog_p)
    : binder(binder_p), catalog(catalog_p), has_alias(!catalog_p.IsSystemCatalog() && !catalog_p.IsTemporaryCatalog()),
      binds_in_database(false), database_name(catalog_p.GetName()) {
	if (has_alias) {
		// a database that older engines read keeps the lookup of those engines
		auto &attached = catalog.GetAttached();
		binds_in_database = !attached.HasStorageManager() || !attached.GetStorageManager().StoresMacroDatabase();
	}
}

void MacroDatabaseQualifier::DropDatabase(MacroFunction &macro) {
	if (!has_alias) {
		return;
	}
	collect_scoped_macros = [&]() {
		CollectScopedMacros(macro);
	};
	// a column written with the database cannot be told from a field without its binding, such a body stays
	action = Action::FIND_DATABASE_COLUMNS;
	has_database_columns = false;
	Visit(macro);
	if (has_database_columns) {
		return;
	}
	action = Action::DROP_DATABASE;
	Visit(macro);
}

void MacroDatabaseQualifier::AddDatabase(ParsedExpression &body) {
	if (!binds_in_database) {
		return;
	}
	collect_scoped_macros = [&]() {
		ParsedExpressionIterator::EnumerateQueryNodes(body, [&](QueryNode &node) { CollectScopedMacros(node); });
	};
	action = Action::ADD_DATABASE;
	database_name = catalog.GetName();
	Visit(body);
}

void MacroDatabaseQualifier::AddDatabase(QueryNode &body) {
	if (!binds_in_database) {
		return;
	}
	collect_scoped_macros = [&]() {
		ParsedExpressionIterator::EnumerateQueryNodes(body, [&](QueryNode &node) { CollectScopedMacros(node); });
	};
	action = Action::ADD_DATABASE;
	database_name = catalog.GetName();
	Visit(body);
}

void MacroDatabaseQualifier::AddDatabase(MacroFunction &macro, const Identifier &database_name_p) {
	if (!has_alias) {
		return;
	}
	collect_scoped_macros = [&]() {
		CollectScopedMacros(macro);
	};
	action = Action::ADD_DATABASE;
	database_name = database_name_p;
	Visit(macro);
}

void MacroDatabaseQualifier::Visit(MacroFunction &macro) {
	for (auto &type : macro.types) {
		Visit(type);
	}
	Visit(macro.return_type);
	for (auto &default_parameter : macro.default_parameters) {
		Visit(*default_parameter.second);
	}
	if (macro.type == MacroType::SCALAR_MACRO) {
		Visit(*macro.Cast<ScalarMacroFunction>().expression);
	} else if (macro.type == MacroType::TABLE_MACRO) {
		Visit(*macro.Cast<TableMacroFunction>().query_node);
	}
}

void MacroDatabaseQualifier::CollectScopedMacros(MacroFunction &macro) {
	auto collect = [&](QueryNode &node) {
		CollectScopedMacros(node);
	};
	if (macro.type == MacroType::SCALAR_MACRO) {
		ParsedExpressionIterator::EnumerateQueryNodes(*macro.Cast<ScalarMacroFunction>().expression, collect);
	} else if (macro.type == MacroType::TABLE_MACRO) {
		ParsedExpressionIterator::EnumerateQueryNodes(*macro.Cast<TableMacroFunction>().query_node, collect);
	}
}

void MacroDatabaseQualifier::CollectScopedMacros(QueryNode &node) {
	for (auto &macro : node.cte_map.macros) {
		if (!macro.IsTableMacro()) {
			scoped_macros.insert(macro.name);
		}
		for (auto &function : macro.functions) {
			CollectScopedMacros(*function);
		}
	}
}

void MacroDatabaseQualifier::Visit(LogicalType &type) {
	if (type.id() != LogicalTypeId::UNBOUND) {
		return;
	}
	auto type_expr = UnboundType::GetTypeExpression(type)->Copy();
	Visit(*type_expr);
	type = LogicalType::UNBOUND(std::move(type_expr));
}

void MacroDatabaseQualifier::Visit(QueryNode &node) {
	// the expressions wait until the table functions are known
	vector<reference<ParsedExpression>> expressions;
	reference_set_t<ParsedExpression> table_functions;
	ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
	    node, [&](unique_ptr<ParsedExpression> &expr) { expressions.push_back(*expr); },
	    [&](TableRef &ref) {
		    if (ref.type == TableReferenceType::BASE_TABLE) {
			    Visit(ref.Cast<BaseTableRef>().GetQualifiedNameMutable(), CatalogType::TABLE_ENTRY);
		    } else if (ref.type == TableReferenceType::TABLE_FUNCTION) {
			    table_functions.insert(*ref.Cast<TableFunctionRef>().function);
		    }
	    },
	    [&](QueryNode &child) {
		    for (auto &macro : child.cte_map.macros) {
			    for (auto &function : macro.functions) {
				    Visit(*function);
			    }
		    }
	    });
	for (auto &expr : expressions) {
		auto is_table_function = table_functions.find(expr) != table_functions.end();
		Visit(expr.get(), is_table_function ? CatalogType::TABLE_FUNCTION_ENTRY : CatalogType::SCALAR_FUNCTION_ENTRY);
	}
}

void MacroDatabaseQualifier::Visit(ParsedExpression &expr, CatalogType function_type) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::COLUMN_REF: {
		auto &names = expr.Cast<ColumnRefExpression>().ColumnNames();
		has_database_columns = has_database_columns || (names.size() >= 2 && names[0] == catalog.GetName());
		return;
	}
	case ExpressionClass::STAR: {
		auto &star = expr.Cast<StarExpression>();
		for (auto &excluded : star.ExcludeList()) {
			has_database_columns = has_database_columns || excluded.catalog == catalog.GetName();
		}
		for (auto &renamed : star.RenameList()) {
			has_database_columns = has_database_columns || renamed.first.catalog == catalog.GetName();
		}
		break;
	}
	case ExpressionClass::SUBQUERY: {
		auto &subquery = expr.Cast<SubqueryExpression>();
		Visit(*subquery.SubqueryMutable()->node);
		if (subquery.GetChild()) {
			Visit(*subquery.GetChildMutable());
		}
		return;
	}
	case ExpressionClass::FUNCTION: {
		auto &function = expr.Cast<FunctionExpression>();
		Visit(function.GetQualifiedNameMutable(), function_type);
		// the arrow of a JSON extract has a column on its left, the search for columns visits both sides
		if (action != Action::FIND_DATABASE_COLUMNS && function.IsLambdaFunction()) {
			ParsedExpressionIterator::EnumerateLambdaFunctionChildren(
			    function, lambda_params, [&](unique_ptr<ParsedExpression> &child) { Visit(*child); });
			return;
		}
		break;
	}
	case ExpressionClass::WINDOW:
		Visit(expr.Cast<WindowExpression>().GetQualifiedNameMutable(), CatalogType::SCALAR_FUNCTION_ENTRY);
		break;
	case ExpressionClass::CAST:
		// the target of a cast is not among its children
		Visit(expr.Cast<CastExpression>().TargetTypeMutable());
		break;
	case ExpressionClass::TYPE:
		Visit(expr.Cast<TypeExpression>().GetQualifiedNameMutable(), CatalogType::TYPE_ENTRY);
		break;
	default:
		break;
	}
	ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { Visit(child); });
}

void MacroDatabaseQualifier::Visit(QualifiedName &name, CatalogType type) {
	if (name.Path().size() < 2) {
		// a name without a schema is looked up where the macro is called
		return;
	}
	if (name.Path().size() == 2 && IsLambdaParameter(name.Path()[0], name.Name(), type)) {
		return;
	}
	if (action == Action::DROP_DATABASE) {
		DropDatabase(name, type);
	} else if (action == Action::ADD_DATABASE) {
		AddDatabase(name, type);
	}
}

bool MacroDatabaseQualifier::IsLambdaParameter(const Identifier &qualifier, const Identifier &function_name,
                                               CatalogType type) {
	if (type != CatalogType::SCALAR_FUNCTION_ENTRY || !LambdaExpression::IsLambdaParameter(lambda_params, qualifier)) {
		return false;
	}
	// as in ColumnQualifier, the parameter takes the call when the function is on the search path
	if (collect_scoped_macros) {
		scoped_macros.clear();
		collect_scoped_macros();
		collect_scoped_macros = nullptr;
	}
	if (scoped_macros.find(function_name) != scoped_macros.end()) {
		return true;
	}
	EntryLookupInfo lookup(CatalogType::SCALAR_FUNCTION_ENTRY, QualifiedName(function_name));
	return binder.GetCatalogEntry(lookup, OnEntryNotFound::RETURN_NULL) != nullptr;
}

void MacroDatabaseQualifier::DropDatabase(QualifiedName &name, CatalogType type) {
	auto &path = name.Path();
	if (!(path[0] == catalog.GetName())) {
		return;
	}
	vector<Identifier> name_schema;
	for (idx_t i = 1; i + 1 < path.size(); i++) {
		if (!path[i].empty()) {
			name_schema.push_back(path[i]);
		}
	}
	// keep a name that does not resolve in this database, such as a method call on a column
	auto entry = Lookup(QualifiedName::FromCatalogSchema(catalog.GetName(), std::move(name_schema), name.Name()), type);
	if (!entry) {
		return;
	}
	name_schema = entry->ParentSchema().GetSchemaPath();
	if (name_schema.size() != 1) {
		// a nested schema stays behind its database, alone its first level can be the name of another database
		return;
	}
	if (DatabaseManager::Get(binder.context).GetDatabase(binder.context, name_schema[0])) {
		// without the database of the macro this name means the database of that name
		return;
	}
	if (type == CatalogType::SCALAR_FUNCTION_ENTRY &&
	    LambdaExpression::IsLambdaParameter(lambda_params, name_schema[0])) {
		// a later function of this name would take the call for the parameter
		return;
	}
	name = QualifiedName(std::move(name_schema), name.Name());
}

void MacroDatabaseQualifier::AddDatabase(QualifiedName &name, CatalogType type) {
	auto &path = name.Path();
	auto is_database = DatabaseManager::Get(binder.context).GetDatabase(binder.context, path[0]) != nullptr;
	if (is_database && path.size() > 2) {
		// as in Binder::ResolveCatalog, a database before a schema is the database
		return;
	}
	vector<Identifier> name_schema(path.begin(), path.end() - 1);
	if (!Lookup(QualifiedName::FromCatalogSchema(catalog.GetName(), name_schema, name.Name()), type)) {
		return;
	}
	if (is_database) {
		throw BinderException("Ambiguous reference to catalog or schema %s - use a fully qualified path like '%s.%s'",
		                      path[0], SQLIdentifier(catalog.GetName()), SQLIdentifier(path[0]));
	}
	name = QualifiedName::FromCatalogSchema(database_name, std::move(name_schema), name.Name());
}

optional_ptr<CatalogEntry> MacroDatabaseQualifier::Lookup(const QualifiedName &name, CatalogType type) {
	// a table is looked up at the point in time that the binder reads
	optional_ptr<BoundAtClause> at_clause;
	if (type == CatalogType::TABLE_ENTRY && catalog.SupportsTimeTravel()) {
		at_clause = binder.EntryRetriever().GetAtClause();
	}
	EntryLookupInfo lookup(type, name, at_clause, QueryErrorContext());
	return binder.GetCatalogEntry(lookup, OnEntryNotFound::RETURN_NULL);
}

} // namespace duckdb
