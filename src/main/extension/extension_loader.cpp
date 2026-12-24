#include "duckdb/main/extension/extension_loader.hpp"

#include "duckdb/common/error_data.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/parser/parsed_data/create_aggregate_function_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_copy_function_info.hpp"
#include "duckdb/parser/parsed_data/create_pragma_function_info.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/parser/parsed_data/create_window_function_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_function_catalog_entry.hpp"
#include "duckdb/parser/parsed_data/create_collation_info.hpp"
#include "duckdb/main/extension_install_info.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/secret/secret_manager.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/profiler/metrics_manager.hpp"

#include "duckdb/main/extension_callback_manager.hpp"
#include "re2/re2.h"

namespace duckdb {

ExtensionLoader::ExtensionLoader(const ExtensionActiveLoad &load_info)
    : db(load_info.db), extension_info(load_info.info) {
	loader_info.extension_name = load_info.extension_name;
	loader_info.extension_alias = load_info.alias;
}

ExtensionLoader::ExtensionLoader(DatabaseInstance &db, const string &name) : db(db) {
	loader_info.extension_name = Identifier(name);
}

DatabaseInstance &ExtensionLoader::GetDatabaseInstance() const {
	return db;
}

void ExtensionLoader::SetDescription(const string &description) {
	loader_info.extension_description = description;
}

void ExtensionLoader::UseDedicatedSchemaForExtension(const Identifier &extension_schema_name) {
	CreateSchema(extension_schema_name);
	UseDefaultSchema(extension_schema_name);
	AddSchemaToSearchPath(extension_schema_name);
}

void ExtensionLoader::UseDedicatedSchemaForExtension() {
	auto registered_ext_name = GetRegisteredExtensionName();
	UseDedicatedSchemaForExtension(registered_ext_name);
}

void ExtensionLoader::CreateSchema(const Identifier &name) const {
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);

	CreateSchemaInfo info;
	info.SetQualifiedName(QualifiedName(info.GetQualifiedName().Catalog(), name, info.GetQualifiedName().Name()));
	info.internal = true;
	// TODO; we can give the user more control here
	info.on_conflict = OnCreateConflict::ERROR_ON_CONFLICT;
	system_catalog.CreateSchema(data, info);
}

void ExtensionLoader::UseDefaultSchema(const Identifier &name) {
	if (loader_info.extension_schema != DEFAULT_SCHEMA && name != DEFAULT_SCHEMA &&
	    loader_info.extension_schema != name) {
		throw InvalidInputException("Cannot set extension schema to %s, schema is already set to %s", name,
		                            loader_info.extension_schema);
	}
	if (name == "pg_catalog") {
		throw InvalidInputException("Cannot set default extension schema to %s", name);
	}
	if (name == DEFAULT_SCHEMA) {
		loader_info.extension_schema = Identifier::DefaultSchema();
		return;
	}
	loader_info.extension_schema = name;
}

void ExtensionLoader::AddSchemaToSearchPath(const Identifier &schema_name) const {
	// adds an explicitly set extension schema to the search path
	if (loader_info.extension_schema != schema_name || schema_name == DEFAULT_SCHEMA ||
	    loader_info.extension_schema == DEFAULT_SCHEMA) {
		throw InvalidInputException("Cannot add schema %s to search path, first set the extension schema explicitly "
		                            "with UseDefaultSchema()",
		                            schema_name);
	}

	// check if schema already exists in the system catalog
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	auto schema = system_catalog.GetSchema(data, schema_name, OnEntryNotFound::RETURN_NULL);
	if (!schema) {
		throw InvalidInputException("Cannot add schema %s to search path: schema does not exist. "
		                            "Call CreateExtensionSchema() first.",
		                            schema_name);
	}

	// TODO: remove extension schema from search path if loading extension failed
	ExtensionCallbackManager::Get(db).AddExtensionSchema(loader_info.extension_schema);
}

void ExtensionLoader::RefreshSearchPath(ClientContext &context) {
	ClientData::Get(context).catalog_search_path->RefreshSetPaths();
}

void ExtensionLoader::FinalizeLoad() {
	// Set extension description, if provided
	if (!loader_info.extension_description.empty() && extension_info) {
		auto info = make_uniq<ExtensionLoadedInfo>();
		info->description = loader_info.extension_description;
		extension_info->load_info = std::move(info);
	}
}

void ExtensionLoader::RegisterFunction(ScalarFunction function) {
	ScalarFunctionSet set {function.name};
	set.AddFunction(std::move(function));
	RegisterFunction(std::move(set));
}

void ExtensionLoader::RegisterFunction(ScalarFunctionSet function) {
	CreateScalarFunctionInfo info(std::move(function));
	info.SetQualifiedName(
	    QualifiedName(info.GetQualifiedName().Catalog(), loader_info.extension_schema, info.GetQualifiedName().Name()));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	RegisterFunction(std::move(info));
}

void ExtensionLoader::RegisterFunction(CreateScalarFunctionInfo function) {
	D_ASSERT(!function.functions.name.empty());
	function.extension_name = GetRegisteredExtensionName();
	if (function.GetQualifiedName().Schema() == DEFAULT_SCHEMA) {
		function.SetQualifiedName(QualifiedName(function.GetQualifiedName().Catalog(), loader_info.extension_schema,
		                                        function.GetQualifiedName().Name()));
	}
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	system_catalog.CreateFunction(data, function);
}

void ExtensionLoader::RegisterFunction(AggregateFunction function) {
	AggregateFunctionSet set {function.name};
	set.AddFunction(std::move(function));
	RegisterFunction(std::move(set));
}

void ExtensionLoader::RegisterFunction(AggregateFunctionSet function) {
	CreateAggregateFunctionInfo info(std::move(function));
	info.SetQualifiedName(
	    QualifiedName(info.GetQualifiedName().Catalog(), loader_info.extension_schema, info.GetQualifiedName().Name()));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	RegisterFunction(std::move(info));
}

void ExtensionLoader::RegisterFunction(CreateAggregateFunctionInfo function) {
	D_ASSERT(!function.functions.name.empty());
	if (function.GetQualifiedName().Schema() == DEFAULT_SCHEMA) {
		function.SetQualifiedName(QualifiedName(function.GetQualifiedName().Catalog(), loader_info.extension_schema,
		                                        function.GetQualifiedName().Name()));
	}
	function.extension_name = GetRegisteredExtensionName();
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	system_catalog.CreateFunction(data, function);
}

void ExtensionLoader::RegisterFunction(WindowFunction function) {
	WindowFunctionSet set {function.name};
	set.AddFunction(std::move(function));
	RegisterFunction(std::move(set));
}

void ExtensionLoader::RegisterFunction(WindowFunctionSet function) {
	CreateWindowFunctionInfo info(std::move(function));
	info.SetQualifiedName(
	    QualifiedName(info.GetQualifiedName().Catalog(), loader_info.extension_schema, info.GetQualifiedName().Name()));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	RegisterFunction(std::move(info));
}

void ExtensionLoader::RegisterFunction(CreateWindowFunctionInfo function) {
	D_ASSERT(!function.functions.name.empty());
	if (function.GetQualifiedName().Schema() == DEFAULT_SCHEMA) {
		function.SetQualifiedName(QualifiedName(function.GetQualifiedName().Catalog(), loader_info.extension_schema,
		                                        function.GetQualifiedName().Name()));
	}
	function.extension_name = GetRegisteredExtensionName();
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	system_catalog.CreateFunction(data, function);
}

void ExtensionLoader::RegisterFunction(CreateSecretFunction function) {
	D_ASSERT(!function.secret_type.empty());
	auto &config = DBConfig::GetConfig(db);
	config.secret_manager->RegisterSecretFunction(std::move(function), OnCreateConflict::ERROR_ON_CONFLICT);
}

void ExtensionLoader::RegisterFunction(TableFunction function) {
	TableFunctionSet set {function.name};
	set.AddFunction(std::move(function));
	RegisterFunction(std::move(set));
}

void ExtensionLoader::RegisterFunction(TableFunctionSet function) {
	D_ASSERT(!function.name.empty());
	CreateTableFunctionInfo info(std::move(function));
	info.SetQualifiedName(
	    QualifiedName(info.GetQualifiedName().Catalog(), loader_info.extension_schema, info.GetQualifiedName().Name()));
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	RegisterFunction(std::move(info));
}

void ExtensionLoader::RegisterFunction(CreateTableFunctionInfo info) {
	D_ASSERT(!info.functions.name.empty());
	info.extension_name = GetRegisteredExtensionName();
	if (info.GetQualifiedName().Schema() == DEFAULT_SCHEMA) {
		info.SetQualifiedName(QualifiedName(info.GetQualifiedName().Catalog(), loader_info.extension_schema,
		                                    info.GetQualifiedName().Name()));
	}
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	system_catalog.CreateFunction(data, info);
}

void ExtensionLoader::RegisterFunction(PragmaFunction function) {
	D_ASSERT(!function.name.empty());
	PragmaFunctionSet set {function.name};
	set.AddFunction(std::move(function));
	RegisterFunction(std::move(set));
}

void ExtensionLoader::RegisterFunction(PragmaFunctionSet function) {
	D_ASSERT(!function.name.empty());
	RegisterFunction(CreatePragmaFunctionInfo(std::move(function)));
}

void ExtensionLoader::RegisterFunction(CreatePragmaFunctionInfo info) {
	D_ASSERT(!info.functions.name.empty());
	info.extension_name = GetRegisteredExtensionName();
	if (info.GetQualifiedName().Schema() == DEFAULT_SCHEMA) {
		info.SetQualifiedName(QualifiedName(info.GetQualifiedName().Catalog(), loader_info.extension_schema,
		                                    info.GetQualifiedName().Name()));
	}
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	system_catalog.CreatePragmaFunction(data, info);
}

void ExtensionLoader::RegisterFunction(CopyFunction function) {
	CreateCopyFunctionInfo info(std::move(function));
	info.extension_name = GetRegisteredExtensionName();
	info.SetQualifiedName(
	    QualifiedName(info.GetQualifiedName().Catalog(), loader_info.extension_schema, info.GetQualifiedName().Name()));
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	system_catalog.CreateCopyFunction(data, info);
}

void ExtensionLoader::RegisterFunction(CreateMacroInfo &info) {
	info.extension_name = GetRegisteredExtensionName();
	if (info.GetQualifiedName().Schema() == DEFAULT_SCHEMA) {
		info.SetQualifiedName(QualifiedName(info.GetQualifiedName().Catalog(), loader_info.extension_schema,
		                                    info.GetQualifiedName().Name()));
	}
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	system_catalog.CreateFunction(data, info);
}

void ExtensionLoader::RegisterCollation(CreateCollationInfo &info) {
	info.extension_name = GetRegisteredExtensionName();
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	if (info.GetQualifiedName().Schema() == DEFAULT_SCHEMA) {
		info.SetQualifiedName(QualifiedName(info.GetQualifiedName().Catalog(), loader_info.extension_schema,
		                                    info.GetQualifiedName().Name()));
	}
	info.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
	system_catalog.CreateCollation(data, info);

	// Also register as a function for serialisation
	CreateScalarFunctionInfo finfo(info.function);
	finfo.extension_name = GetRegisteredExtensionName();
	finfo.SetQualifiedName(QualifiedName(finfo.GetQualifiedName().Catalog(), loader_info.extension_schema,
	                                     finfo.GetQualifiedName().Name()));
	finfo.on_conflict = OnCreateConflict::IGNORE_ON_CONFLICT;
	system_catalog.CreateFunction(data, finfo);
}

void ExtensionLoader::RegisterCoordinateSystem(CreateCoordinateSystemInfo &info) {
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	system_catalog.CreateCoordinateSystem(data, info);
}

//! Other connections can be binding the function, so an entry that has the new overloads replaces its entry
static void AddOverloadsToEntry(DatabaseInstance &db, CreateFunctionInfo &info) {
	info.on_conflict = OnCreateConflict::ALTER_ON_CONFLICT;
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	try {
		system_catalog.CreateFunction(data, info);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		if (error.Type() != ExceptionType::TRANSACTION) {
			throw;
		}
		throw InvalidInputException("Cannot add overloads to function %s: a transaction of a connection created or "
		                            "changed the function, which an extension cannot alter, or another alter of "
		                            "the function came first",
		                            info.GetFunctionName());
	}
}

//! Without a transaction nothing keeps an entry from the cleanup of a commit, which takes this lock
static unique_lock<mutex> LockSystemCatalog(DatabaseInstance &db) {
	return unique_lock<mutex>(Catalog::GetSystemCatalog(db).Cast<DuckCatalog>().GetWriteLock());
}

void ExtensionLoader::AddFunctionOverload(ScalarFunction function) {
	ScalarFunctionSet set {function.name};
	set.AddFunction(std::move(function));
	AddFunctionOverload(std::move(set));
}

void ExtensionLoader::AddFunctionOverload(ScalarFunctionSet functions) { // NOLINT
	D_ASSERT(!functions.name.empty());
	Identifier alias_of;
	{
		auto guard = LockSystemCatalog(db);
		// throws if the function does not exist
		alias_of = GetFunction(functions.name).alias_of;
	}
	if (functions.functions.empty()) {
		return;
	}
	CreateScalarFunctionInfo info(std::move(functions));
	// the function stays the alias that it is
	info.alias_of = alias_of;
	AddOverloadsToEntry(db, info);
}

void ExtensionLoader::AddFunctionOverload(TableFunctionSet functions) { // NOLINT
	Identifier alias_of;
	{
		auto guard = LockSystemCatalog(db);
		// throws if the function does not exist
		alias_of = GetTableFunction(functions.name).alias_of;
	}
	if (functions.functions.empty()) {
		return;
	}
	CreateTableFunctionInfo info(std::move(functions));
	// the function stays the alias that it is
	info.alias_of = alias_of;
	AddOverloadsToEntry(db, info);
}

static optional_ptr<CatalogEntry> TryGetEntry(DatabaseInstance &db, const Identifier &name, CatalogType type) {
	D_ASSERT(!name.empty());
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	auto &schema = system_catalog.GetSchema(data, Identifier::DefaultSchema());
	return schema.GetEntry(data, type, name);
}

optional_ptr<CatalogEntry> ExtensionLoader::TryGetFunction(const Identifier &name) {
	return TryGetEntry(db, name, CatalogType::SCALAR_FUNCTION_ENTRY);
}

ScalarFunctionCatalogEntry &ExtensionLoader::GetFunction(const Identifier &name) {
	auto catalog_entry = TryGetFunction(name);
	if (!catalog_entry) {
		throw InvalidInputException("Function with name %s not found in ExtensionLoader::GetFunction", name);
	}
	return catalog_entry->Cast<ScalarFunctionCatalogEntry>();
}

optional_ptr<CatalogEntry> ExtensionLoader::TryGetTableFunction(const Identifier &name) {
	return TryGetEntry(db, name, CatalogType::TABLE_FUNCTION_ENTRY);
}

TableFunctionCatalogEntry &ExtensionLoader::GetTableFunction(const Identifier &name) {
	auto catalog_entry = TryGetTableFunction(name);
	if (!catalog_entry) {
		throw InvalidInputException("Function with name %s not found in ExtensionLoader::GetTableFunction", name);
	}
	return catalog_entry->Cast<TableFunctionCatalogEntry>();
}

void ExtensionLoader::RegisterType(string type_name, LogicalType type, bind_logical_type_function_t bind_modifiers) {
	D_ASSERT(!type_name.empty());
	CreateTypeInfo info(std::move(type_name), std::move(type), bind_modifiers);
	RegisterType(info);
}

void ExtensionLoader::RegisterType(string type_name, LogicalType type, TypeConstructorSet constructors) {
	D_ASSERT(!type_name.empty());
	CreateTypeInfo info(std::move(type_name), std::move(type), std::move(constructors));
	RegisterType(info);
}

void ExtensionLoader::RegisterType(CreateTypeInfo &info) {
	info.temporary = true;
	info.internal = true;
	info.extension_name = GetRegisteredExtensionName();
	info.SetQualifiedName(
	    QualifiedName(info.GetQualifiedName().Catalog(), loader_info.extension_schema, info.GetQualifiedName().Name()));
	auto &system_catalog = Catalog::GetSystemCatalog(db);
	auto data = CatalogTransaction::GetSystemTransaction(db);
	system_catalog.CreateType(data, info);
}

void ExtensionLoader::RegisterSecretType(SecretType secret_type) {
	auto &config = DBConfig::GetConfig(db);
	config.secret_manager->RegisterSecretType(secret_type);
}

void ExtensionLoader::RegisterCastFunction(const LogicalType &source, const LogicalType &target,
                                           bind_cast_function_t bind_function, int64_t implicit_cast_cost) {
	auto &config = DBConfig::GetConfig(db);
	auto &casts = config.GetCastFunctions();
	casts.RegisterCastFunction(source, target, bind_function, implicit_cast_cost);
}

void ExtensionLoader::RegisterCastFunction(const LogicalType &source, const LogicalType &target, BoundCastInfo function,
                                           int64_t implicit_cast_cost) {
	auto &config = DBConfig::GetConfig(db);
	auto &casts = config.GetCastFunctions();
	casts.RegisterCastFunction(source, target, std::move(function), implicit_cast_cost);
}

void ExtensionLoader::RegisterCombineTypesRule(CombineTypesRule rule) {
	DBConfig::GetConfig(db).GetCastFunctions().RegisterCombineTypesRule(rule);
}

void ExtensionLoader::RegisterMetric(MetricInfo info) {
	MetricsManager::Get(db).RegisterMetric(std::move(info));
}

} // namespace duckdb
