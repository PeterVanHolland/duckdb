#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"

#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/parser/parsed_data/alter_table_function_info.hpp"
#include "duckdb/catalog/catalog.hpp"

namespace duckdb {

constexpr const char *TableFunctionCatalogEntry::Name;

TableFunctionCatalogEntry::TableFunctionCatalogEntry(Catalog &catalog, SchemaCatalogEntry &schema,
                                                     CreateTableFunctionInfo &info)
    : FunctionEntry(CatalogType::TABLE_FUNCTION_ENTRY, catalog, schema, info), functions(std::move(info.functions)) {
	D_ASSERT(this->functions.Size() > 0);
	functions.name = name;
	auto qualified_name = schema.GetQualifiedName(name);
	for (auto &function : functions.functions) {
		// an overload that an entry of the function finalized stays the object that functions are bound from
		if (function->GetQualifiedName() != qualified_name) {
			auto finalized = make_shared_ptr<TableFunction>(*function);
			FinalizeFunction(*finalized);
			function = std::move(finalized);
		}
	}
}

void TableFunctionCatalogEntry::FinalizeFunction(TableFunction &function) const {
	function.SetQualifiedName(schema.GetQualifiedName(name));
}

unique_ptr<CatalogEntry> TableFunctionCatalogEntry::AlterEntry(CatalogTransaction transaction, AlterInfo &info) {
	if (info.type != AlterType::ALTER_TABLE_FUNCTION) {
		throw InternalException("Attempting to alter TableFunctionCatalogEntry with unsupported alter type");
	}
	auto &function_info = info.Cast<AlterTableFunctionInfo>();
	if (function_info.alter_table_function_type != AlterTableFunctionType::ADD_FUNCTION_OVERLOADS) {
		throw InternalException(
		    "Attempting to alter TableFunctionCatalogEntry with unsupported alter table function type");
	}
	auto &add_overloads = function_info.Cast<AddTableFunctionOverloadInfo>();

	TableFunctionSet new_set = functions;
	if (!new_set.MergeFunctionSet(add_overloads.new_overloads)) {
		throw BinderException("Failed to add new function overloads to function %s: function already exists", name);
	}
	CreateTableFunctionInfo new_info(std::move(new_set));
	new_info.internal = internal;
	if (add_overloads.alias_of == alias_of) {
		// the function stays an alias when the overloads are registered as that alias
		new_info.alias_of = alias_of;
	}
	new_info.dependencies = dependencies;
	new_info.extension_name = extension_name;
	new_info.descriptions = descriptions;
	new_info.descriptions.insert(new_info.descriptions.end(), add_overloads.new_descriptions.begin(),
	                             add_overloads.new_descriptions.end());
	auto result = make_uniq<TableFunctionCatalogEntry>(catalog, schema, new_info);
	result->comment = comment;
	result->tags = tags;
	return std::move(result);
}

} // namespace duckdb
