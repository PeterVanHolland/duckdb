#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"

#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/parser/parsed_data/alter_scalar_function_info.hpp"
#include "duckdb/catalog/catalog.hpp"

namespace duckdb {

constexpr const char *ScalarFunctionCatalogEntry::Name;

ScalarFunctionCatalogEntry::ScalarFunctionCatalogEntry(Catalog &catalog, SchemaCatalogEntry &schema,
                                                       CreateScalarFunctionInfo &info)
    : FunctionEntry(CatalogType::SCALAR_FUNCTION_ENTRY, catalog, schema, info), functions(info.functions) {
	auto qualified_name = schema.GetQualifiedName(name);
	for (auto &function : functions.functions) {
		// an overload that an entry of the function finalized stays the object that functions are bound from
		if (function->GetQualifiedName() != qualified_name) {
			function = FinalizeFunction(*function);
		}
	}
}

shared_ptr<const ScalarFunction> ScalarFunctionCatalogEntry::FinalizeFunction(ScalarFunction function) const {
	auto result = make_shared_ptr<ScalarFunction>(std::move(function));
	result->SetQualifiedName(schema.GetQualifiedName(name));
	return result;
}

unique_ptr<CatalogEntry> ScalarFunctionCatalogEntry::AlterEntry(CatalogTransaction transaction, AlterInfo &info) {
	if (info.type != AlterType::ALTER_SCALAR_FUNCTION) {
		throw InternalException("Attempting to alter ScalarFunctionCatalogEntry with unsupported alter type");
	}
	auto &function_info = info.Cast<AlterScalarFunctionInfo>();
	if (function_info.alter_scalar_function_type != AlterScalarFunctionType::ADD_FUNCTION_OVERLOADS) {
		throw InternalException(
		    "Attempting to alter ScalarFunctionCatalogEntry with unsupported alter scalar function type");
	}
	auto &add_overloads = function_info.Cast<AddScalarFunctionOverloadInfo>();

	ScalarFunctionSet new_set = functions;
	if (!new_set.MergeFunctionSet(add_overloads.new_overloads->functions, true)) {
		throw BinderException("Failed to add new function overloads to function %s: function overload already exists",
		                      name);
	}
	// the function stays an alias when the overloads are registered as that alias and take the place of no overload
	bool replaced_overload = new_set.Size() != functions.Size() + add_overloads.new_overloads->functions.Size();
	bool stays_alias = !replaced_overload && add_overloads.new_overloads->alias_of == alias_of;
	auto new_descriptions = descriptions;
	new_descriptions.insert(new_descriptions.end(), add_overloads.new_overloads->descriptions.begin(),
	                        add_overloads.new_overloads->descriptions.end());
	return CopyWith(std::move(new_set), stays_alias ? alias_of : Identifier(), std::move(new_descriptions));
}

unique_ptr<ScalarFunctionCatalogEntry> ScalarFunctionCatalogEntry::CopyEntry() const {
	return CopyWith(functions, alias_of, descriptions);
}

unique_ptr<ScalarFunctionCatalogEntry>
ScalarFunctionCatalogEntry::CopyWith(ScalarFunctionSet new_functions, Identifier new_alias_of,
                                     vector<FunctionDescription> new_descriptions) const {
	CreateScalarFunctionInfo info(std::move(new_functions));
	info.internal = internal;
	info.alias_of = std::move(new_alias_of);
	info.dependencies = dependencies;
	info.extension_name = extension_name;
	info.descriptions = std::move(new_descriptions);
	auto result = make_uniq<ScalarFunctionCatalogEntry>(catalog, schema, info);
	result->comment = comment;
	result->tags = tags;
	return result;
}

} // namespace duckdb
