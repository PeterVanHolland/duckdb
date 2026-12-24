//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/parser/catalog_name_stripper.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/enums/catalog_type.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/tokens.hpp"

#include <functional>

namespace duckdb {
struct AlterInfo;
struct CreateInfo;
class AtClause;
class MacroFunction;

//! Drops the qualifier of a catalog from every name in a parse tree, so that the tree can be shipped to that catalog.
//! A two-part name (e.g. "db1.t") parses as schema.name, so the catalog can sit in either slot
class CatalogNameStripper {
public:
	//! Returns the name to keep for a table, table function, function or type instead of the name without the catalog
	using entry_name_t =
	    std::function<QualifiedName(CatalogType type, const QualifiedName &name, optional_ptr<AtClause> at_clause)>;
	//! Returns whether the first name of a column reference or the qualifier of a function is the catalog
	using leading_catalog_t = std::function<bool(ParsedExpression &expr)>;

	static void Strip(SQLStatement &statement, const Identifier &catalog_name);
	static void Strip(QueryNode &node, const Identifier &catalog_name, const entry_name_t &entry_name = nullptr,
	                  const leading_catalog_t &leading_catalog = nullptr);
	static void Strip(TableRef &ref, const Identifier &catalog_name);
	static void Strip(CreateInfo &info, const Identifier &catalog_name);
	static void Strip(AlterInfo &info, const Identifier &catalog_name);
	//! Strip the catalog prefix from the column references, functions, types and subqueries in an expression tree
	static void Strip(ParsedExpression &expr, const Identifier &catalog_name, const entry_name_t &entry_name = nullptr,
	                  const leading_catalog_t &leading_catalog = nullptr);
	//! Strip the catalog from a single (table) name
	static void Strip(QualifiedName &name, const Identifier &catalog_name);
	//! Strip the catalog from the name of a column reference or function itself, not from what is below it
	static void StripLeadingCatalog(ParsedExpression &expr, const Identifier &catalog_name);
	//! Strip the catalog prefix from the body, default values and unbound types of a macro
	static void StripMacroFunction(MacroFunction &macro, const Identifier &catalog_name,
	                               const entry_name_t &entry_name = nullptr,
	                               const leading_catalog_t &leading_catalog = nullptr);
};

} // namespace duckdb
