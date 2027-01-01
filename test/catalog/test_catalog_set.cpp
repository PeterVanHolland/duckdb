#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/catalog/catalog_set.hpp"
#include "duckdb/catalog/dependency_list.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "test_helpers.hpp"

#include <thread>

using namespace duckdb;

static bool CreateEntry(CatalogSet &set, CatalogTransaction transaction, const char *name) {
	auto entry = make_uniq<InCatalogEntry>(CatalogType::SECRET_ENTRY, set.GetCatalog(), Identifier(name));
	entry->internal = true;
	return set.CreateEntry(transaction, Identifier(name), std::move(entry), LogicalDependencyList());
}

static bool DropEntry(CatalogSet &set, CatalogTransaction transaction, const char *name) {
	return set.DropEntry(transaction, Identifier(name), false, true);
}

using callback_t = std::function<void(CatalogEntry &)>;
using scan_t = std::function<void(CatalogSet &, const CatalogTransaction &, const callback_t &)>;

static duckdb::vector<scan_t> GetScans() {
	return {[](CatalogSet &set, const CatalogTransaction &transaction, const callback_t &callback) {
		        set.Scan(transaction, callback);
	        },
	        [](CatalogSet &set, const CatalogTransaction &transaction, const callback_t &callback) {
		        set.ScanWithReturn(transaction, [&](CatalogEntry &entry) {
			        callback(entry);
			        return true;
		        });
	        },
	        [](CatalogSet &set, const CatalogTransaction &transaction, const callback_t &callback) {
		        set.ScanWithConflictDetection(transaction, callback, [](CatalogEntry &) {});
	        },
	        [](CatalogSet &set, const CatalogTransaction &transaction, const callback_t &callback) {
		        set.ScanWithPrefix(transaction, callback, Identifier(""));
	        }};
}

TEST_CASE("The system transaction sees and replaces what connections have committed", "[catalog]") {
	DuckDB db(nullptr);
	CatalogSet set(Catalog::GetSystemCatalog(*db.instance));
	const auto system_transaction = CatalogTransaction::GetSystemTransaction(*db.instance);
	REQUIRE(CreateEntry(set, system_transaction, "dropped"));

	// an older transaction keeps the replaced versions
	Connection older(db);
	older.BeginTransaction();
	CatalogTransaction::GetSystemCatalogTransaction(*older.context);

	Connection con(db);
	con.BeginTransaction();
	const auto transaction = CatalogTransaction::GetSystemCatalogTransaction(*con.context);
	REQUIRE(DropEntry(set, transaction, "dropped"));
	REQUIRE(CreateEntry(set, transaction, "created"));
	REQUIRE(set.GetEntry(system_transaction, Identifier("dropped")));
	REQUIRE(!set.GetEntry(system_transaction, Identifier("created")));
	con.Commit();
	REQUIRE(!set.GetEntry(system_transaction, Identifier("dropped")));
	REQUIRE(set.GetEntry(system_transaction, Identifier("created")));
	for (auto &scan : GetScans()) {
		duckdb::vector<Identifier> entries;
		scan(set, system_transaction, [&](CatalogEntry &entry) { entries.push_back(entry.name); });
		REQUIRE(entries == duckdb::vector<Identifier> {Identifier("created")});
	}

	REQUIRE(CreateEntry(set, system_transaction, "dropped"));
	REQUIRE(DropEntry(set, system_transaction, "created"));
}

#ifndef DUCKDB_NO_THREADS
TEST_CASE("A scan of the system transaction sees all changes of a commit or none", "[catalog]") {
	for (auto &scan : GetScans()) {
		DuckDB db(nullptr);
		auto &catalog = Catalog::GetSystemCatalog(*db.instance);
		auto &transaction_manager = DuckTransactionManager::Get(catalog.GetAttached());
		const auto system_transaction = CatalogTransaction::GetSystemTransaction(*db.instance);
		CatalogSet set(catalog);
		CatalogSet other_set(catalog);
		REQUIRE(CreateEntry(set, system_transaction, "a"));
		REQUIRE(CreateEntry(other_set, system_transaction, "a"));

		Connection con(db);
		con.BeginTransaction();
		const auto transaction = CatalogTransaction::GetSystemCatalogTransaction(*con.context);
		REQUIRE(DropEntry(set, transaction, "a"));
		REQUIRE(CreateEntry(set, transaction, "b"));
		REQUIRE(CreateEntry(other_set, transaction, "b"));

		// the commit has changed the first set and waits for the lock of the other one
		atomic<bool> locked {false};
		atomic<bool> unlock {false};
		std::thread other_scan([&]() {
			other_set.Scan(system_transaction, [&](CatalogEntry &) {
				locked = true;
				while (!unlock) {
					std::this_thread::yield();
				}
			});
		});
		while (!locked) {
			std::this_thread::yield();
		}
		std::thread commit([&]() { con.Commit(); });
		while (set.GetHeadEntry(Identifier("b"))->timestamp >= TRANSACTION_ID_START) {
			std::this_thread::yield();
		}

		// the commit ends while the scan is at its first entry
		const auto last_commit = transaction_manager.GetLastCommit();
		duckdb::vector<Identifier> entries;
		scan(set, system_transaction, [&](CatalogEntry &entry) {
			entries.push_back(entry.name);
			unlock = true;
			while (transaction_manager.GetLastCommit() == last_commit) {
				std::this_thread::yield();
			}
		});
		unlock = true;
		other_scan.join();
		commit.join();
		REQUIRE(entries == duckdb::vector<Identifier> {Identifier("a")});
	}
}
#endif
