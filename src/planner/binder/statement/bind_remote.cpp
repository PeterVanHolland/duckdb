#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/common_table_expression_info.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/query_node/recursive_cte_node.hpp"
#include "duckdb/planner/remote_bind_analyzer.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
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

//! The CTEs that a node of a stored query sees
struct StoredQueryScope {
	optional_ptr<StoredQueryScope> parent;
	identifier_set_t ctes;
	//! The CTE that the node is the recursive side of
	Identifier recursive_cte;

	bool IsCTE(const QualifiedName &name) const;
};

//! Visits the tables and the function calls of a stored query, a name of a CTE is not a table
class StoredQueryVisitor {
public:
	StoredQueryVisitor(std::function<void(BaseTableRef &ref)> table_callback_p,
	                   std::function<void(const Identifier &name, StoredQueryScope &scope)> function_callback_p)
	    : table_callback(std::move(table_callback_p)), function_callback(std::move(function_callback_p)) {
	}

	void Visit(QueryNode &node, optional_ptr<StoredQueryScope> parent = nullptr);
	void Visit(ParsedExpression &root, StoredQueryScope &scope);

private:
	std::function<void(BaseTableRef &ref)> table_callback;
	std::function<void(const Identifier &name, StoredQueryScope &scope)> function_callback;
};

//! The macros in the WITH clauses of a stored query
class StoredQueryMacros {
public:
	explicit StoredQueryMacros(QueryNode &query);

	//! Visits the tables that a call can read, also through other macros
	void EnumerateTables(const Identifier &function, const std::function<void(BaseTableRef &ref)> &callback) const;

private:
	void AddMacros(QueryNode &node);

private:
	struct MacroBodies {
		vector<reference<BaseTableRef>> tables;
		identifier_set_t functions;
	};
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

void StoredQueryVisitor::Visit(QueryNode &node, optional_ptr<StoredQueryScope> parent) {
	StoredQueryScope scope;
	scope.parent = parent;
	reference_set_t<QueryNode> cte_nodes;
	for (auto &cte : node.cte_map.map) {
		// a CTE only sees those in front of it
		Visit(*cte.second->query_node, scope);
		scope.ctes.insert(cte.first);
		cte_nodes.insert(*cte.second->query_node);
	}
	ParsedExpressionIterator::EnumerateDirectQueryNodeChildren(
	    node, [&](unique_ptr<ParsedExpression> &expr) { Visit(*expr, scope); },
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

void StoredQueryVisitor::Visit(ParsedExpression &root, StoredQueryScope &scope) {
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
		case ExpressionClass::COLUMN_REF:
			// a name such as current_date is a call without parentheses
			function_callback(ColumnQualifier::SQLValueFunctionName(expr.Cast<ColumnRefExpression>().GetColumnName()),
			                  scope);
			break;
		case ExpressionClass::FUNCTION:
			function_callback(expr.Cast<FunctionExpression>().FunctionName(), scope);
			break;
		case ExpressionClass::WINDOW:
			function_callback(expr.Cast<WindowExpression>().FunctionName(), scope);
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

void StoredQueryMacros::AddMacros(QueryNode &node) {
	for (auto &macro : node.cte_map.macros) {
		auto &bodies = macros[macro.name];
		StoredQueryVisitor visitor(
		    [&](BaseTableRef &ref) { bodies.tables.emplace_back(ref); },
		    [&](const Identifier &function, StoredQueryScope &) { bodies.functions.insert(function); });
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

void StoredQueryMacros::EnumerateTables(const Identifier &function,
                                        const std::function<void(BaseTableRef &ref)> &callback) const {
	identifier_set_t visited;
	vector<Identifier> work {function};
	while (!work.empty()) {
		auto name = std::move(work.back());
		work.pop_back();
		auto entry = macros.find(name);
		if (entry == macros.end() || !visited.insert(name).second) {
			continue;
		}
		for (auto &ref : entry->second.tables) {
			callback(ref);
		}
		work.insert(work.end(), entry->second.functions.begin(), entry->second.functions.end());
	}
}

} // namespace

void Binder::EnumerateForeignTables(const CreateInfo &info,
                                    const std::function<void(const TableRef &ref, CatalogEntry &table)> &callback) {
	auto copy = info.Copy();
	SearchSchema(*copy);
	auto &entry_name = copy->GetQualifiedName();
	auto &catalog = Catalog::GetCatalog(context, entry_name.Catalog());
	CatalogEntryRetriever retriever(context);
	optional_ptr<SQLStatement> query;
	if (copy->type == CatalogType::VIEW_ENTRY) {
		query = copy->Cast<CreateViewInfo>().query.get();
		retriever.SetSearchPath(GetSearchPath(catalog, entry_name.SchemaPath(), true));
	} else if (copy->type == CatalogType::TYPE_ENTRY) {
		query = copy->Cast<CreateTypeInfo>().query;
	}
	if (!query) {
		return;
	}
	auto check_table = [&](BaseTableRef &ref) {
		auto name = BindTableName(retriever, ref.GetQualifiedName());
		if (name.Catalog() == catalog.GetName()) {
			// the lookup can be skipped, it may send a request to the remote
			return;
		}
		auto table = LookupTable(retriever, ref, name);
		if (table && !table->ParentCatalog().IsSystemCatalog() && &table->ParentCatalog() != &catalog) {
			callback(ref, *table);
		}
	};
	auto &node = *query->Cast<SelectStatement>().node;
	StoredQueryMacros macros(node);
	StoredQueryVisitor visitor(check_table, [&](const Identifier &function, StoredQueryScope &scope) {
		macros.EnumerateTables(function, [&](BaseTableRef &ref) {
			// the names in a macro are looked up where it is called
			if (!scope.IsCTE(ref.GetQualifiedName())) {
				check_table(ref);
			}
		});
	});
	visitor.Visit(node);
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
