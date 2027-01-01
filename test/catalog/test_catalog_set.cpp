#include "catch.hpp"
#include "duckdb.hpp"
#include "duckdb/catalog/catalog_set.hpp"
#include "duckdb/catalog/default/default_generator.hpp"
#include "duckdb/catalog/dependency_list.hpp"
#include "duckdb/catalog/duck_catalog.hpp"
#include "duckdb/parser/parsed_data/alter_macro_info.hpp"
#include "duckdb/transaction/duck_transaction_manager.hpp"
#include "test_exception_matcher.hpp"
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

namespace {
//! Counts the entries that exist
class CountedEntry : public InCatalogEntry {
public:
	CountedEntry(Catalog &catalog, Identifier name, idx_t &count_p)
	    : InCatalogEntry(CatalogType::SECRET_ENTRY, catalog, std::move(name)), count(count_p) {
		internal = true;
		count++;
	}
	~CountedEntry() override {
		count--;
	}

	duckdb::unique_ptr<CatalogEntry> AlterEntry(CatalogTransaction, AlterInfo &) override {
		if (on_alter) {
			on_alter();
		}
		return make_uniq<CountedEntry>(ParentCatalog(), name, count);
	}

	std::function<void()> on_alter;

private:
	idx_t &count;
};

class CountedGenerator : public DefaultGenerator {
public:
	CountedGenerator(Catalog &catalog, idx_t &count_p) : DefaultGenerator(catalog), count(count_p) {
	}

	duckdb::unique_ptr<CatalogEntry> CreateDefaultEntry(CatalogTransaction, const Identifier &name) override {
		if (name != "default_entry") {
			return nullptr;
		}
		return make_uniq<CountedEntry>(catalog, name, count);
	}
	duckdb::vector<Identifier> GetDefaultEntries() override {
		return {Identifier("default_entry")};
	}

private:
	idx_t &count;
};
} // namespace

TEST_CASE("An entry that was used without a transaction outlives its drop by a connection", "[catalog]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &catalog = Catalog::GetSystemCatalog(*db.instance);
	const auto system_transaction = CatalogTransaction::GetSystemTransaction(*db.instance);
	idx_t count = 0;
	auto set = make_uniq<CatalogSet>(catalog, make_uniq<CountedGenerator>(catalog, count));
	const Identifier name("entry");
	const Identifier default_name("default_entry");

	auto commit = [&](const std::function<void(CatalogTransaction)> &change) {
		con.BeginTransaction();
		change(CatalogTransaction::GetSystemCatalogTransaction(*con.context));
		con.Commit();
	};
	auto create = [&](CatalogTransaction transaction) -> CountedEntry & {
		auto entry = make_uniq<CountedEntry>(catalog, name, count);
		auto &result = *entry;
		REQUIRE(set->CreateEntry(transaction, name, std::move(entry), LogicalDependencyList()));
		return result;
	};
	auto drop = [&](const Identifier &dropped) {
		commit([&](CatalogTransaction transaction) { REQUIRE(set->DropEntry(transaction, dropped, false, true)); });
	};
	RemoveMacroOverloadInfo alter_info(AlterEntryData(), CatalogType::MACRO_ENTRY, {});
	alter_info.allow_internal = true;

	SECTION("Only connections use the entry") {
		commit([&](CatalogTransaction transaction) { create(transaction); });
		commit([&](CatalogTransaction transaction) {
			REQUIRE(set->GetEntry(transaction, default_name));
			REQUIRE(set->GetEntries<CountedEntry>(transaction).size() == 2);
		});
		REQUIRE(count == 2);
		drop(name);
		drop(default_name);
		REQUIRE(count == 0);
		REQUIRE(!set->GetHeadEntry(name));
	}
	SECTION("Lookup") {
		commit([&](CatalogTransaction transaction) { create(transaction); });
		auto entry = set->GetEntry(system_transaction, name);
		drop(name);
		REQUIRE(count == 1);
		REQUIRE(!set->GetHeadEntry(name));
		REQUIRE(entry->name == name);
	}
	SECTION("Lookup of a default entry") {
		auto entry = set->GetEntry(system_transaction, default_name);
		drop(default_name);
		REQUIRE(count == 1);
		REQUIRE(entry->name == default_name);
	}
	SECTION("Lookup of all entries") {
		commit([&](CatalogTransaction transaction) { create(transaction); });
		auto entries = set->GetEntries<CountedEntry>(system_transaction);
		REQUIRE(entries.size() == 2);
		drop(name);
		drop(default_name);
		REQUIRE(count == 2);
	}
	SECTION("Create") {
		auto &entry = create(system_transaction);
		drop(name);
		REQUIRE(count == 1);
		REQUIRE(entry.name == name);
	}
	SECTION("Alter") {
		commit([&](CatalogTransaction transaction) { create(transaction); });
		REQUIRE(set->AlterEntry(system_transaction, name, alter_info));
		REQUIRE(count == 2);
		drop(name);
		REQUIRE(count == 2);
	}
	SECTION("A connection replaces the entry during an alter") {
		commit([&](CatalogTransaction transaction) {
			create(transaction).on_alter = [&]() {
				drop(name);
				REQUIRE(count == 1);
				commit([&](CatalogTransaction other_transaction) { create(other_transaction); });
			};
		});
		REQUIRE_THROWS_MATCHES(set->AlterEntry(system_transaction, name, alter_info), std::exception,
		                       ExceptionMatches(ExceptionType::TRANSACTION, Catch::Contains("conflict on alter")));
		REQUIRE(count == 2);
	}
	set.reset();
	REQUIRE(count == 0);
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
