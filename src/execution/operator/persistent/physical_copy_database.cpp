#include "duckdb/execution/operator/persistent/physical_copy_database.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_schema_info.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_type_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/catalog_name_stripper.hpp"
#include "duckdb/parser/parsed_data/create_index_info.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/execution/index/unbound_index.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/table/data_table_info.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/transaction/duck_transaction.hpp"

namespace duckdb {

PhysicalCopyDatabase::PhysicalCopyDatabase(PhysicalPlan &physical_plan, vector<LogicalType> types,
                                           idx_t estimated_cardinality, unique_ptr<CopyDatabaseInfo> info_p)
    : PhysicalOperator(physical_plan, PhysicalOperatorType::COPY_DATABASE, std::move(types), estimated_cardinality),
      info(std::move(info_p)) {
}

PhysicalCopyDatabase::~PhysicalCopyDatabase() {
}

//! Fails the copy when the bind of a view changed a database that the transaction only reads
static void VerifyBindChangedNothing(ClientContext &context, const CreateViewInfo &view) {
	for (auto &db : DatabaseManager::Get(context).GetDatabases(context)) {
		if (db->IsSystem() || db->IsTemporary()) {
			continue;
		}
		auto transaction = Transaction::TryGet(context, *db);
		if (!transaction || !transaction->IsReadOnly() || !transaction->IsDuckTransaction()) {
			continue;
		}
		if (transaction->Cast<DuckTransaction>().ChangesMade()) {
			throw TransactionException("Cannot copy view %s, the bind of its query changed database %s that the copy "
			                           "only reads",
			                           view.GetQualifiedName().Name(), db->GetName());
		}
	}
}

//! Binds the copy of a stored view as a view of the target, false for a view that does not bind there yet
static bool BindCopiedView(ClientContext &context, Catalog &catalog, unique_ptr<CreateInfo> &info) {
	auto bound = info->Copy();
	auto &bound_view = bound->Cast<CreateViewInfo>();
	bool is_bound = true;
	try {
		Binder::CreateBinder(context)->BindCreateViewInfo(catalog, bound_view, true);
	} catch (std::exception &ex) {
		auto type = ErrorData(ex).Type();
		if (type == ExceptionType::INTERNAL || type == ExceptionType::FATAL || type == ExceptionType::OUT_OF_MEMORY ||
		    type == ExceptionType::INTERRUPT) {
			throw;
		}
		is_bound = false;
	}
	// a bind can run a function that writes, no statement registers that write
	VerifyBindChangedNothing(context, bound_view);
	if (!is_bound) {
		return false;
	}
	// a view keeps its query when the bind would rename a column or a struct field
	auto &view = info->Cast<CreateViewInfo>();
	if (view.names.empty() || (bound_view.names == view.names && bound_view.types == view.types)) {
		info = std::move(bound);
	}
	return true;
}

//! Whether the query of a view names the catalog
static bool NamesCatalog(const CreateViewInfo &view, const Identifier &catalog_name) {
	auto stripped = view.query->node->Copy();
	CatalogNameStripper::Strip(*stripped, catalog_name);
	return !stripped->Equals(view.query->node.get());
}

//! Creates the copied views, a view that names the target is bound there
static void CreateCopiedViews(ClientContext &context, Catalog &catalog, vector<unique_ptr<CreateInfo>> &views) {
	// a schema with the name of the target cannot be told from the target in a name of a view
	auto named_like_schema = catalog.GetSchema(context, catalog.GetName(), OnEntryNotFound::RETURN_NULL);
	// a recorded dependency has to exist when its view is created, no view waits then
	bool in_order = false;
	for (auto &view : views) {
		in_order = in_order || !view->dependencies.Set().empty();
	}
	vector<unique_ptr<CreateInfo>> waiting;
	for (auto &view : views) {
		if (!named_like_schema && NamesCatalog(view->Cast<CreateViewInfo>(), catalog.GetName()) &&
		    !BindCopiedView(context, catalog, view) && !in_order) {
			waiting.push_back(std::move(view));
			continue;
		}
		catalog.CreateView(context, view->Cast<CreateViewInfo>());
	}
	// a view can read a view that the source lists behind it
	bool progress = !waiting.empty();
	while (progress) {
		progress = false;
		for (auto &view : waiting) {
			if (view && BindCopiedView(context, catalog, view)) {
				catalog.CreateView(context, view->Cast<CreateViewInfo>());
				view.reset();
				progress = true;
			}
		}
	}
	for (auto &view : waiting) {
		if (view) {
			catalog.CreateView(context, view->Cast<CreateViewInfo>());
		}
	}
}

//===--------------------------------------------------------------------===//
// Source
//===--------------------------------------------------------------------===//
SourceResultType PhysicalCopyDatabase::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                                       OperatorSourceInput &input) const {
	auto &catalog = Catalog::GetCatalog(context.client, info->target_database);
	vector<unique_ptr<CreateInfo>> views;
	for (auto &create_info : info->entries) {
		switch (create_info->type) {
		case CatalogType::SCHEMA_ENTRY:
			catalog.CreateSchema(context.client, create_info->Cast<CreateSchemaInfo>());
			break;
		case CatalogType::VIEW_ENTRY:
			views.push_back(std::move(create_info));
			break;
		case CatalogType::SEQUENCE_ENTRY:
			catalog.CreateSequence(context.client, create_info->Cast<CreateSequenceInfo>());
			break;
		case CatalogType::TYPE_ENTRY:
			catalog.CreateType(context.client, create_info->Cast<CreateTypeInfo>());
			break;
		case CatalogType::MACRO_ENTRY:
		case CatalogType::TABLE_MACRO_ENTRY:
			catalog.CreateFunction(context.client, create_info->Cast<CreateMacroInfo>());
			break;
		case CatalogType::TABLE_ENTRY: {
			auto binder = Binder::CreateBinder(context.client);
			auto bound_info = binder->BindCreateTableInfo(std::move(create_info));
			catalog.CreateTable(context.client, *bound_info);
			break;
		}
		case CatalogType::INDEX_ENTRY: {
			// Skip for now.
			break;
		}
		default:
			throw NotImplementedException("Entry type %s not supported in PhysicalCopyDatabase",
			                              CatalogTypeToString(create_info->type));
		}
	}

	CreateCopiedViews(context.client, catalog, views);

	// Create the indexes after table creation.
	for (auto &create_info : info->entries) {
		if (!create_info || create_info->type != CatalogType::INDEX_ENTRY) {
			continue;
		}
		auto index_entry = catalog.CreateIndex(context.client, create_info->Cast<CreateIndexInfo>());
		D_ASSERT(index_entry);

		auto &create_index_info = create_info->Cast<CreateIndexInfo>();
		// the table is in the schema of its index, which can be a nested one
		auto table_name = QualifiedName::FromCatalogSchema(
		    catalog.GetName(), create_index_info.GetQualifiedName().SchemaPath(), create_index_info.table);
		auto &table_entry = catalog.GetEntry<TableCatalogEntry>(context.client, table_name);
		auto &data_table = table_entry.GetStorage();

		IndexStorageInfo storage_info(create_index_info.GetIndexName());
		storage_info.options.emplace("v1_0_0_storage", false);
		auto unbound_index = make_uniq<UnboundIndex>(create_index_info.Copy(), std::move(storage_info),
		                                             data_table.GetTableIOManager(), catalog.GetAttached());
		data_table.AddIndex(std::move(unbound_index), index_entry->oid);

		// We add unbound indexes, so we immediately bind them.
		// Otherwise, WAL serialization fails due to unbound indexes.
		auto &data_table_info = *data_table.GetDataTableInfo();
		data_table_info.BindIndexes(context.client);
	}

	return SourceResultType::FINISHED;
}

} // namespace duckdb
