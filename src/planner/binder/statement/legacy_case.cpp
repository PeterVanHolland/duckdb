#include "duckdb/planner/legacy_case.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/subquery_expression.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/storage/storage_manager.hpp"

namespace duckdb {

static void RewriteSimpleCases(ParsedExpression &expr);

void LegacyCase::Normalize(QueryNode &query) {
	ParsedExpressionIterator::EnumerateAllQueryNodeChildren(
	    query, [](unique_ptr<ParsedExpression> &child) { RewriteSimpleCases(*child); });
}

static void RewriteSimpleCases(ParsedExpression &expr) {
	ParsedExpressionIterator::EnumerateChildren(expr, [](ParsedExpression &child) { RewriteSimpleCases(child); });
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::SUBQUERY:
		LegacyCase::Normalize(*expr.Cast<SubqueryExpression>().Subquery()->node);
		break;
	case ExpressionClass::CAST:
		RewriteSimpleCases(expr.Cast<CastExpression>().TargetTypeMutable());
		break;
	case ExpressionClass::CASE:
		expr.Cast<CaseExpression>().ConvertToSearched();
		break;
	default:
		break;
	}
}

static bool RequiresLegacyCase(Catalog &catalog, bool temporary) {
	auto &db = catalog.GetAttached();
	if (temporary || db.IsTemporary() || !db.HasStorageManager()) {
		return false;
	}
	auto &storage = db.GetStorageManager();
	return !storage.InMemory() && storage.GetStorageVersion() < StorageVersion::V2_1_0;
}

void LegacyCase::Normalize(CatalogEntry &entry, ParsedExpression &expression) {
	if (RequiresLegacyCase(entry.ParentCatalog(), entry.temporary)) {
		RewriteSimpleCases(expression);
	}
}

void LegacyCase::Normalize(Catalog &catalog, CreateInfo &info) {
	if (!RequiresLegacyCase(catalog, info.temporary)) {
		return;
	}

	ParsedExpressionIterator::EnumerateDefinitionChildren(info, RewriteSimpleCases,
	                                                      [](QueryNode &query) { Normalize(query); });
}

} // namespace duckdb
