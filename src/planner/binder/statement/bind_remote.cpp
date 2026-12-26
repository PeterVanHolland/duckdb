#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/catalog_name_stripper.hpp"
#include "duckdb/parser/common_table_expression_info.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/planner/remote_bind_analyzer.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_qualifier.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Entry points
//===--------------------------------------------------------------------===//
static bool CanBindRemotely(const SQLStatement &statement) {
	switch (statement.type) {
	case StatementType::SELECT_STATEMENT:
	case StatementType::INSERT_STATEMENT:
	case StatementType::DELETE_STATEMENT:
	case StatementType::UPDATE_STATEMENT:
	case StatementType::MERGE_INTO_STATEMENT:
	case StatementType::CREATE_STATEMENT:
	case StatementType::DROP_STATEMENT:
	case StatementType::ALTER_STATEMENT:
	case StatementType::EXPLAIN_STATEMENT:
		return true;
	default:
		return false;
	}
}

void Binder::EnableRemoteBinding(const SQLStatement &statement) {
	// without remote catalogs there is nothing to push down. Disabling the optimizers disables the pushdown
	remote_binding_enabled = CanBindRemotely(statement) && DatabaseManager::Get(context).GetRemoteCatalogCount() > 0 &&
	                         !Optimizer::OptimizerDisabled(context, OptimizerType::REMOTE_PUSHDOWN);
}

//===--------------------------------------------------------------------===//
// Table resolution
//===--------------------------------------------------------------------===//
optional_ptr<CatalogEntry> Binder::LookupTable(CatalogEntryRetriever &retriever, const BaseTableRef &ref,
                                               const QualifiedName &bound_name) {
	auto lookup_entry = [&](optional_ptr<BoundAtClause> entry_at_clause) {
		EntryLookupInfo table_lookup(CatalogType::TABLE_ENTRY, QualifiedName(ref.Table()), entry_at_clause,
		                             QueryErrorContext(ref.query_location));
		return retriever.GetEntry(EntryLookupInfo(table_lookup, bound_name), OnEntryNotFound::RETURN_NULL);
	};
	// binding rewrites the expression in place, while the reference is still pushed as written
	auto at_clause_copy = ref.at_clause ? ref.at_clause->Copy() : nullptr;
	auto at_clause = BindAtClause(at_clause_copy);
	optional_ptr<CatalogEntry> entry;
	try {
		entry = lookup_entry(at_clause ? at_clause.get() : retriever.GetAtClause());
	} catch (std::exception &) {
		if (!at_clause) {
			throw;
		}
	}
	if (!entry && at_clause) {
		// a catalog without local time travel receives the AT clause with the pushed query
		entry = lookup_entry(retriever.GetAtClause());
		if (entry && entry->ParentCatalog().SupportsTimeTravel()) {
			return nullptr;
		}
	}
	return entry;
}

optional_ptr<Catalog> Binder::ResolveRemoteTable(BaseTableRef &ref) {
	try {
		// the same resolution Bind(BaseTableRef) performs
		auto bound_name = BindTableName(entry_retriever, ref.GetQualifiedName());
		auto entry = LookupTable(entry_retriever, ref, bound_name);
		if (!entry) {
			return nullptr;
		}
		auto &catalog = entry->ParentCatalog();
		if (!catalog.Supports(RemoteCapability::EXECUTE_QUERY_NODE)) {
			return nullptr;
		}
		// the pushed reference keeps only the name and schema that were written, without the catalog
		if (!(entry->name == ref.GetQualifiedName().Name())) {
			// e.g. the default table of a catalog, referenced by the name of the catalog
			return nullptr;
		}
		if (bound_name.Schema().empty() && !IsRemoteDefaultSchema(entry->ParentSchema())) {
			// the pushed reference names no schema, so the remote resolves it in its default schema
			return nullptr;
		}
		return catalog;
	} catch (std::exception &) {
		// let the real bind report the error
		return nullptr;
	}
}

bool Binder::IsRemoteDefaultSchema(SchemaCatalogEntry &schema) {
	auto default_schema = schema.ParentCatalog().GetDefaultSchema();
	// a nested schema named like the default schema is not the default schema
	return default_schema && schema.name == *default_schema && !schema.GetParentSchema();
}

namespace {

struct StoredQueryCall {
	QueryErrorContext error_context;
	QualifiedName name;
	//! MACRO_ENTRY or TABLE_MACRO_ENTRY, a lookup of these does not load an extension
	CatalogType type;
	//! The name of a window call is looked up as written
	bool is_window;
	//! "x.f()" calls f(x) for a lambda parameter x, also when a database has the same name
	bool on_parameter;
};

//! The CTEs and the macros of WITH clauses that a node of a stored query sees
struct StoredQueryScope {
	optional_ptr<StoredQueryScope> parent;
	identifier_set_t ctes;
	//! The CTE that the node is the recursive side of
	Identifier recursive_cte;
	identifier_set_t scalar_macros;
	identifier_set_t table_macros;

	bool IsCTE(const QualifiedName &name) const;
	bool IsMacro(const StoredQueryCall &call) const;
};

//! Visits the tables and the function calls of a stored query, a name of a CTE is not a table
class StoredQueryVisitor {
public:
	StoredQueryVisitor(std::function<void(BaseTableRef &ref)> table_callback_p,
	                   std::function<void(const StoredQueryCall &call, StoredQueryScope &scope)> call_callback_p)
	    : table_callback(std::move(table_callback_p)), call_callback(std::move(call_callback_p)) {
	}

	void Visit(QueryNode &node, optional_ptr<StoredQueryScope> parent = nullptr);
	void Visit(ParsedExpression &root, StoredQueryScope &scope, CatalogType root_type = CatalogType::MACRO_ENTRY);

private:
	std::function<void(BaseTableRef &ref)> table_callback;
	std::function<void(const StoredQueryCall &call, StoredQueryScope &scope)> call_callback;
	vector<identifier_set_t> lambda_parameters;
};

//! The macros in the WITH clauses of a stored query
class StoredQueryMacros {
public:
	struct MacroBodies {
		vector<reference<BaseTableRef>> tables;
		//! The calls that no macro in the body itself answers
		vector<StoredQueryCall> calls;
		identifier_set_t functions;
	};

public:
	explicit StoredQueryMacros(QueryNode &query);
	explicit StoredQueryMacros(const ParsedExpression &expression);

	//! Visits the bodies that a call can run, also through other macros
	void EnumerateBodies(const Identifier &function,
	                     const std::function<void(const MacroBodies &bodies)> &callback) const;

private:
	void AddMacros(QueryNode &node);

private:
	//! Only by name, since arguments and nested macros make a call see the macros of other scopes
	identifier_map_t<MacroBodies> macros;
};

bool StoredQueryScope::IsCTE(const QualifiedName &name) const {
	auto qualified = name.Path().size() > 1;
	if (qualified && name.Schema() != "recurring") {
		return false;
	}
	for (optional_ptr<const StoredQueryScope> scope = this; scope; scope = scope->parent.get()) {
		if (qualified ? scope->recursive_cte == name.Name() : scope->ctes.count(name.Name()) > 0) {
			return true;
		}
	}
	return false;
}

bool StoredQueryScope::IsMacro(const StoredQueryCall &call) const {
	for (optional_ptr<const StoredQueryScope> scope = this; scope; scope = scope->parent.get()) {
		auto &macros = call.type == CatalogType::TABLE_MACRO_ENTRY ? scope->table_macros : scope->scalar_macros;
		if (macros.count(call.name.Name()) > 0) {
			return true;
		}
	}
	return false;
}

void StoredQueryVisitor::Visit(QueryNode &node, optional_ptr<StoredQueryScope> parent) {
	StoredQueryScope scope;
	scope.parent = parent;
	for (auto &macro : node.cte_map.macros) {
		// the default values are bound before the macro is visible
		for (auto &function : macro.functions) {
			for (auto &parameter : function->default_parameters) {
				Visit(*parameter.second, scope);
			}
		}
		(macro.IsTableMacro() ? scope.table_macros : scope.scalar_macros).insert(macro.name);
	}
	reference_set_t<ParsedExpression> table_functions;
	ParsedExpressionIterator::EnumerateDirectQueryNodeChildren(
	    node, [](unique_ptr<ParsedExpression> &) {},
	    [&](TableRef &ref) {
		    if (ref.type == TableReferenceType::TABLE_FUNCTION) {
			    table_functions.insert(*ref.Cast<TableFunctionRef>().function);
		    }
	    },
	    [](QueryNode &) {});
	reference_set_t<QueryNode> cte_nodes;
	for (auto &cte : node.cte_map.map) {
		// a CTE only sees those in front of it
		Visit(*cte.second->query_node, scope);
		scope.ctes.insert(cte.first);
		cte_nodes.insert(*cte.second->query_node);
	}
	ParsedExpressionIterator::EnumerateDirectQueryNodeChildren(
	    node,
	    [&](unique_ptr<ParsedExpression> &expr) {
		    Visit(*expr, scope,
		          table_functions.count(*expr) > 0 ? CatalogType::TABLE_MACRO_ENTRY : CatalogType::MACRO_ENTRY);
	    },
	    [&](TableRef &ref) {
		    if (ref.type == TableReferenceType::BASE_TABLE &&
		        !scope.IsCTE(ref.Cast<BaseTableRef>().GetQualifiedName())) {
			    table_callback(ref.Cast<BaseTableRef>());
		    }
	    },
	    [&](QueryNode &child) {
		    if (cte_nodes.count(child) > 0) {
			    return;
		    }
		    if (node.type == QueryNodeType::RECURSIVE_CTE_NODE && node.Cast<RecursiveCTENode>().right.get() == &child) {
			    scope.recursive_cte = node.Cast<RecursiveCTENode>().ctename;
			    scope.ctes.insert(scope.recursive_cte);
		    }
		    Visit(child, scope);
	    });
}

void StoredQueryVisitor::Visit(ParsedExpression &root, StoredQueryScope &scope, CatalogType root_type) {
	// a work list instead of recursion, the expression tree is user data
	vector<reference<ParsedExpression>> work;
	work.emplace_back(root);
	while (!work.empty()) {
		auto &expr = work.back().get();
		work.pop_back();
		switch (expr.GetExpressionClass()) {
		case ExpressionClass::SUBQUERY:
			Visit(*expr.Cast<SubqueryExpression>().SubqueryMutable()->node, scope);
			break;
		case ExpressionClass::COLUMN_REF: {
			// a name such as current_date is a call without parentheses
			auto &column = expr.Cast<ColumnRefExpression>();
			auto function = ColumnQualifier::SQLValueFunctionName(column.GetColumnName());
			if (!function.empty() && ExpressionBinder::IsPotentialAlias(column) &&
			    !LambdaExpression::IsLambdaParameter(lambda_parameters, column.ColumnNames()[0])) {
				call_callback({expr, function, CatalogType::MACRO_ENTRY, false, false}, scope);
			}
			break;
		}
		case ExpressionClass::FUNCTION: {
			auto &function = expr.Cast<FunctionExpression>();
			auto type = RefersToSameObject(expr, root) ? root_type : CatalogType::MACRO_ENTRY;
			// UNNEST in an expression is not a function of the catalog
			if (type == CatalogType::TABLE_MACRO_ENTRY ||
			    !ExpressionBinder::IsUnnestFunction(function.FunctionName())) {
				auto &name = function.GetQualifiedName();
				auto on_parameter =
				    name.Catalog().empty() && LambdaExpression::IsLambdaParameter(lambda_parameters, name.Schema());
				call_callback({expr, name, type, false, on_parameter}, scope);
			}
			break;
		}
		case ExpressionClass::LAMBDA: {
			auto &lambda = expr.Cast<LambdaExpression>();
			if (lambda.GetLambdaSyntaxType() != LambdaSyntaxType::LAMBDA_KEYWORD) {
				// an arrow can be the JSON operator
				break;
			}
			string error_message;
			lambda_parameters.emplace_back();
			for (auto &parameter : lambda.ExtractColumnRefExpressions(error_message)) {
				lambda_parameters.back().insert(parameter.get().GetName());
			}
			Visit(*lambda.RightMutable(), scope);
			lambda_parameters.pop_back();
			continue;
		}
		case ExpressionClass::WINDOW:
			call_callback(
			    {expr, expr.Cast<WindowExpression>().GetQualifiedName(), CatalogType::MACRO_ENTRY, true, false}, scope);
			break;
		default:
			break;
		}
		ParsedExpressionIterator::EnumerateChildren(expr, [&](ParsedExpression &child) { work.emplace_back(child); });
	}
}

StoredQueryMacros::StoredQueryMacros(QueryNode &query) {
	ParsedExpressionIterator::EnumerateQueryNodes(query, [&](QueryNode &node) { AddMacros(node); });
}

StoredQueryMacros::StoredQueryMacros(const ParsedExpression &expression) {
	ParsedExpressionIterator::EnumerateQueryNodes(expression, [&](QueryNode &node) { AddMacros(node); });
}

void StoredQueryMacros::AddMacros(QueryNode &node) {
	for (auto &macro : node.cte_map.macros) {
		auto &bodies = macros[macro.name];
		StoredQueryVisitor visitor([&](BaseTableRef &ref) { bodies.tables.emplace_back(ref); },
		                           [&](const StoredQueryCall &call, StoredQueryScope &scope) {
			                           bodies.functions.insert(call.name.Name());
			                           auto is_qualified = call.name.Path().size() > 1 && !call.on_parameter;
			                           if (is_qualified || !scope.IsMacro(call)) {
				                           bodies.calls.push_back(call);
			                           }
		                           });
		auto add_nested = [&](QueryNode &child) {
			AddMacros(child);
		};
		for (auto &function : macro.functions) {
			if (function->type == MacroType::TABLE_MACRO) {
				auto &body = *function->Cast<TableMacroFunction>().query_node;
				visitor.Visit(body);
				ParsedExpressionIterator::EnumerateQueryNodes(body, add_nested);
			} else {
				auto &body = *function->Cast<ScalarMacroFunction>().expression;
				StoredQueryScope scope;
				visitor.Visit(body, scope);
				ParsedExpressionIterator::EnumerateQueryNodes(body, add_nested);
			}
		}
	}
}

void StoredQueryMacros::EnumerateBodies(const Identifier &function,
                                        const std::function<void(const MacroBodies &bodies)> &callback) const {
	identifier_set_t visited;
	vector<Identifier> work {function};
	while (!work.empty()) {
		auto name = std::move(work.back());
		work.pop_back();
		auto entry = macros.find(name);
		if (entry == macros.end() || !visited.insert(name).second) {
			continue;
		}
		callback(entry->second);
		work.insert(work.end(), entry->second.functions.begin(), entry->second.functions.end());
	}
}

} // namespace

static bool FieldExists(const LogicalType &type, const vector<Identifier> &path, idx_t depth) {
	if (depth == path.size()) {
		return true;
	}
	if (type.id() != LogicalTypeId::STRUCT && type.id() != LogicalTypeId::LIST && type.id() != LogicalTypeId::MAP) {
		return false;
	}
	for (auto &child : LogicalType::GetNamedChildTypes(type)) {
		// the elements of a list are "element" or "list"
		if (type.id() == LogicalTypeId::LIST || child.first == path[depth]) {
			return FieldExists(child.second, path, depth + 1);
		}
	}
	return false;
}

bool Binder::FindsExistingEntry(SQLStatement &statement) {
	auto find_entry = [&](CatalogType type, const QualifiedName &name) {
		return entry_retriever.GetEntry(EntryLookupInfo(type, name), OnEntryNotFound::RETURN_NULL);
	};
	if (statement.type == StatementType::CREATE_STATEMENT) {
		auto &info = *statement.Cast<CreateStatement>().info;
		// an existing view is neither bound nor pushed
		if (info.type == CatalogType::VIEW_ENTRY || info.on_conflict != OnCreateConflict::IGNORE_ON_CONFLICT) {
			return false;
		}
		auto &name = info.GetQualifiedName();
		if (info.type == CatalogType::INDEX_ENTRY) {
			// an index is created in the schema of its table
			auto table_name = BindTableName(name.WithName(info.Cast<CreateIndexInfo>().table));
			auto table = find_entry(CatalogType::TABLE_ENTRY, table_name);
			return table && find_entry(info.type, table->ParentSchema().GetQualifiedName(name.Name()));
		}
		SearchSchema(info);
		return find_entry(info.type, info.GetQualifiedName());
	}
	auto &info = *statement.Cast<AlterStatement>().info;
	if (info.type != AlterType::ALTER_TABLE) {
		return false;
	}
	vector<Identifier> path;
	switch (info.Cast<AlterTableInfo>().alter_table_type) {
	case AlterTableType::ADD_COLUMN:
		path.push_back(info.Cast<AddColumnInfo>().new_column.Name());
		break;
	case AlterTableType::ADD_FIELD:
		path = info.Cast<AddFieldInfo>().column_path;
		path.push_back(info.Cast<AddFieldInfo>().new_field.Name());
		break;
	default:
		return false;
	}
	auto entry = find_entry(CatalogType::TABLE_ENTRY, BindTableName(info.GetQualifiedName()));
	if (!entry || entry->type != CatalogType::TABLE_ENTRY) {
		return false;
	}
	auto &table = entry->Cast<TableCatalogEntry>();
	return table.ColumnExists(path[0]) && FieldExists(table.GetColumn(path[0]).Type(), path, 1);
}

static bool HasDefinition(const SQLStatement &statement) {
	switch (statement.type) {
	case StatementType::CREATE_STATEMENT: {
		auto &info = *statement.Cast<CreateStatement>().info;
		// the query of a CREATE TABLE AS is read once and not stored
		return info.type != CatalogType::TABLE_ENTRY || !info.Cast<CreateTableInfo>().query;
	}
	case StatementType::ALTER_STATEMENT:
		return true;
	default:
		return false;
	}
}

//! Whether the remote resolves a name in the definition that is qualified with the catalog
static bool CanNameRemoteEntries(ClientContext &context, Catalog &catalog, SQLStatement &statement) {
	if (statement.type == StatementType::CREATE_STATEMENT &&
	    statement.Cast<CreateStatement>().info->type == CatalogType::VIEW_ENTRY) {
		// the query of a view is sent as written, also when the statement is not
		return true;
	}
	return !Optimizer::OptimizerDisabled(context, OptimizerType::REMOTE_PUSHDOWN) &&
	       catalog.SupportsPushdown(statement) && !CatalogNameStripper::KeepsCatalogName(statement, catalog.GetName());
}

void Binder::CheckForeignEntries(Catalog &catalog, SQLStatement &statement) {
	CatalogEntryRetriever retriever(context);
	auto is_foreign = [&](optional_ptr<CatalogEntry> entry) {
		return entry && !entry->ParentCatalog().IsSystemCatalog() && &entry->ParentCatalog() != &catalog;
	};
	auto check_entry = [&](QueryErrorContext error_context, optional_ptr<CatalogEntry> entry) {
		if (!is_foreign(entry)) {
			return;
		}
		auto is_table = entry->type == CatalogType::TABLE_ENTRY || entry->type == CatalogType::VIEW_ENTRY;
		string hint = "use the expression of the macro instead";
		if (is_table || CanNameRemoteEntries(context, catalog, statement)) {
			hint = StringUtil::Format("qualify the name with %s to %s of the remote database", catalog.GetName(),
			                          is_table ? "read a table" : "call a function");
		}
		auto is_create = statement.type == StatementType::CREATE_STATEMENT;
		auto type = is_create ? statement.Cast<CreateStatement>().info->type : CatalogType::TABLE_ENTRY;
		auto &name = is_create ? statement.Cast<CreateStatement>().info->GetQualifiedName()
		                       : statement.Cast<AlterStatement>().info->GetQualifiedName();
		throw BinderException(error_context, "%s %s in remote database %s cannot %s %s of database %s - %s",
		                      CatalogTypeToString(type), name.Name(), catalog.GetName(), is_table ? "read" : "call",
		                      entry->name, entry->ParentCatalog().GetName(), hint);
	};
	auto check_table = [&](BaseTableRef &ref) {
		auto name = BindTableName(retriever, ref.GetQualifiedName());
		if (name.Catalog() == catalog.GetName()) {
			// the lookup can be skipped, it may send a request to the remote
			return;
		}
		check_entry(QueryErrorContext(ref.query_location), LookupTable(retriever, ref, name));
	};
	auto names_remote = [&](const StoredQueryCall &call) {
		return call.name.Path().size() > 1 && call.name.Path().front() == catalog.GetName();
	};
	auto find_function = [&](CatalogEntryRetriever &function_retriever, const StoredQueryCall &call,
	                         const StoredQueryScope &scope) -> optional_ptr<CatalogEntry> {
		auto find_entry = [&](const QualifiedName &name) {
			return function_retriever.GetEntry(EntryLookupInfo(call.type, name), OnEntryNotFound::RETURN_NULL);
		};
		QualifiedName plain_name(call.name.Name());
		auto is_qualified = call.name.Path().size() > 1 && !names_remote(call);
		if (is_qualified && !(call.on_parameter && (scope.IsMacro(call) || find_entry(plain_name)))) {
			auto name = call.is_window ? call.name : BindTableName(function_retriever, call.name);
			auto function = find_entry(name);
			// "x.f()" is "f(x)" when x is not a database and has no function f
			if (function || name.Schema().empty() || call.is_window || call.type == CatalogType::TABLE_MACRO_ENTRY) {
				return function;
			}
		}
		if (scope.IsMacro(call)) {
			return nullptr;
		}
		return find_entry(plain_name);
	};
	auto keeps_catalog = CatalogNameStripper::KeepsCatalogName(statement, catalog.GetName());
	CatalogEntryRetriever session_retriever(context);
	auto check_call = [&](const StoredQueryCall &call, const StoredQueryScope &scope) {
		if (names_remote(call) && !keeps_catalog && !call.on_parameter) {
			// a function of the remote, also when the session has one of the same name
			return;
		}
		// the session first, a lookup in the remote may send a request
		if (is_foreign(find_function(session_retriever, call, scope))) {
			check_entry(call.error_context, find_function(retriever, call, scope));
		}
	};
	optional<StoredQueryMacros> macros;
	StoredQueryVisitor visitor(check_table, [&](const StoredQueryCall &call, StoredQueryScope &scope) {
		check_call(call, scope);
		macros->EnumerateBodies(call.name.Name(), [&](const StoredQueryMacros::MacroBodies &bodies) {
			// the names in a macro are looked up where it is called
			for (auto &ref : bodies.tables) {
				if (!scope.IsCTE(ref.get().GetQualifiedName())) {
					check_table(ref);
				}
			}
			for (auto &body_call : bodies.calls) {
				check_call(body_call, scope);
			}
		});
	});
	auto check_expression = [&](ParsedExpression &expression) {
		macros.emplace(expression);
		StoredQueryScope scope;
		visitor.Visit(expression, scope);
	};
	if (statement.type == StatementType::ALTER_STATEMENT) {
		ParsedExpressionIterator::EnumerateDefinitionChildren(*statement.Cast<AlterStatement>().info, check_expression);
		return;
	}
	auto &info = *statement.Cast<CreateStatement>().info;
	if (info.type == CatalogType::VIEW_ENTRY) {
		// a view looks a name up in its own database before the search path of the session
		SearchSchema(info);
		retriever.SetSearchPath(GetSearchPath(catalog, info.GetQualifiedName().SchemaPath(), true));
	}
	ParsedExpressionIterator::EnumerateDefinitionChildren(info, check_expression, [&](QueryNode &query) {
		macros.emplace(query);
		visitor.Visit(query);
	});
}

void Binder::CheckRemoteDefinition(CreateStatement &stmt) {
	SearchSchema(*stmt.info);
	auto catalog = Catalog::GetCatalogEntry(context, stmt.info->GetQualifiedName().Catalog());
	if (catalog) {
		CheckRemoteDefinition(*catalog, stmt);
	}
}

void Binder::CheckRemoteDefinition(Catalog &catalog, const SQLStatement &statement) {
	if (!catalog.Supports(RemoteCapability::IS_REMOTE) || !HasDefinition(statement)) {
		return;
	}
	auto copy = statement.Copy();
	try {
		CheckForeignEntries(catalog, *copy);
	} catch (std::exception &) {
		// nothing is stored when the entry or the column exists
		if (!FindsExistingEntry(*copy)) {
			throw;
		}
	}
}

//===--------------------------------------------------------------------===//
// Materialization
//===--------------------------------------------------------------------===//
unique_ptr<SQLStatement> Binder::TryRemoteStatement(SQLStatement &statement) {
	RemoteBindAnalyzer analyzer(*this);
	if (statement.type == StatementType::EXPLAIN_STATEMENT) {
		// the explained statement is rewritten in place
		analyzer.Rewrite(statement.Cast<ExplainStatement>().stmt);
		return nullptr;
	}
	// the analyzer walks the statement with its own scopes (CTEs, correlated subqueries, lateral joins) and resolves
	// every table reference through ResolveRemoteTable
	auto result = analyzer.AnalyzeStatement(statement);
	// a fully remote statement becomes "SELECT * FROM <remote query>"
	return analyzer.PushdownStatement(statement, std::move(result));
}

} // namespace duckdb
