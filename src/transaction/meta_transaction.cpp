#include "duckdb/transaction/meta_transaction.hpp"

#include "duckdb/common/exception/transaction_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/uuid.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/transaction/transaction_manager.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/main/secret/secret_storage.hpp"

namespace duckdb {

MetaTransaction::MetaTransaction(DatabaseInstance &db, shared_ptr<AttachedDatabase> temporary_objects_p,
                                 timestamp_t start_timestamp_p, transaction_t transaction_id_p)
    : start_timestamp(start_timestamp_p), global_transaction_id(transaction_id_p), transaction_validity(db),
      start_rename_count(db.GetDatabaseManager().GetRenameCount()), modified_database(nullptr), is_read_only(false),
      temporary_objects(std::move(temporary_objects_p)), finished(false) {
}

MetaTransaction::~MetaTransaction() = default;

MetaTransaction &MetaTransaction::Get(ClientContext &context) {
	return context.transaction.ActiveTransaction();
}

ValidChecker &ValidChecker::Get(MetaTransaction &transaction) {
	return transaction.transaction_validity;
}

Transaction &Transaction::Get(ClientContext &context, AttachedDatabase &db) {
	auto &meta_transaction = MetaTransaction::Get(context);
	return meta_transaction.GetTransaction(context, db);
}

optional_ptr<Transaction> Transaction::TryGet(ClientContext &context, AttachedDatabase &db) {
	auto &meta_transaction = MetaTransaction::Get(context);
	return meta_transaction.TryGetTransaction(db);
}

#ifdef DEBUG
static void VerifyAllTransactionsUnique(AttachedDatabase &db, vector<reference<AttachedDatabase>> &all_transactions) {
	for (auto &tx : all_transactions) {
		if (RefersToSameObject(db, tx.get())) {
			throw InternalException("Database is already present in all_transactions");
		}
	}
}
#endif

optional_ptr<Transaction> MetaTransaction::TryGetTransaction(AttachedDatabase &db) {
	lock_guard<mutex> guard(lock);
	auto entry = transactions.find(db);
	if (entry == transactions.end()) {
		return nullptr;
	} else {
		return &entry->second.transaction;
	}
}

Transaction &MetaTransaction::GetTransaction(ClientContext &context, AttachedDatabase &db) {
	if (ValidChecker::IsInvalidated(db)) {
		throw IOException("%s", ValidChecker::InvalidatedMessage(db));
	}
	lock_guard<mutex> guard(lock);
	auto entry = transactions.find(db);
	if (entry == transactions.end()) {
		auto shared_db = db.shared_from_this();
		// another connection can rename the database while it starts
		const auto name = db.GetName();
		unique_lock<mutex> database_guard(referenced_database_lock);
		// a refused database gets no transaction
		VerifyDatabaseName(db, name);
		database_guard.unlock();
		auto &new_transaction = db.GetTransactionManager().StartTransaction(context.GetContext(), *this);
		// a database that could not start is not used
		database_guard.lock();
		AddDatabase(shared_db, name);
#ifdef DEBUG
		VerifyAllTransactionsUnique(db, all_transactions);
#endif
		// Rollback looks every entry of all_transactions up in transactions, so the two must not get out of sync:
		// reserve first, then insert, so that a failing allocation happens before either is modified and the
		// push_back that follows cannot allocate.
		all_transactions.reserve(all_transactions.size() + 1);
		transactions.insert(make_pair(reference<AttachedDatabase>(db), TransactionReference(new_transaction)));
		all_transactions.push_back(db);

		return new_transaction;
	} else {
		return entry->second.transaction;
	}
}

void MetaTransaction::RemoveTransaction(AttachedDatabase &db) {
	auto entry = transactions.find(db);
	if (entry == transactions.end()) {
		throw InternalException("MetaTransaction::RemoveTransaction called but meta transaction did not have a "
		                        "transaction for this database");
	}
	transactions.erase(entry);
	for (idx_t i = 0; i < all_transactions.size(); i++) {
		auto &db_entry = all_transactions[i];
		if (RefersToSameObject(db_entry.get(), db)) {
			all_transactions.erase_at(i);
			break;
		}
	}
}

void MetaTransaction::SetReadOnly() {
	lock_guard<mutex> guard(modification_lock);
	if (modified_database) {
		throw InternalException("Cannot set MetaTransaction to read only - modifications have already been made");
	}
	this->is_read_only = true;
}

bool MetaTransaction::IsReadOnly() const {
	return is_read_only;
}

Transaction &Transaction::Get(ClientContext &context, Catalog &catalog) {
	return Transaction::Get(context, catalog.GetAttached());
}

ErrorData MetaTransaction::Commit(ClientContext &context) {
	ErrorData error;
#ifdef DEBUG
	reference_set_t<AttachedDatabase> committed_tx;
#endif
	// commit transactions in reverse order
	for (idx_t i = all_transactions.size(); i > 0; i--) {
		auto &db = all_transactions[i - 1].get();
		auto entry = transactions.find(db);
		if (entry == transactions.end()) {
			throw InternalException("Could not find transaction corresponding to database in MetaTransaction");
		}

#ifdef DEBUG
		auto already_committed = committed_tx.insert(db).second == false;
		if (already_committed) {
			throw InternalException("All databases inside all_transactions should be unique, invariant broken!");
		}
#endif

		auto &transaction_manager = db.GetTransactionManager();
		auto &transaction_ref = entry->second;
		if (ValidChecker::IsInvalidated(db)) {
			error.Merge(ErrorData(IOException("%s", ValidChecker::InvalidatedMessage(db))));
			continue;
		}
		if (transaction_ref.state != TransactionState::UNCOMMITTED) {
			continue;
		}
		auto &transaction = transaction_ref.transaction;
		try {
			if (!error.HasError()) {
				// Commit the transaction.
				error = db.ScopeFatalError(transaction_manager.CommitTransaction(context, transaction));
				transaction_ref.state = error.HasError() ? TransactionState::ROLLED_BACK : TransactionState::COMMITTED;
			} else {
				// Rollback due to previous error.
				transaction_manager.RollbackTransaction(context, transaction);
				transaction_ref.state = TransactionState::ROLLED_BACK;
			}
		} catch (std::exception &ex) {
			error.Merge(db.ScopeFatalError(ErrorData(ex)));
			transaction_ref.state = TransactionState::ROLLED_BACK;
		}
	}
	return error;
}

void MetaTransaction::Rollback(ClientContext &context) {
	// Rollback all transactions in reverse order.
	ErrorData error;
	for (idx_t i = all_transactions.size(); i > 0; i--) {
		auto &db = all_transactions[i - 1].get();
		auto &transaction_manager = db.GetTransactionManager();
		auto entry = transactions.find(db);
		D_ASSERT(entry != transactions.end());
		auto &transaction_ref = entry->second;
		if (ValidChecker::IsInvalidated(db)) {
			error.Merge(ErrorData(IOException("%s", ValidChecker::InvalidatedMessage(db))));
			continue;
		}
		if (transaction_ref.state != TransactionState::UNCOMMITTED) {
			continue;
		}
		try {
			auto &transaction = transaction_ref.transaction;
			transaction_manager.RollbackTransaction(context, transaction);
		} catch (std::exception &ex) {
			error.Merge(db.ScopeFatalError(ErrorData(ex)));
		}
		transaction_ref.state = TransactionState::ROLLED_BACK;
	}
	if (error.HasError()) {
		error.Throw();
	}
}

string MetaTransaction::ShareTransaction() {
	lock_guard<mutex> guard(shared_lock);
	if (share_id.empty()) {
		// the identifier grants access to the transaction, so it must not be predictable
		share_id = UUID::ToString(UUIDv4::GenerateRandomUUID());
	}
	return share_id;
}

string MetaTransaction::GetShareId() {
	lock_guard<mutex> guard(shared_lock);
	return share_id;
}

bool MetaTransaction::Join(bool inherited) {
	lock_guard<mutex> guard(shared_lock);
	if (finished) {
		return false;
	}
	participants++;
	if (inherited) {
		inherited_participants++;
	}
	return true;
}

MetaTransaction::LeaveResult MetaTransaction::Leave(bool commit, bool inherited) {
	lock_guard<mutex> guard(shared_lock);
	D_ASSERT(participants > 0);
	D_ASSERT(!inherited || inherited_participants > 0);
	if (!commit) {
		rollback_vote = true;
	}
	participants--;
	if (inherited) {
		inherited_participants--;
	}
	LeaveResult result;
	result.last = participants == 0;
	result.orphaned = !inherited && !result.last && participants == inherited_participants;
	if (result.orphaned) {
		// the inheriting connections cannot end the transaction on their own: it is rolled back once they leave
		rollback_vote = true;
	}
	result.commit = !rollback_vote;
	// a transaction that only inheriting connections are in is rolled back
	D_ASSERT(!inherited || !result.last || !result.commit);
	if (result.last) {
		finished = true;
	}
	return result;
}

void MetaTransaction::Finalize(ClientContext &context) {
	// Try to checkpoint any attached databases potentially still held by this transaction.
	for (auto &database : referenced_databases) {
		// If the use count is down to one, then we already detached the database.
		// That means new transactions can no longer obtain a shared pointer to it.
		AttachedDatabase::InvokeCloseIfLastReference(database.second, context);
	}
}

optional_ptr<AttachedDatabase> MetaTransaction::GetReferencedDatabase(const Identifier &name, transaction_t query) {
	lock_guard<mutex> guard(referenced_database_lock);
	auto entry = used_databases.find(name);
	if (entry != used_databases.end() && entry->second.use != DatabaseNameUse::RESERVED) {
		entry->second.last_query = MaxValue(entry->second.last_query, query);
		return entry->second.get();
	}
	return nullptr;
}

bool MetaTransaction::KeepDatabaseName(const Identifier &name, optional_ptr<AttachedDatabase> database,
                                       transaction_t query) {
	lock_guard<mutex> guard(referenced_database_lock);
	auto entry = used_databases.find(name);
	if (entry != used_databases.end()) {
		entry->second.last_query = MaxValue(entry->second.last_query, query);
		return database && RefersToSameObject(entry->second.get(), *database);
	}
	if (database && referenced_databases.find(*database) != referenced_databases.end()) {
		auto last_query = last_listing;
		for (auto &used : used_databases) {
			if (RefersToSameObject(used.second.get(), *database)) {
				last_query = MaxValue(last_query, used.second.last_query);
			}
		}
		// once a query has reached the database it can be DuckDB that looks it up by its current name
		auto use = last_query < query ? DatabaseNameUse::LATER : DatabaseNameUse::RESERVED;
		used_databases.emplace(name, NamedDatabase(*database, use, query));
	}
	return true;
}

void MetaTransaction::ReachAllDatabases(transaction_t query) {
	lock_guard<mutex> guard(referenced_database_lock);
	last_listing = MaxValue(last_listing, query);
}

shared_ptr<AttachedDatabase> MetaTransaction::GetReferencedDatabaseOwning(const Identifier &name) {
	lock_guard<mutex> guard(referenced_database_lock);
	for (auto &entry : referenced_databases) {
		if (entry.first.get().name == name) {
			return entry.second;
		}
	}
	return nullptr;
}

void MetaTransaction::DetachDatabase(AttachedDatabase &database) {
	lock_guard<mutex> guard(referenced_database_lock);
	used_databases.erase(database.GetName());
	for (auto &entry : used_databases) {
		if (entry.second.use == DatabaseNameUse::LATER && RefersToSameObject(entry.second.get(), database)) {
			// a name that the database had in between does not lead to it any more
			entry.second.use = DatabaseNameUse::RESERVED;
		}
	}
	detached_databases.insert(database.oid);
}

void MetaTransaction::RenameDatabase(shared_ptr<AttachedDatabase> &database, const Identifier &old_name) {
	lock_guard<mutex> guard(referenced_database_lock);
	auto &new_name = database->GetName();
	// the transaction can have used the name for another database before
	used_databases.erase(new_name);
	// a name that the database had in between is free again
	auto old_entry = used_databases.find(old_name);
	if (old_entry != used_databases.end() && old_entry->second.use != DatabaseNameUse::FIRST &&
	    RefersToSameObject(old_entry->second.get(), *database)) {
		used_databases.erase(old_entry);
	}
	if (referenced_databases.find(*database) != referenced_databases.end()) {
		used_databases.emplace(new_name, NamedDatabase(*database, DatabaseNameUse::LATER, 0));
	} else if (!GetRenamedDatabases(new_name).empty()) {
		// a database of the transaction can have kept the name when another connection detached it
		UseDatabaseInternal(database);
	}
}

AttachedDatabase &MetaTransaction::UseDatabase(shared_ptr<AttachedDatabase> &database, transaction_t query) {
	lock_guard<mutex> guard(referenced_database_lock);
	return UseDatabaseInternal(database, query);
}

bool MetaTransaction::CanUseDatabase(AttachedDatabase &database) {
	lock_guard<mutex> guard(referenced_database_lock);
	auto entry = used_databases.find(database.GetName());
	return entry == used_databases.end() || RefersToSameObject(entry->second.get(), database);
}

void MetaTransaction::UseListedDatabases(vector<shared_ptr<AttachedDatabase>> &databases) {
	lock_guard<mutex> guard(referenced_database_lock);
	identifier_map_t<optional_ptr<AttachedDatabase>> renamed_databases;
	bool has_renamed_databases = false;
	for (auto &database : databases) {
		auto &name = database->GetName();
		optional_ptr<AttachedDatabase> named;
		auto used_entry = used_databases.find(name);
		if (used_entry != used_databases.end()) {
			named = used_entry->second.get();
		} else if (referenced_databases.find(*database) == referenced_databases.end()) {
			if (!has_renamed_databases) {
				// only a database that is new to the transaction can have the name of a renamed one
				renamed_databases = GetRenamedDatabases(nullptr);
				has_renamed_databases = true;
			}
			auto renamed = renamed_databases.find(name);
			if (renamed != renamed_databases.end()) {
				named = renamed->second;
			}
		}
		if (named && !RefersToSameObject(*named, *database)) {
			throw TransactionException(
			    "Database name %s was already used by a different database in this transaction - commit or roll back "
			    "the transaction to list the database that has the name now",
			    name);
		}
		UseDatabaseInternal(database);
	}
}

AttachedDatabase &MetaTransaction::UseDatabaseInternal(shared_ptr<AttachedDatabase> &database, transaction_t query) {
	auto &db_ref = *database;
	VerifyDatabaseName(db_ref, db_ref.GetName());
	AddDatabase(database, db_ref.GetName(), query);
	return db_ref;
}

void MetaTransaction::VerifyDatabaseName(AttachedDatabase &database, const Identifier &name) {
	if (referenced_databases.find(database) == referenced_databases.end() &&
	    used_databases.find(name) != used_databases.end()) {
		// e.g. a database was detached and another one attached under the same name in this transaction
		throw TransactionException(
		    "Database name %s was already used by a different database in this transaction - commit or roll back "
		    "the transaction before using the name for another database",
		    name);
	}
}

void MetaTransaction::AddDatabase(shared_ptr<AttachedDatabase> &database, const Identifier &name, transaction_t query) {
	if (referenced_databases.emplace(reference<AttachedDatabase>(*database), database).second) {
		used_databases.emplace(name, NamedDatabase(*database, DatabaseNameUse::FIRST, query));
	}
}

identifier_map_t<optional_ptr<AttachedDatabase>>
MetaTransaction::GetRenamedDatabases(optional_ptr<const Identifier> name) {
	identifier_map_t<optional_ptr<AttachedDatabase>> result;
	for (auto &entry : used_databases) {
		auto &database = entry.second.get();
		if (detached_databases.count(database.oid) || (name && !(database.GetName() == *name))) {
			continue;
		}
		auto renamed = result.emplace(database.GetName(), &database);
		if (!renamed.second && renamed.first->second && !RefersToSameObject(*renamed.first->second, database)) {
			// null marks a name that two databases of the transaction have
			renamed.first->second = nullptr;
		}
	}
	return result;
}

optional_ptr<AttachedDatabase> MetaTransaction::GetRenamedDatabase(const Identifier &name,
                                                                   optional_ptr<AttachedDatabase> attached) {
	lock_guard<mutex> guard(referenced_database_lock);
	if (attached && referenced_databases.find(*attached) != referenced_databases.end()) {
		// the transaction uses the database that is attached under the name
		return nullptr;
	}
	// the database manager decides when two databases of the transaction have the name
	auto renamed_databases = GetRenamedDatabases(name);
	auto renamed = renamed_databases.find(name);
	return renamed == renamed_databases.end() ? nullptr : renamed->second;
}

void MetaTransaction::ModifyDatabase(ClientContext &context, AttachedDatabase &db,
                                     DatabaseModificationType modification) {
	lock_guard<mutex> guard(modification_lock);
	// Temporary objects are private to the connection, so a read-only transaction may still write them
	if (IsReadOnly() && !db.IsTemporary()) {
		throw TransactionException("Cannot write to database %s - transaction is launched in read-only mode",
		                           db.GetName());
	}
	auto &transaction = GetTransaction(context, db);
	if (transaction.IsReadOnly()) {
		transaction.SetReadWrite();
	}
	transaction.SetModifications(modification);
	if (db.IsSystem() || db.IsTemporary()) {
		// we can always modify the system and temp databases
		return;
	}
	if (!modified_database) {
		modified_database = &db;
		return;
	}
	if (&db != modified_database.get()) {
		throw TransactionException(
		    "Attempting to write to database %s in a transaction that has already modified database %s - a "
		    "single transaction can only write to a single attached database.",
		    db.GetName(), modified_database->GetName());
	}
}

} // namespace duckdb
