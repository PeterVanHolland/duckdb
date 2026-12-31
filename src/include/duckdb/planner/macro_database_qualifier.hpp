//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/macro_database_qualifier.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/enums/catalog_type.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/parser/tokens.hpp"

#include <functional>

namespace duckdb {
class Binder;
class Catalog;
class CatalogEntry;
class MacroFunction;
struct LogicalType;
struct QualifiedName;

//! Stores the names of a macro body without the alias of its database and binds them in that database at a call.
//! A database file that older engines read keeps its macros as written
class MacroDatabaseQualifier {
public:
	MacroDatabaseQualifier(Binder &binder, Catalog &catalog);

	void DropDatabase(MacroFunction &macro);
	void AddDatabase(ParsedExpression &body);
	void AddDatabase(QueryNode &body);
	//! For a copy of the macro in the database of this name
	void AddDatabase(MacroFunction &macro, const Identifier &database_name);

private:
	enum class Action : uint8_t { FIND_DATABASE_COLUMNS, DROP_DATABASE, ADD_DATABASE };

	void Visit(MacroFunction &macro);
	void Visit(QueryNode &node);
	void Visit(ParsedExpression &expr, CatalogType function_type = CatalogType::SCALAR_FUNCTION_ENTRY);
	void Visit(LogicalType &type);
	void CollectScopedMacros(MacroFunction &macro);
	void CollectScopedMacros(QueryNode &node);
	void Visit(QualifiedName &name, CatalogType type);
	void DropDatabase(QualifiedName &name, CatalogType type);
	void AddDatabase(QualifiedName &name, CatalogType type);
	//! Whether a function with this lone qualifier is a dot call on a lambda parameter
	bool IsLambdaParameter(const Identifier &qualifier, const Identifier &function_name, CatalogType type);
	//! The entry of this name in the database of the macro, if any
	optional_ptr<CatalogEntry> Lookup(const QualifiedName &name, CatalogType type);

private:
	Binder &binder;
	Catalog &catalog;
	//! The system and the temporary database have one name
	bool has_alias;
	bool binds_in_database;
	Action action = Action::ADD_DATABASE;
	Identifier database_name;
	bool has_database_columns = false;
	vector<identifier_set_t> lambda_params;
	//! The macros of the WITH clauses of the body, collected when a lambda parameter needs them
	identifier_set_t scoped_macros;
	std::function<void()> collect_scoped_macros;
};

} // namespace duckdb
