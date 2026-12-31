//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parser/catalog_name_stripper.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/tokens.hpp"

#include <functional>

namespace duckdb {
struct AlterInfo;
struct CreateInfo;
class MacroFunction;

//! Drops the qualifier of a catalog from every name in a parse tree, so that the tree can be shipped to that catalog.
//! A two-part name (e.g. "db1.t") parses as schema.name, so the catalog can sit in either slot
class CatalogNameStripper {
public:
	//! Returns the name to keep for a table whose name has no qualifier left without the catalog
	using unqualified_table_t = std::function<QualifiedName(const BaseTableRef &ref)>;
	//! Returns whether the first name of a column reference or the qualifier of a function is the catalog
	using leading_catalog_t = std::function<bool(ParsedExpression &expr)>;
	//! Returns the name to keep for a function that is left without a qualifier, which can be the name as written
	using unqualified_function_t = std::function<QualifiedName(const QualifiedName &name, bool table_function)>;

	static void Strip(SQLStatement &statement, const Identifier &catalog_name);
	static void Strip(QueryNode &node, const Identifier &catalog_name,
	                  const unqualified_table_t &unqualified_table = nullptr,
	                  const leading_catalog_t &leading_catalog = nullptr,
	                  const unqualified_function_t &unqualified_function = nullptr);
	static void Strip(TableRef &ref, const Identifier &catalog_name);
	static void Strip(CreateInfo &info, const Identifier &catalog_name);
	static void Strip(AlterInfo &info, const Identifier &catalog_name);
	//! Strip the catalog prefix from the column references, functions, types and subqueries in an expression tree
	static void Strip(ParsedExpression &expr, const Identifier &catalog_name,
	                  const unqualified_table_t &unqualified_table = nullptr,
	                  const leading_catalog_t &leading_catalog = nullptr,
	                  const unqualified_function_t &unqualified_function = nullptr);
	//! Strip the catalog from a single (table) name
	static void Strip(QualifiedName &name, const Identifier &catalog_name);
	//! Strip the catalog from the name of a column reference or function itself, not from what is below it
	static void StripLeadingCatalog(ParsedExpression &expr, const Identifier &catalog_name,
	                                const unqualified_function_t &unqualified_function = nullptr);
	//! The name of a function without the catalog
	static QualifiedName StripFunctionName(const QualifiedName &name, const Identifier &catalog_name,
	                                       const unqualified_function_t &unqualified_function = nullptr,
	                                       bool table_function = false);
	//! Strip the catalog prefix from the body, default values and unbound types of a macro
	static void StripMacroFunction(MacroFunction &macro, const Identifier &catalog_name,
	                               const unqualified_table_t &unqualified_table = nullptr,
	                               const leading_catalog_t &leading_catalog = nullptr,
	                               const unqualified_function_t &unqualified_function = nullptr);
};

} // namespace duckdb
