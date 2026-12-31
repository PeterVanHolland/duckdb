#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "duckdb/main/extension_manager.hpp"
#include "duckdb/main/extension_install_info.hpp"
#include "duckdb/main/http/http_util.hpp"
#include "duckdb/execution/operator/helper/physical_set.hpp"
#include "duckdb/common/local_file_system.hpp"

#include <set>
#include <map>

using namespace duckdb;

class FileCleaner {
public:
	FileCleaner(LocalFileSystem *fs, string file) : fs(*fs), file(std::move(file)) {
	}

	~FileCleaner() {
		if (fs.FileExists(file)) {
			fs.RemoveFile(file);
		}
	}

private:
	LocalFileSystem &fs;
	string file;
};

TEST_CASE("Test DB config configuration", "[api]") {
	DBConfig config;

	auto options = config.GetOptions();

	map<string, duckdb::vector<string>> test_options;
	test_options["access_mode"] = {"automatic", "read_only", "read_write"};
	test_options["default_order"] = {"asc", "desc"};
	test_options["default_null_order"] = {"nulls_first", "nulls_last"};
	test_options["enable_external_access"] = {"true", "false"};
	test_options["max_memory"] = {"-1", "16GB"};
	test_options["threads"] = {"1", "4"};

	REQUIRE(config.GetOptionByName("unknownoption") == nullptr);

	for (auto &option : options) {
		auto op = config.GetOptionByName(option.name);
		REQUIRE(op);

		auto entry = test_options.find(option.name);
		if (entry != test_options.end()) {
			for (auto &str_val : entry->second) {
				Value val(str_val);
				REQUIRE_NOTHROW(config.SetOption(option, val));
			}
			Value invalid_val("___this_is_probably_invalid");
			REQUIRE_THROWS(config.SetOption(option, invalid_val));
		}
	}
}

TEST_CASE("Test allowed options", "[api]") {
	identifier_map_t<Value> config_dict;
	string option;

	SECTION("allowed_directories") {
		config_dict.emplace("allowed_directories", Value::LIST({Value("test")}));
		option = "allowed_directories";
	}
	SECTION("allowed_paths") {
		config_dict.emplace("allowed_paths", Value::LIST({Value("test")}));
		option = "allowed_paths";
	}

	SECTION("enable_logging") {
		config_dict.emplace("enable_logging", Value::BOOLEAN(false));
		option = "enable_logging";
	}

	SECTION("disabled_filesystems") {
		config_dict.emplace("disabled_filesystems", Value::BOOLEAN(false));
		option = "disabled_filesystems";
	}

	SECTION("logging_mode") {
		config_dict.emplace("logging_mode", Value::BOOLEAN(false));
		option = "logging_mode";
	}

	SECTION("logging_sink") {
		config_dict.emplace("logging_sink", Value::BOOLEAN(false));
		option = "logging_sink";
	}

	SECTION("logging_storage") {
		config_dict.emplace("logging_storage", Value::BOOLEAN(false));
		option = "logging_storage";
	}

	SECTION("logging_level") {
		config_dict.emplace("logging_level", Value::BOOLEAN(false));
		option = "logging_level";
	}

	SECTION("enabled_log_types") {
		config_dict.emplace("enabled_log_types", Value::BOOLEAN(false));
		option = "enabled_log_types";
	}

	SECTION("disabled_log_types") {
		config_dict.emplace("disabled_log_types", Value::BOOLEAN(false));
		option = "disabled_log_types";
	}

	try {
		DBConfig config(config_dict, false);
	} catch (std::exception &ex) {
		ErrorData error_data(ex);
		REQUIRE(error_data.Type() == ExceptionType::INVALID_INPUT);
		REQUIRE(error_data.RawMessage() ==
		        StringUtil::Format("Cannot change/set %s before the database is started", option));
	}
}

TEST_CASE("Test user_agent", "[api]") {
	{
		// Default duckdb_api is cpp
		DuckDB db(nullptr);
		Connection con(db);
		auto res = con.Query("PRAGMA user_agent");
		REQUIRE_THAT(res->Collection().GetValue(0, 0).ToString(), Catch::Matchers::Matches("duckdb/.*(.*) cpp"));
	}
	{
		// The latest provided duckdb_api is used
		DBConfig config;
		config.SetOptionByName("duckdb_api", "capi");
		config.SetOptionByName("duckdb_api", "go");
		DuckDB db("", &config);
		Connection con(db);
		auto res = con.Query("PRAGMA user_agent");
		REQUIRE_THAT(res->Collection().GetValue(0, 0).ToString(), Catch::Matchers::Matches("duckdb/.*(.*) go"));
	}
	{
		DuckDB db(nullptr);
		HTTPHeaders headers(*db.instance);
		auto user_agent = headers.GetHeaderValue("User-Agent");
		REQUIRE(!user_agent.empty());
		REQUIRE(user_agent.back() != ' ');
		REQUIRE(user_agent.back() != '\t');
	}
}

TEST_CASE("HTTPHeaders preserves repeated field values", "[api]") {
	HTTPHeaders headers;
	headers.Insert("Cache-Control", "max-age=600");
	headers.Append("cache-control", "no-store");

	REQUIRE(headers.GetHeaderValue("CACHE-CONTROL") == "max-age=600");
	const auto values = headers.GetHeaderValues("Cache-Control");
	REQUIRE(values.size() == 2);
	REQUIRE(values[0] == "max-age=600");
	REQUIRE(values[1] == "no-store");
}

TEST_CASE("Test secret_directory configuration", "[api]") {
	DBConfig config;

	auto options = config.GetOptions();

	config.SetOptionByName("secret_directory", Value("my_secret_dir"));
	config.SetOptionByName("extension_directory", Value("my_extension_dir"));

	DuckDB db(nullptr, &config);
	Connection con(db);

	// Ensure that the extension directory is set correctly (according to the inital config)
	auto select_extension_dir = con.Query("SELECT current_setting('extension_directory') AS extdir;");
	REQUIRE(select_extension_dir->Collection().GetValue(0, 0).ToString() == "my_extension_dir");

	auto select_secret_dir = con.Query("SELECT current_setting('secret_directory') AS secretdir;");
	REQUIRE(select_secret_dir->Collection().GetValue(0, 0).ToString() == "my_secret_dir");
}

TEST_CASE("Test secret creation with a custom secret_directory configuration", "[api]") {
	LocalFileSystem fs;
	string directory_path = TestDirectoryPath();
	string my_secret_dir = fs.JoinPath(directory_path, "my_secret_dir");
	string my_secret_file = fs.JoinPath(my_secret_dir, "my_secret.duckdb_secret");
	FileCleaner cleaner(&fs, my_secret_file);

	DBConfig config;

	auto options = config.GetOptions();

	config.SetOptionByName("secret_directory", Value(my_secret_dir));

	DuckDB db(nullptr, &config);
	Connection con(db);

	// Ensure that the extension directory is set correctly (according to the inital config)
	auto select_secret_dir = con.Query("SELECT current_setting('secret_directory') AS secretdir;");
	REQUIRE(select_secret_dir->Collection().GetValue(0, 0).ToString() == my_secret_dir);

	// Ensure that creating a secret works and the secret file is created in the correct directory
	auto create_secret = con.Query("CREATE PERSISTENT SECRET my_secret (TYPE http, BEARER_TOKEN 'token')");
	REQUIRE(create_secret->Collection().GetValue(0, 0).GetValue<bool>());
	REQUIRE(fs.FileExists(my_secret_file));
}

TEST_CASE("Test secret creation with a custom secret_directory configuration update", "[api]") {
	LocalFileSystem fs;
	string directory_path = TestDirectoryPath();
	string my_secret_dir = fs.JoinPath(directory_path, "my_secret_dir");
	string new_secret_dir = fs.JoinPath(directory_path, "new_secret_dir");
	string my_other_secret_file = fs.JoinPath(new_secret_dir, "my_other_secret.duckdb_secret");
	FileCleaner cleaner(&fs, my_other_secret_file);

	DBConfig config;

	auto options = config.GetOptions();

	config.SetOptionByName("secret_directory", Value(my_secret_dir));

	DuckDB db(nullptr, &config);
	Connection con(db);

	// Ensure that the extension directory is set correctly (according to the inital config)
	auto select_secret_dir = con.Query("SELECT current_setting('secret_directory') AS secretdir;");
	REQUIRE(select_secret_dir->Collection().GetValue(0, 0).ToString() == my_secret_dir);

	// Do not create a secret here because it will initialize the secret manager and forbid us to update the value.

	// Update the secret directory and ensure that the setting is updated
	con.Query("SET secret_directory='" + new_secret_dir + "';");
	auto select_new_secret_dir = con.Query("SELECT current_setting('secret_directory') AS secretdir;");
	REQUIRE(select_new_secret_dir->Collection().GetValue(0, 0).ToString() == new_secret_dir);

	// Create another secret and ensure that it is created in the new directory
	auto new_create_secret = con.Query("CREATE PERSISTENT SECRET my_other_secret (TYPE http, BEARER_TOKEN 'token')");
	REQUIRE(new_create_secret->Collection().GetValue(0, 0).GetValue<bool>());
	REQUIRE(fs.FileExists(my_other_secret_file));
}

TEST_CASE("Test secret_directory configuration update after secret creation", "[api]") {
	LocalFileSystem fs;
	string directory_path = TestDirectoryPath();
	string my_secret_dir = fs.JoinPath(directory_path, "my_secret_dir");
	string my_secret_file = fs.JoinPath(my_secret_dir, "my_secret.duckdb_secret");
	FileCleaner cleaner(&fs, my_secret_file);

	DBConfig config;

	auto options = config.GetOptions();

	config.SetOptionByName("secret_directory", Value(my_secret_dir));

	DuckDB db(nullptr, &config);
	Connection con(db);

	// Ensure that the extension directory is set correctly (according to the inital config)
	auto select_secret_dir = con.Query("SELECT current_setting('secret_directory') AS secretdir;");
	REQUIRE(select_secret_dir->Collection().GetValue(0, 0).ToString() == my_secret_dir);

	// Create a secret here to initialize the secret manager
	auto create_secret = con.Query("CREATE PERSISTENT SECRET my_secret (TYPE http, BEARER_TOKEN 'token')");
	REQUIRE(create_secret->Collection().GetValue(0, 0).GetValue<bool>());
	REQUIRE(fs.FileExists(my_secret_file));

	// Try to update the secret directory and expect failure as the secret manager is already initialized
	auto update_secret_directory = con.Query("SET secret_directory='new_secret_dir';");
	REQUIRE_FAIL(update_secret_directory);
}

TEST_CASE("Test warnings_as_errors in the startup config", "[api]") {
	DBConfig config;
	REQUIRE_NOTHROW(config.SetOptionByName("warnings_as_errors", Value::BOOLEAN(false)));
	REQUIRE_THROWS_WITH(config.SetOptionByName("warnings_as_errors", Value::BOOLEAN(true)),
	                    Catch::Contains("startup config"));
	// string values, as the C API passes them
	REQUIRE_NOTHROW(config.SetOptionByName("warnings_as_errors", Value("false")));
	REQUIRE_THROWS_WITH(config.SetOptionByName("warnings_as_errors", Value("true")), Catch::Contains("startup config"));
	REQUIRE_THROWS_WITH(config.SetOptionByName("warnings_as_errors", Value()), Catch::Contains("cannot be NULL"));
	DuckDB db(nullptr, &config);
	Connection con(db);
	auto result = con.Query("SELECT current_setting('warnings_as_errors')");
	REQUIRE(CHECK_COLUMN(result, 0, {false}));
}

static idx_t recorded_calls = 0;
static Value recorded_value;
static SetScope recorded_scope = SetScope::AUTOMATIC;

static void RecordOption(ClientContext &context, SetScope scope, Value &parameter) {
	recorded_calls++;
	recorded_value = parameter;
	recorded_scope = scope;
}

static void IncrementOption(ClientContext &context, SetScope scope, Value &parameter) {
	parameter = Value::UBIGINT(parameter.GetValue<uint64_t>() + 1);
}

static bool other_option_set = false;

//! Increments the value. The first call also sets the other option with a SET
static void IncrementAndSetOther(ClientContext &context, Value &parameter, const char *other_name) {
	parameter = Value::UBIGINT(parameter.GetValue<uint64_t>() + 1);
	if (other_option_set) {
		return;
	}
	other_option_set = true;
	ExtensionOption other;
	if (DBConfig::GetConfig(context).TryGetExtensionOption(Identifier(other_name), other)) {
		PhysicalSet::SetExtensionVariable(context, other, SetScope::GLOBAL, Value::UBIGINT(5));
	}
}

static void IncrementFirstOption(ClientContext &context, SetScope scope, Value &parameter) {
	IncrementAndSetOther(context, parameter, "my_second_option");
}

static void IncrementSecondOption(ClientContext &context, SetScope scope, Value &parameter) {
	IncrementAndSetOther(context, parameter, "my_first_option");
}

//! Registers another option, as the callback of an extension can do
static void RegisterLateOption(ClientContext &context, SetScope scope, Value &parameter) {
	auto &config = DBConfig::GetConfig(context);
	if (!config.HasExtensionOption("my_late_option")) {
		config.AddExtensionOption("my_late_option", "An option", LogicalType::UBIGINT, Value::UBIGINT(1));
	}
}

static void RefuseNullOption(ClientContext &context, SetScope scope, Value &parameter) {
	if (parameter.IsNull()) {
		throw InvalidInputException("my_checked_option setting cannot be NULL");
	}
}

static SetScope info_scope = SetScope::AUTOMATIC;
static bool info_is_reset = true;

//! Refuses values above a limit
struct LimitedOptionInfo : public ExtensionOptionInfo {
	void OnSet(ClientContext &context, SetScope scope, Value &parameter, bool is_reset) const override {
		info_scope = scope;
		info_is_reset = is_reset;
		if (!parameter.IsNull() && parameter.GetValue<uint64_t>() > 10) {
			throw InvalidInputException("my_limited_option cannot be above 10");
		}
	}
};

static idx_t linked_loads = 0;

//! Stands in for an extension of the binary with the name of a known extension: two of its options are in the list
//! of settings of known extensions, the third is not
static void LoadLinkedExtension(DuckDB &db) {
	linked_loads++;
	auto load_info = ExtensionManager::Get(*db.instance).BeginLoad({"ducklake"});
	auto &config = DBConfig::GetConfig(*db.instance);
	config.AddExtensionOption("ducklake_max_retry_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1),
	                          RecordOption);
	config.AddExtensionOption("ducklake_retry_wait_ms", "An option", LogicalType::UBIGINT, Value::UBIGINT(1),
	                          RecordOption);
	config.AddExtensionOption("my_unlisted_option", "An option", LogicalType::UBIGINT, Value::UBIGINT(1));
	ExtensionInstallInfo install_info;
	install_info.mode = ExtensionInstallMode::STATICALLY_LINKED;
	load_info->FinishLoad(install_info);
}

static void FailToLoadLinkedExtension(DuckDB &db) {
	linked_loads++;
	throw IOException("this extension cannot be loaded");
}

//! Loads like LoadLinkedExtension and then writes a known option through the configuration of the instance
static void LoadLinkedExtensionAndWrite(DuckDB &db) {
	LoadLinkedExtension(db);
	DBConfig::GetConfig(*db.instance).SetOptionByName("ducklake_max_retry_count", Value("6"));
}

//! Only the options of the startup config load the extension
static void AddLinkedExtension(DBConfig &config, std::function<void(DuckDB &)> load) {
	LinkedExtension linked;
	linked.name = "ducklake";
	linked.load = std::move(load);
	config.linked_extensions.push_back(std::move(linked));
	config.options.load_extensions = false;
	config.SetOptionByName("autoinstall_known_extensions", Value::BOOLEAN(false));
	linked_loads = 0;
}

//! A callback that runs when the database is created, before its startup options are set
static void AddDatabaseCallback(DBConfig &config, std::function<void(DatabaseInstance &)> callback) {
	LinkedExtension linked;
	linked.name = "my_database_callback";
	linked.database_callback = std::move(callback);
	config.linked_extensions.push_back(std::move(linked));
	config.options.load_extensions = false;
}

static void RegisterOptionOfTheCaller(DatabaseInstance &db) {
	DBConfig::GetConfig(db).AddExtensionOption("ducklake_max_retry_count", "An option", LogicalType::UBIGINT,
	                                           Value::UBIGINT(1));
}

static void WriteOptionOfTheCaller(DatabaseInstance &db) {
	DBConfig::GetConfig(db).SetOptionByName("my_count", Value("5"));
}

static void CreateOptionWithValue(DatabaseInstance &db) {
	auto &config = DBConfig::GetConfig(db);
	config.SetOptionByName("my_callback_option", Value("abc"));
	config.AddExtensionOption("my_callback_option", "An option", LogicalType::UBIGINT, Value::UBIGINT(1));
}

static Value StoredValue(DuckDB &db, const char *name) {
	ExtensionOption option;
	Value value;
	if (!db.instance->config.TryGetExtensionOption(Identifier(name), option) ||
	    !db.instance->config.TryGetCurrentUserSetting(option.setting_index.GetIndex(), value)) {
		throw InvalidInputException("the option %s has no value", name);
	}
	return value;
}

static idx_t opened_connections = 0;

//! When the first connection is opened it can register an option, or set one
class StartupCallback : public ExtensionCallback {
public:
	StartupCallback(string register_option_p, string set_option_p)
	    : register_option(std::move(register_option_p)), set_option(std::move(set_option_p)) {
	}

	void OnConnectionOpened(ClientContext &context) override {
		opened_connections++;
		if (done) {
			return;
		}
		done = true;
		auto &config = DBConfig::GetConfig(context);
		if (!register_option.empty()) {
			config.AddExtensionOption(Identifier(register_option), "An option", LogicalType::UBIGINT,
			                          Value::UBIGINT(1));
		}
		ExtensionOption option;
		if (!set_option.empty() && config.TryGetExtensionOption(Identifier(set_option), option)) {
			PhysicalSet::SetExtensionVariable(context, option, SetScope::GLOBAL, Value::UBIGINT(5));
		}
	}

private:
	string register_option;
	string set_option;
	bool done = false;
};

TEST_CASE("Test extension options given in the startup config", "[api]") {
	// a value waits in the config until its option is registered, it is cast when the database is opened
	{
		DBConfig config;
		config.SetOptionByName("my_count", Value("5"));
		config.SetOptionByName("my_null_count", Value());
		config.AddExtensionOption("my_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1));
		config.AddExtensionOption("my_null_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1));
		DuckDB db(nullptr, &config);
		Connection con(db);
		auto result = con.Query("SELECT current_setting('my_count'), typeof(current_setting('my_count')), "
		                        "current_setting('my_null_count') IS NULL, typeof(current_setting('my_null_count'))");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::UBIGINT(5)}));
		REQUIRE(CHECK_COLUMN(result, 1, {"UBIGINT"}));
		REQUIRE(CHECK_COLUMN(result, 2, {true}));
		REQUIRE(CHECK_COLUMN(result, 3, {"UBIGINT"}));
		REQUIRE(db.instance->config.options.unrecognized_options.empty());
	}
	// a value that cannot be cast fails the open, also when extensions are not loaded automatically
	for (auto autoload : {true, false}) {
		DBConfig config;
		config.SetOptionByName("autoload_known_extensions", Value::BOOLEAN(autoload));
		config.SetOptionByName("my_count", Value("abc"));
		config.AddExtensionOption("my_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1));
		REQUIRE_THROWS_WITH(DuckDB(nullptr, &config), Catch::Contains("Could not convert string 'abc' to UINT64"));
	}
	// the callback of the option gets the cast value, with the scope of the startup config
	for (auto autoload : {true, false}) {
		recorded_calls = 0;
		DBConfig config;
		config.SetOptionByName("autoload_known_extensions", Value::BOOLEAN(autoload));
		config.SetOptionByName("my_recorded_option", Value("true"));
		config.AddExtensionOption("my_recorded_option", "An option", LogicalType::BOOLEAN, Value::BOOLEAN(false),
		                          RecordOption);
		DuckDB db(nullptr, &config);
		REQUIRE(recorded_calls == 1);
		REQUIRE(recorded_value.type() == LogicalType::BOOLEAN);
		REQUIRE(recorded_value == Value::BOOLEAN(true));
		REQUIRE(recorded_scope == SetScope::GLOBAL);
	}
	// a value that is given after the registration replaces the waiting one, also one that could not be cast
	for (auto &first_value : {"5", "abc"}) {
		recorded_calls = 0;
		DBConfig config;
		config.SetOptionByName("my_count", Value(first_value));
		config.AddExtensionOption("my_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1), RecordOption);
		config.SetOptionByName("my_count", Value("6"));
		DuckDB db(nullptr, &config);
		Connection con(db);
		auto result = con.Query("SELECT current_setting('my_count'), typeof(current_setting('my_count'))");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::UBIGINT(6)}));
		REQUIRE(CHECK_COLUMN(result, 1, {"UBIGINT"}));
		REQUIRE(recorded_calls == 1);
		REQUIRE(recorded_value == Value::UBIGINT(6));
	}
	// a waiting value that is reset after the registration is not set
	{
		recorded_calls = 0;
		DBConfig config;
		config.SetOptionByName("my_count", Value("abc"));
		config.AddExtensionOption("my_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1), RecordOption);
		ExtensionOption option;
		REQUIRE(config.TryGetExtensionOption(Identifier("my_count"), option));
		config.ResetOption(option);
		DuckDB db(nullptr, &config);
		Connection con(db);
		auto result = con.Query("SELECT current_setting('my_count')");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::UBIGINT(1)}));
		REQUIRE(recorded_calls == 0);
	}
	// and no connection is opened for it
	{
		opened_connections = 0;
		DBConfig config;
		config.options.load_extensions = false;
		ExtensionCallback::Register(config, make_shared_ptr<StartupCallback>("", ""));
		config.SetOptionByName("my_count", Value("abc"));
		config.AddExtensionOption("my_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1));
		ExtensionOption option;
		REQUIRE(config.TryGetExtensionOption(Identifier("my_count"), option));
		config.ResetOption(option);
		auto db = DuckDB::CreateEmpty(&config);
		REQUIRE(opened_connections == 0);
	}
	// a callback can refuse the value, also when the option was registered before the value was given
	for (auto register_first : {false, true}) {
		DBConfig config;
		if (!register_first) {
			config.SetOptionByName("my_checked_option", Value());
		}
		config.AddExtensionOption("my_checked_option", "An option", LogicalType::BOOLEAN, Value::BOOLEAN(false),
		                          RefuseNullOption);
		if (register_first) {
			config.SetOptionByName("my_checked_option", Value());
		}
		REQUIRE_THROWS_WITH(DuckDB(nullptr, &config), Catch::Contains("my_checked_option setting cannot be NULL"));
	}
	for (auto &value : {"7", "11"}) {
		info_scope = SetScope::AUTOMATIC;
		info_is_reset = true;
		DBConfig config;
		config.SetOptionByName("my_limited_option", Value(value));
		ExtensionOption option("An option", LogicalType::UBIGINT, nullptr, Value::UBIGINT(1), SetScope::GLOBAL, false,
		                       false);
		option.info = make_shared_ptr<LimitedOptionInfo>();
		config.AddExtensionOption("my_limited_option", std::move(option));
		if (StringUtil::Equals(value, "11")) {
			REQUIRE_THROWS_WITH(DuckDB(nullptr, &config), Catch::Contains("my_limited_option cannot be above 10"));
			continue;
		}
		DuckDB db(nullptr, &config);
		REQUIRE(info_scope == SetScope::GLOBAL);
		REQUIRE(!info_is_reset);
	}
	// an option that can only be set per session cannot be given in the startup config
	{
		DBConfig config;
		config.SetOptionByName("my_session_option", Value("true"));
		ExtensionOption option("An option", LogicalType::BOOLEAN, nullptr, Value::BOOLEAN(false), SetScope::SESSION,
		                       false, false);
		option.supports_global = false;
		config.AddExtensionOption("my_session_option", std::move(option));
		REQUIRE_THROWS_WITH(DuckDB(nullptr, &config), Catch::Contains("cannot be set as a global variable"));
	}
	// an extension that is loaded for one of its options registers another one and an option that is not in the list
	// of settings of known extensions: each is set once
	for (auto &value : {"7", "abc"}) {
		recorded_calls = 0;
		DBConfig config;
		AddLinkedExtension(config, LoadLinkedExtension);
		config.SetOptionByName("ducklake_max_retry_count", Value("5"));
		config.SetOptionByName("ducklake_retry_wait_ms", Value("100"));
		config.SetOptionByName("my_unlisted_option", Value(value));
		if (StringUtil::Equals(value, "abc")) {
			REQUIRE_THROWS_WITH(DuckDB(nullptr, &config), Catch::Contains("Could not convert string 'abc' to UINT64"));
			continue;
		}
		DuckDB db(nullptr, &config);
		REQUIRE(linked_loads == 1);
		REQUIRE(db.ExtensionIsLoaded("ducklake"));
		REQUIRE(recorded_calls == 2);
		REQUIRE(StoredValue(db, "ducklake_max_retry_count").type() == LogicalType::UBIGINT);
		REQUIRE(StoredValue(db, "ducklake_max_retry_count") == Value::UBIGINT(5));
		REQUIRE(StoredValue(db, "ducklake_retry_wait_ms").type() == LogicalType::UBIGINT);
		REQUIRE(StoredValue(db, "ducklake_retry_wait_ms") == Value::UBIGINT(100));
		REQUIRE(StoredValue(db, "my_unlisted_option").type() == LogicalType::UBIGINT);
		REQUIRE(StoredValue(db, "my_unlisted_option") == Value::UBIGINT(7));
	}
	// the loop that loads the extensions sets the waiting value, also when the extension has written another one
	{
		DBConfig config;
		AddLinkedExtension(config, LoadLinkedExtensionAndWrite);
		config.SetOptionByName("ducklake_max_retry_count", Value("abc"));
		REQUIRE_THROWS_WITH(DuckDB(nullptr, &config), Catch::Contains("Could not convert string 'abc' to UINT64"));
	}
	// an option with the name of a setting of a known extension does not need that extension once it is registered
	{
		DBConfig config;
		AddLinkedExtension(config, LoadLinkedExtension);
		config.SetOptionByName("ducklake_max_retry_count", Value("5"));
		config.AddExtensionOption("ducklake_max_retry_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1));
		DuckDB db(nullptr, &config);
		REQUIRE(linked_loads == 0);
		REQUIRE(StoredValue(db, "ducklake_max_retry_count").type() == LogicalType::UBIGINT);
		REQUIRE(StoredValue(db, "ducklake_max_retry_count") == Value::UBIGINT(5));
	}
	// a waiting option of a known extension that cannot be loaded names that extension, as before
	{
		DBConfig config;
		AddLinkedExtension(config, FailToLoadLinkedExtension);
		config.SetOptionByName("ducklake_max_retry_count", Value("5"));
		REQUIRE_THROWS_WITH(DuckDB(nullptr, &config), Catch::Contains("ducklake extension needs to be loaded"));
		REQUIRE(linked_loads == 1);
	}
	// also when a callback of the startup registers it before the extensions are loaded
	for (auto &value : {"5", "abc"}) {
		DBConfig config;
		AddLinkedExtension(config, FailToLoadLinkedExtension);
		AddDatabaseCallback(config, RegisterOptionOfTheCaller);
		config.SetOptionByName("ducklake_max_retry_count", Value(value));
		if (StringUtil::Equals(value, "abc")) {
			REQUIRE_THROWS_WITH(DuckDB(nullptr, &config), Catch::Contains("Could not convert string 'abc' to UINT64"));
			continue;
		}
		DuckDB db(nullptr, &config);
		REQUIRE(linked_loads == 0);
		REQUIRE(StoredValue(db, "ducklake_max_retry_count").type() == LogicalType::UBIGINT);
		REQUIRE(StoredValue(db, "ducklake_max_retry_count") == Value::UBIGINT(5));
	}
	// without automatic loading it is not recognized, also when the open has another option to set
	{
		DBConfig config;
		AddLinkedExtension(config, LoadLinkedExtension);
		config.SetOptionByName("autoload_known_extensions", Value::BOOLEAN(false));
		config.SetOptionByName("my_count", Value("5"));
		config.SetOptionByName("ducklake_max_retry_count", Value("5"));
		config.AddExtensionOption("my_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1));
		REQUIRE_THROWS_WITH(DuckDB(nullptr, &config), Catch::Contains("options were not recognized"));
		REQUIRE(linked_loads == 0);
	}
	// ... unless a callback of the connection registers it
	{
		DBConfig config;
		AddLinkedExtension(config, LoadLinkedExtension);
		ExtensionCallback::Register(config, make_shared_ptr<StartupCallback>("ducklake_max_retry_count", ""));
		config.SetOptionByName("autoload_known_extensions", Value::BOOLEAN(false));
		config.SetOptionByName("my_count", Value("5"));
		config.SetOptionByName("ducklake_max_retry_count", Value("5"));
		config.AddExtensionOption("my_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1));
		DuckDB db(nullptr, &config);
		REQUIRE(linked_loads == 0);
		REQUIRE(StoredValue(db, "ducklake_max_retry_count").type() == LogicalType::UBIGINT);
		REQUIRE(StoredValue(db, "ducklake_max_retry_count") == Value::UBIGINT(5));
	}
	// a value that a callback of the startup creates is not a value of the caller: it is stored as that callback stored
	// it, and no connection is opened for it
	{
		opened_connections = 0;
		DBConfig config;
		AddDatabaseCallback(config, CreateOptionWithValue);
		ExtensionCallback::Register(config, make_shared_ptr<StartupCallback>("", ""));
		auto db = DuckDB::CreateEmpty(&config);
		REQUIRE(opened_connections == 0);
		REQUIRE(StoredValue(*db, "my_callback_option") == Value("abc"));
	}
	// ... also when a value of the caller opens the connection
	{
		DBConfig config;
		AddDatabaseCallback(config, CreateOptionWithValue);
		config.SetOptionByName("my_count", Value("5"));
		config.AddExtensionOption("my_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1));
		DuckDB db(nullptr, &config);
		REQUIRE(StoredValue(db, "my_count") == Value::UBIGINT(5));
		REQUIRE(StoredValue(db, "my_callback_option").type() == LogicalType::VARCHAR);
		REQUIRE(StoredValue(db, "my_callback_option") == Value("abc"));
	}
	// a value that such a callback writes for an option of the caller stands as it wrote it
	{
		DBConfig config;
		AddDatabaseCallback(config, WriteOptionOfTheCaller);
		config.SetOptionByName("my_count", Value("1"));
		config.AddExtensionOption("my_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1), IncrementOption);
		auto db = DuckDB::CreateEmpty(&config);
		REQUIRE(StoredValue(*db, "my_count") == Value::UBIGINT(5));
	}
	// a database without a main database sets the values of the caller as well
	for (auto &value : {"5", "abc"}) {
		DBConfig config;
		config.options.load_extensions = false;
		config.SetOptionByName("my_count", Value(value));
		config.AddExtensionOption("my_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1));
		if (StringUtil::Equals(value, "abc")) {
			REQUIRE_THROWS_WITH(DuckDB::CreateEmpty(&config),
			                    Catch::Contains("Could not convert string 'abc' to UINT64"));
			continue;
		}
		auto db = DuckDB::CreateEmpty(&config);
		REQUIRE(StoredValue(*db, "my_count").type() == LogicalType::UBIGINT);
		REQUIRE(StoredValue(*db, "my_count") == Value::UBIGINT(5));
	}
	// an option that nothing registers is still refused
	{
		DBConfig config;
		config.SetOptionByName("my_missing_option", Value("5"));
		REQUIRE_THROWS_WITH(DuckDB(nullptr, &config), Catch::Contains("my_missing_option"));
	}
	// the callbacks of the connection that is opened for the waiting options can register one of them
	{
		DBConfig config;
		ExtensionCallback::Register(config, make_shared_ptr<StartupCallback>("my_opened_option", ""));
		config.SetOptionByName("my_opened_option", Value("abc"));
		REQUIRE_THROWS_WITH(DuckDB(nullptr, &config), Catch::Contains("Could not convert string 'abc' to UINT64"));
	}
	// an option that such a callback sets with a SET is not set a second time
	{
		DBConfig config;
		ExtensionCallback::Register(config, make_shared_ptr<StartupCallback>("", "my_count"));
		config.SetOptionByName("my_count", Value("1"));
		config.AddExtensionOption("my_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1), IncrementOption);
		DuckDB db(nullptr, &config);
		Connection con(db);
		auto result = con.Query("SELECT current_setting('my_count')");
		REQUIRE(CHECK_COLUMN(result, 0, {Value::UBIGINT(6)}));
	}
	// nor an option that the callback of another option sets while the waiting values are set
	{
		other_option_set = false;
		DBConfig config;
		config.SetOptionByName("my_first_option", Value("1"));
		config.SetOptionByName("my_second_option", Value("1"));
		config.AddExtensionOption("my_first_option", "An option", LogicalType::UBIGINT, Value::UBIGINT(1),
		                          IncrementFirstOption);
		config.AddExtensionOption("my_second_option", "An option", LogicalType::UBIGINT, Value::UBIGINT(1),
		                          IncrementSecondOption);
		DuckDB db(nullptr, &config);
		// the option that had its turn first is 1 + 1, the other was set to 5 + 1 by that callback
		auto first = StoredValue(db, "my_first_option").GetValue<uint64_t>();
		auto second = StoredValue(db, "my_second_option").GetValue<uint64_t>();
		REQUIRE(first + second == 8);
		REQUIRE((first == 2 || first == 6));
	}
	// the callback of an option can register another option whose value waits
	for (auto &value : {"7", "abc"}) {
		DBConfig config;
		config.options.load_extensions = false;
		config.SetOptionByName("my_trigger_option", Value("true"));
		config.SetOptionByName("my_late_option", Value(value));
		config.AddExtensionOption("my_trigger_option", "An option", LogicalType::BOOLEAN, Value::BOOLEAN(false),
		                          RegisterLateOption);
		if (StringUtil::Equals(value, "abc")) {
			REQUIRE_THROWS_WITH(DuckDB(nullptr, &config), Catch::Contains("Could not convert string 'abc' to UINT64"));
			continue;
		}
		DuckDB db(nullptr, &config);
		REQUIRE(StoredValue(db, "my_late_option").type() == LogicalType::UBIGINT);
		REQUIRE(StoredValue(db, "my_late_option") == Value::UBIGINT(7));
	}
}

TEST_CASE("Test deprecated extension options warn when set", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &config = DBConfig::GetConfig(*db.instance);
	config.AddExtensionOption("my_deprecated_option", "A deprecated option", LogicalType::BOOLEAN, Value(false),
	                          nullptr, SetScope::SESSION, false, true);
	config.AddExtensionOption("my_option", "An option", LogicalType::BOOLEAN, Value(false));

	REQUIRE_NO_FAIL(con.Query("SET enable_logging=true"));
	REQUIRE_NO_FAIL(con.Query("SET warnings_as_errors=true"));

	auto result = con.Query("SET my_deprecated_option=true");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(),
	                             "The 'my_deprecated_option' setting is deprecated and will be removed"));
	REQUIRE_NO_FAIL(con.Query("RESET my_deprecated_option"));
	REQUIRE_NO_FAIL(con.Query("SET my_option=true"));

	// setting the option directly, as ducklake does, warns as well
	ExtensionOption option;
	REQUIRE(config.TryGetExtensionOption(Identifier("my_deprecated_option"), option));
	REQUIRE_THROWS_WITH(PhysicalSet::SetExtensionVariable(*con.context, option, SetScope::SESSION, Value(true)),
	                    Catch::Contains("is deprecated"));
	option = ExtensionOption();
	REQUIRE(config.TryGetExtensionOption(Identifier("my_option"), option));
	REQUIRE_NOTHROW(PhysicalSet::SetExtensionVariable(*con.context, option, SetScope::SESSION, Value(true)));

	result = con.Query("SELECT count(*) FROM duckdb_settings() WHERE name = 'my_deprecated_option'");
	REQUIRE(CHECK_COLUMN(result, 0, {0}));
	result = con.Query("SELECT count(*) FROM duckdb_settings(deprecated := true) WHERE name = 'my_deprecated_option'");
	REQUIRE(CHECK_COLUMN(result, 0, {1}));
}

TEST_CASE("Test extension option defaults are not user settings", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &config = DBConfig::GetConfig(*db.instance);
	config.AddExtensionOption("my_option", "An option", LogicalType::VARCHAR, Value("default"));
	ExtensionOption option;
	REQUIRE(config.TryGetExtensionOption(Identifier("my_option"), option));
	auto setting_index = option.setting_index.GetIndex();
	Value value;

	REQUIRE(!config.TryGetCurrentUserSetting(setting_index, value));
	auto result = con.Query("SELECT current_setting('my_option')");
	REQUIRE(CHECK_COLUMN(result, 0, {"default"}));

	// setting the default explicitly is not the same as leaving it unset
	REQUIRE_NO_FAIL(con.Query("SET GLOBAL my_option = 'default'"));
	REQUIRE(bool(config.TryGetCurrentUserSetting(setting_index, value)));
	REQUIRE_NO_FAIL(con.Query("RESET GLOBAL my_option"));
	REQUIRE(!config.TryGetCurrentUserSetting(setting_index, value));
	result = con.Query("SELECT current_setting('my_option')");
	REQUIRE(CHECK_COLUMN(result, 0, {"default"}));

	// RESET clears the session value, so the connection sees the global value again
	REQUIRE_NO_FAIL(con.Query("SET GLOBAL my_option = 'global'"));
	REQUIRE_NO_FAIL(con.Query("SET my_option = 'session'"));
	REQUIRE_NO_FAIL(con.Query("RESET my_option"));
	result = con.Query("SELECT current_setting('my_option')");
	REQUIRE(CHECK_COLUMN(result, 0, {"global"}));

	// an option without a default is unset again after RESET, not NULL
	config.AddExtensionOption("my_option_without_default", "An option", LogicalType::BOOLEAN);
	REQUIRE_NO_FAIL(con.Query("SET my_option_without_default = true"));
	REQUIRE_NO_FAIL(con.Query("RESET my_option_without_default"));
	REQUIRE(!con.context->TryGetCurrentSetting(Identifier("my_option_without_default"), value));
}

TEST_CASE("Test every deprecated setting warns when set", "[api]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET enable_logging=true"));
	REQUIRE_NO_FAIL(con.Query("SET warnings_as_errors=true"));
	// profiling_mode only has a value while profiling is on
	REQUIRE_NO_FAIL(con.Query("SET enable_profiling='no_output'"));

	auto settings = con.Query("SELECT name, value FROM duckdb_settings(deprecated := true) ORDER BY name");
	REQUIRE_NO_FAIL(*settings);
	idx_t checked = 0;
	while (auto chunk = settings->Fetch()) {
		for (idx_t i = 0; i < chunk->size(); i++) {
			auto name = chunk->GetValue(0, i).ToString();
			auto value = chunk->GetValue(1, i).ToSQLString();
			INFO(name);
			// setting a deprecated setting to its current value warns, which warnings_as_errors turns into an error
			auto result = con.Query(StringUtil::Format("SET %s = %s", name, value));
			REQUIRE(result->HasError());
			if (name == "vacuum_rebuild_indexes") {
				// only settable in the startup config, so it never reaches the warning
				REQUIRE(StringUtil::Contains(result->GetError(), "while database is running"));
			} else {
				REQUIRE(StringUtil::Contains(result->GetError(), "deprecated"));
			}
			checked++;
		}
	}
	REQUIRE(checked > 0);
}
