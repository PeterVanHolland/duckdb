#pragma once

#include "duckdb/common/identifier.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {
class MacroFunction;
class ParsedExpression;
class QueryNode;
class SQLStatement;

//! A set of column names
struct ColumnNameSet {
	identifier_set_t names;
	//! Whether every name belongs to the set
	bool has_every_name = false;
};

//! The names that a query uses for columns, a name behind that of a table does not count
class ReferencedColumnNames {
public:
	explicit ReferencedColumnNames(optional_ptr<QueryNode> query, ColumnNameSet names = ColumnNameSet());

	bool Contains(const Identifier &name);

private:
	//! Unset when the names are loaded
	optional_ptr<QueryNode> query;
	ColumnNameSet names;
};

//! The names of the columns without an alias. Such a column is named after its expression, so it needs an alias to keep
//! its name when the expression is changed
class UnaliasedColumnNames {
public:
	explicit UnaliasedColumnNames(QueryNode &query);
	//! A statement without a query has no columns
	explicit UnaliasedColumnNames(optional_ptr<SQLStatement> statement);

	//! Name the columns as before, or none of them if one has to go without its name. Returns whether they are named
	bool Keep();
	//! Name a single column
	static bool Keep(ParsedExpression &column, const Identifier &name, ReferencedColumnNames &referenced_names);

private:
	struct Column {
		reference<ParsedExpression> expression;
		Identifier name;
		//! The query that returns the column, unset for an aggregate of a PIVOT
		optional_ptr<QueryNode> query;
		//! Whether the name depends on the arguments of a macro
		bool has_parameter = false;
	};

	//! "returns_names" is false for a subquery in an expression, nobody sees the names of its columns
	void Add(QueryNode &query, bool returns_names = true);
	void Add(ParsedExpression &expr);
	void Add(MacroFunction &macro);
	void AddColumn(ParsedExpression &column, optional_ptr<QueryNode> query);
	//! Stops at the first column that has to go without its name
	bool KeepEach();

	vector<Column> columns;
	//! The names that macros of a WITH clause use, a query nested in that of the WITH clause can call them
	ColumnNameSet macro_names;
};

} // namespace duckdb
