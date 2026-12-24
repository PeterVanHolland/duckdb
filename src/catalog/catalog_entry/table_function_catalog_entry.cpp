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
	// the function stays an alias when the overloads are registered as that alias
	bool stays_alias = add_overloads.alias_of == alias_of;
	auto new_descriptions = descriptions;
	new_descriptions.insert(new_descriptions.end(), add_overloads.new_descriptions.begin(),
	                        add_overloads.new_descriptions.end());
	return CopyWith(std::move(new_set), stays_alias ? alias_of : Identifier(), std::move(new_descriptions));
}

unique_ptr<TableFunctionCatalogEntry> TableFunctionCatalogEntry::CopyEntry() const {
	return CopyWith(functions, alias_of, descriptions);
}

unique_ptr<TableFunctionCatalogEntry>
TableFunctionCatalogEntry::CopyWith(TableFunctionSet new_functions, Identifier new_alias_of,
                                    vector<FunctionDescription> new_descriptions) const {
	CreateTableFunctionInfo info(std::move(new_functions));
	info.internal = internal;
	info.alias_of = std::move(new_alias_of);
	info.dependencies = dependencies;
	info.extension_name = extension_name;
	info.descriptions = std::move(new_descriptions);
	auto result = make_uniq<TableFunctionCatalogEntry>(catalog, schema, info);
	result->comment = comment;
	result->tags = tags;
	return result;
}

} // namespace duckdb
