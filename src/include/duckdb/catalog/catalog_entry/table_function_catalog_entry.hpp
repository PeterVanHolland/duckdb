//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/catalog/catalog_entry/function_entry.hpp"
#include "duckdb/catalog/catalog_set.hpp"
#include "duckdb/function/function.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"

namespace duckdb {

//! A table function in the catalog
class TableFunctionCatalogEntry : public FunctionEntry {
public:
	static constexpr const CatalogType Type = CatalogType::TABLE_FUNCTION_ENTRY;
	static constexpr const char *Name = "table function";

public:
	TableFunctionCatalogEntry(Catalog &catalog, SchemaCatalogEntry &schema, CreateTableFunctionInfo &info);

	//! The table function
	TableFunctionSet functions;

public:
	unique_ptr<CatalogEntry> AlterEntry(CatalogTransaction transaction, AlterInfo &info) override;
	//! Copies the entry, the copy shares the overloads
	unique_ptr<TableFunctionCatalogEntry> CopyEntry() const;

private:
	friend class ExtensionLoader;
	void FinalizeFunction(TableFunction &function) const;
	//! A copy of the entry with other overloads, alias and descriptions
	unique_ptr<TableFunctionCatalogEntry> CopyWith(TableFunctionSet new_functions, Identifier new_alias_of,
	                                               vector<FunctionDescription> new_descriptions) const;
};
} // namespace duckdb
