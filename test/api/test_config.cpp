#include "catch.hpp"
#include "duckdb/common/file_system.hpp"
#include "test_exception_matcher.hpp"
#include "test_helpers.hpp"
#include "duckdb/planner/extension_callback.hpp"
#include "duckdb/main/extension_manager.hpp"
#include "duckdb/main/extension_install_info.hpp"
#include "duckdb/main/http/http_util.hpp"
#include "duckdb/execution/operator/helper/physical_set.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/extension_type_info.hpp"
#include "duckdb/function/compression_function.hpp"
#include "duckdb/main/user_settings.hpp"
#include "duckdb/main/generated_setting_info.hpp"
#include "duckdb/common/types/interval.hpp"

#include <set>
#include <map>
#include <limits>
#include <cmath>

using namespace duckdb;

TEST_CASE("Generic setting indexes are unique and in range", "[api][settings]") {
	std::set<idx_t> indexes;
	for (const auto &option : DBConfig::GetOptions()) {
		if (!option.setting_idx.IsValid()) {
			continue;
		}
		auto index = option.setting_idx.GetIndex();
		INFO(option.name);
		REQUIRE(index < GeneratedSettingInfo::MaxSettingIndex);
		REQUIRE(indexes.insert(index).second);
	}
}

TEST_CASE("User settings report changes without treating unset values as NULL", "[api][settings]") {
	UserSettingsMap settings;
	Value value;
	REQUIRE_FALSE(settings.TryGetSetting(2, value));
	REQUIRE(settings.SetUserSetting(2, Value(LogicalType::INTEGER)));
	REQUIRE(settings.IsSet(2));
	REQUIRE(settings.TryGetSetting(2, value));
	REQUIRE(value.type() == LogicalType::INTEGER);
	REQUIRE(value.IsNull());
	REQUIRE_FALSE(settings.SetUserSetting(2, Value(LogicalType::INTEGER)));
	REQUIRE(settings.SetUserSetting(2, Value(LogicalType::BIGINT)));
	REQUIRE(settings.SetUserSetting(2, Value::BIGINT(1)));
	REQUIRE_FALSE(settings.SetUserSetting(2, Value::BIGINT(1)));
	REQUIRE(settings.SetUserSetting(2, Value::BIGINT(2)));
	settings.ClearSetting(2);
	REQUIRE_FALSE(settings.IsSet(2));
	REQUIRE(settings.SetUserSetting(2, Value::BIGINT(2)));
}

TEST_CASE("User settings compare NULL before reading scalar or nested values", "[api][settings]") {
	const vector<Value> values {Value::FLOAT(1.0F),
	                            Value::DOUBLE(1.0),
	                            Value::INTERVAL(1, 0, 0),
	                            Value::STRUCT({{"i", Value::INTEGER(1)}}),
	                            Value::LIST(LogicalType::INTEGER, {Value::INTEGER(1)}),
	                            Value::ARRAY(LogicalType::INTEGER, {Value::INTEGER(1)})};
	for (const auto &value : values) {
		UserSettingsMap settings;
		const Value null_value(value.type());
		REQUIRE(settings.SetUserSetting(0, null_value));
		REQUIRE_FALSE(settings.SetUserSetting(0, null_value));
		REQUIRE(settings.SetUserSetting(0, value));
		REQUIRE_FALSE(settings.SetUserSetting(0, value));
		REQUIRE(settings.SetUserSetting(0, null_value));
		REQUIRE_FALSE(settings.SetUserSetting(0, null_value));
	}
}

TEST_CASE("User settings preserve interval fields and signed zero", "[api][settings]") {
	UserSettingsMap settings;
	SECTION("Interval fields") {
		REQUIRE(settings.SetUserSetting(0, Value::INTERVAL(1, 0, 0)));
		REQUIRE_FALSE(settings.SetUserSetting(0, Value::INTERVAL(1, 0, 0)));
		REQUIRE(settings.SetUserSetting(0, Value::INTERVAL(0, 30, 0)));
		Value value;
		REQUIRE(settings.TryGetSetting(0, value));
		REQUIRE(value.GetValueUnsafe<interval_t>().SameFields({0, 30, 0}));
		REQUIRE_FALSE(settings.SetUserSetting(0, Value::INTERVAL(0, 30, 0)));
		REQUIRE(settings.SetUserSetting(0, Value::INTERVAL(0, 29, Interval::MICROS_PER_DAY)));
		REQUIRE(settings.TryGetSetting(0, value));
		REQUIRE(value.GetValueUnsafe<interval_t>().SameFields({0, 29, Interval::MICROS_PER_DAY}));
	}
	SECTION("Strict floating-point equality") {
		REQUIRE(settings.SetUserSetting(0, Value::FLOAT(1.0F)));
		REQUIRE(settings.SetUserSetting(0, Value::FLOAT(std::nextafter(1.0F, 2.0F))));
		REQUIRE_FALSE(settings.SetUserSetting(0, Value::FLOAT(std::nextafter(1.0F, 2.0F))));
		REQUIRE(settings.SetUserSetting(0, Value::DOUBLE(1.0)));
		REQUIRE(settings.SetUserSetting(0, Value::DOUBLE(std::nextafter(1.0, 2.0))));
		REQUIRE_FALSE(settings.SetUserSetting(0, Value::DOUBLE(std::nextafter(1.0, 2.0))));
	}
	SECTION("Float signed zero") {
		REQUIRE(settings.SetUserSetting(0, Value::FLOAT(0.0F)));
		REQUIRE_FALSE(settings.SetUserSetting(0, Value::FLOAT(0.0F)));
		REQUIRE(settings.SetUserSetting(0, Value::FLOAT(-0.0F)));
		Value value;
		REQUIRE(settings.TryGetSetting(0, value));
		REQUIRE(std::signbit(value.GetValueUnsafe<float>()));
		REQUIRE_FALSE(settings.SetUserSetting(0, Value::FLOAT(-0.0F)));
		REQUIRE(settings.SetUserSetting(0, Value::FLOAT(0.0F)));
		REQUIRE(settings.TryGetSetting(0, value));
		REQUIRE_FALSE(std::signbit(value.GetValueUnsafe<float>()));
	}
	SECTION("Double signed zero") {
		REQUIRE(settings.SetUserSetting(0, Value::DOUBLE(0.0)));
		REQUIRE(settings.SetUserSetting(0, Value::DOUBLE(-0.0)));
		Value value;
		REQUIRE(settings.TryGetSetting(0, value));
		REQUIRE(std::signbit(value.GetValueUnsafe<double>()));
		REQUIRE_FALSE(settings.SetUserSetting(0, Value::DOUBLE(-0.0)));
		REQUIRE(settings.SetUserSetting(0, Value::DOUBLE(0.0)));
		REQUIRE(settings.TryGetSetting(0, value));
		REQUIRE_FALSE(std::signbit(value.GetValueUnsafe<double>()));
	}
}

TEST_CASE("User settings compare nested values without SQL normalization", "[api][settings]") {
	UserSettingsMap settings;
	Value before, after;
	SECTION("List with NULL") {
		before = Value::LIST(LogicalType::INTEGER, {Value::INTEGER(1), Value(LogicalType::INTEGER)});
		after = Value::LIST(LogicalType::INTEGER, {Value::INTEGER(2), Value(LogicalType::INTEGER)});
	}
	SECTION("Empty list") {
		before = Value::LIST(LogicalType::INTEGER, {});
		after = Value::LIST(LogicalType::INTEGER, {Value::INTEGER(1)});
	}
	SECTION("Struct with nested interval") {
		before = Value::STRUCT({{"values", Value::LIST(LogicalType::INTERVAL, {Value::INTERVAL(1, 0, 0)})}});
		after = Value::STRUCT({{"values", Value::LIST(LogicalType::INTERVAL, {Value::INTERVAL(0, 30, 0)})}});
	}
	SECTION("Array with signed zero") {
		before = Value::ARRAY(LogicalType::DOUBLE, {Value::DOUBLE(0.0), Value(LogicalType::DOUBLE)});
		after = Value::ARRAY(LogicalType::DOUBLE, {Value::DOUBLE(-0.0), Value(LogicalType::DOUBLE)});
	}
	SECTION("Map with signed zero") {
		before = Value::MAP(LogicalType::INTEGER, LogicalType::FLOAT, {Value::INTEGER(1)}, {Value::FLOAT(0.0F)});
		after = Value::MAP(LogicalType::INTEGER, LogicalType::FLOAT, {Value::INTEGER(1)}, {Value::FLOAT(-0.0F)});
	}
	SECTION("Union with interval") {
		child_list_t<LogicalType> members {{"i", LogicalType::INTERVAL}, {"d", LogicalType::DOUBLE}};
		before = Value::UNION(members, 0, Value::INTERVAL(1, 0, 0));
		after = Value::UNION(members, 0, Value::INTERVAL(0, 30, 0));
	}
	SECTION("Tuple with signed zero") {
		before = Value::TUPLE({Value::DOUBLE(0.0)});
		after = Value::TUPLE({Value::DOUBLE(-0.0)});
	}
	SECTION("Nested NULL type changes") {
		before = Value(LogicalType::LIST(LogicalType::INTEGER));
		after = Value(LogicalType::LIST(LogicalType::BIGINT));
	}
	SECTION("Nested NULL collation changes") {
		before = Value(LogicalType::LIST(LogicalType::VARCHAR_COLLATION("nocase")));
		after = Value(LogicalType::LIST(LogicalType::VARCHAR));
	}
	REQUIRE(settings.SetUserSetting(0, before));
	REQUIRE_FALSE(settings.SetUserSetting(0, before));
	REQUIRE(settings.SetUserSetting(0, after));
	REQUIRE_FALSE(settings.SetUserSetting(0, after));
	Value stored;
	REQUIRE(settings.TryGetSetting(0, stored));
	REQUIRE(stored.type().EqualsIncludingCollation(after.type()));
	if (!after.IsNull()) {
		// Verify the stored representation, which SQL equality can normalize.
		REQUIRE(stored.ToString() == after.ToString());
	}
}

TEST_CASE("User settings compare additional scalar representations", "[api][settings]") {
	UserSettingsMap settings;
	const vector<Value> values {Value::BIT("0101"), Value("12345678901234567890").DefaultCastAs(LogicalType::BIGNUM),
	                            Value::TYPE(LogicalType::INTEGER),
	                            Value::INTEGER(1).DefaultCastAs(LogicalType::VARIANT())};
	for (const auto &value : values) {
		REQUIRE(settings.SetUserSetting(0, value));
		REQUIRE_FALSE(settings.SetUserSetting(0, value));
	}
	const auto nan = Value::DOUBLE(std::numeric_limits<double>::quiet_NaN());
	REQUIRE(settings.SetUserSetting(0, nan));
	REQUIRE(settings.SetUserSetting(0, nan));
	const auto nested_nan = Value::LIST(LogicalType::DOUBLE, {nan});
	REQUIRE(settings.SetUserSetting(0, nested_nan));
	REQUIRE(settings.SetUserSetting(0, nested_nan));
}

TEST_CASE("User settings retain type metadata changes", "[api][settings]") {
	UserSettingsMap settings;
	REQUIRE(settings.SetUserSetting(0, Value("value").WithType(LogicalType::JSON())));
	REQUIRE_FALSE(settings.SetUserSetting(0, Value("value").WithType(LogicalType::JSON())));
	REQUIRE(settings.SetUserSetting(0, Value("value")));
	REQUIRE(settings.SetUserSetting(0, Value("value").WithType(LogicalType::VARCHAR_COLLATION("nocase"))));
	REQUIRE_FALSE(settings.SetUserSetting(0, Value("value").WithType(LogicalType::VARCHAR_COLLATION("nocase"))));
	REQUIRE(settings.SetUserSetting(0, Value("VALUE").WithType(LogicalType::VARCHAR_COLLATION("nocase"))));
	REQUIRE(settings.SetUserSetting(0, Value("VALUE")));

	auto extension_info = make_uniq<ExtensionTypeInfo>();
	extension_info->properties.emplace("property", Value::INTEGER(1));
	auto extended_type = LogicalType(LogicalType::INTEGER).WithExtensionInfo(std::move(extension_info));
	REQUIRE(settings.SetUserSetting(1, Value::INTEGER(1).WithType(extended_type)));
	REQUIRE(settings.SetUserSetting(1, Value::INTEGER(1).WithType(extended_type)));
	REQUIRE(settings.SetUserSetting(1, Value::INTEGER(1)));
	REQUIRE(settings.SetUserSetting(1, Value(LogicalType::LIST(extended_type))));
	REQUIRE(settings.SetUserSetting(1, Value(LogicalType::LIST(extended_type))));
	REQUIRE(settings.SetUserSetting(1, Value(LogicalType::LIST(LogicalType::INTEGER))));
}

#ifndef __MINGW32__
TEST_CASE("Repeated global settings keep the read cache valid", "[api][settings]") {
	GlobalUserSettings settings;
	auto expect_same_value = [&](Value value) {
		settings.SetUserSetting(0, value);
		const auto version = settings.GetSettings().version;
		settings.SetUserSetting(0, std::move(value));
		REQUIRE(settings.GetSettings().version == version);
	};
	auto expect_repeated_update = [&](Value value) {
		settings.SetUserSetting(0, value);
		const auto version = settings.GetSettings().version;
		settings.SetUserSetting(0, std::move(value));
		REQUIRE(settings.GetSettings().version == version + 1);
	};

	expect_same_value(Value::BOOLEAN(false));
	expect_same_value(Value::TINYINT(1));
	expect_same_value(Value::SMALLINT(1));
	expect_same_value(Value::INTEGER(1));
	expect_same_value(Value::BIGINT(1));
	expect_same_value(Value::HUGEINT(hugeint_t(1)));
	expect_same_value(Value::UTINYINT(1));
	expect_same_value(Value::USMALLINT(1));
	expect_same_value(Value::UINTEGER(1));
	expect_same_value(Value::UBIGINT(1));
	expect_same_value(Value::UHUGEINT(uhugeint_t(1)));
	expect_same_value(Value::FLOAT(1.5F));
	expect_same_value(Value::DOUBLE(1.5));
	expect_same_value(Value::DECIMAL(125, 9, 2));
	expect_same_value(Value("value"));
	expect_same_value(Value::BLOB(string("blob")));
	expect_same_value(Value::DATE(date_t(1)));
	expect_same_value(Value::TIME(dtime_t(1)));
	expect_same_value(Value::TIME_NS(dtime_ns_t(1)));
	expect_same_value(Value::TIMETZ(dtime_tz_t(dtime_t(1), 0)));
	expect_same_value(Value::TIMESTAMP(timestamp_t(1)));
	expect_same_value(Value::TIMESTAMPSEC(timestamp_sec_t(1)));
	expect_same_value(Value::TIMESTAMPMS(timestamp_ms_t(1)));
	expect_same_value(Value::TIMESTAMPNS(timestamp_ns_t(1)));
	expect_same_value(Value::TIMESTAMPTZ(timestamp_tz_t(1)));
	expect_same_value(Value::TIMESTAMPTZNS(timestamp_tz_ns_t(1)));
	expect_same_value(Value::UUID(hugeint_t(1)));
	expect_same_value(Value::INTERVAL(1, 1, 1));
	expect_same_value(Value(LogicalType::BOOLEAN));
	expect_same_value(Value(LogicalType::TINYINT));
	expect_same_value(Value(LogicalType::SMALLINT));
	expect_same_value(Value(LogicalType::INTEGER));
	expect_same_value(Value(LogicalType::BIGINT));
	expect_same_value(Value(LogicalType::HUGEINT));
	expect_same_value(Value(LogicalType::UTINYINT));
	expect_same_value(Value(LogicalType::USMALLINT));
	expect_same_value(Value(LogicalType::UINTEGER));
	expect_same_value(Value(LogicalType::UBIGINT));
	expect_same_value(Value(LogicalType::UHUGEINT));
	expect_same_value(Value(LogicalType::FLOAT));
	expect_same_value(Value(LogicalType::DOUBLE));
	expect_same_value(Value(LogicalType::DECIMAL(9, 2)));
	expect_same_value(Value(LogicalType::VARCHAR));
	expect_same_value(Value(LogicalType::BLOB));
	expect_same_value(Value(LogicalType::DATE));
	expect_same_value(Value(LogicalType::TIME));
	expect_same_value(Value(LogicalType::TIME_NS));
	expect_same_value(Value(LogicalType::TIME_TZ));
	expect_same_value(Value(LogicalType::TIMESTAMP));
	expect_same_value(Value(LogicalType::TIMESTAMP_S));
	expect_same_value(Value(LogicalType::TIMESTAMP_MS));
	expect_same_value(Value(LogicalType::TIMESTAMP_NS));
	expect_same_value(Value(LogicalType::TIMESTAMP_TZ));
	expect_same_value(Value(LogicalType::TIMESTAMP_TZ_NS));
	expect_same_value(Value(LogicalType::UUID));
	expect_same_value(Value(LogicalType::INTERVAL));

	expect_repeated_update(Value::FLOAT(std::numeric_limits<float>::quiet_NaN()));
	expect_repeated_update(Value::DOUBLE(std::numeric_limits<double>::quiet_NaN()));

	settings.SetUserSetting(0, Value(LogicalType::VARCHAR));
	Value value;
	REQUIRE(static_cast<bool>(settings.TryGetSetting(0, value)));
	REQUIRE(value.type() == LogicalType::VARCHAR);
	REQUIRE(value.IsNull());

	settings.SetUserSetting(2, Value::INTEGER(1));
	const auto before_type_change = settings.GetSettings().version;
	settings.SetUserSetting(2, Value::BIGINT(1));
	REQUIRE(settings.GetSettings().version == before_type_change + 1);
	settings.SetUserSetting(3, Value::DECIMAL(125, 9, 2));
	const auto before_decimal_type_change = settings.GetSettings().version;
	settings.SetUserSetting(3, Value::DECIMAL(125, 10, 2));
	REQUIRE(settings.GetSettings().version == before_decimal_type_change + 1);
	const auto before_unset = settings.GetSettings().version;
	settings.SetUserSetting(1, Value::INTEGER(1));
	REQUIRE(settings.GetSettings().version == before_unset + 1);
	settings.SetUserSetting(1, Value::INTEGER(1));
	REQUIRE(settings.GetSettings().version == before_unset + 1);

	expect_same_value(Value(LogicalType(LogicalTypeId::CHAR)));
	expect_same_value(Value("{\"key\": 1}").WithType(LogicalType::JSON()));
	expect_same_value(Value("value").WithType(LogicalType::VARCHAR_COLLATION("nocase")));
	auto extension_info = make_uniq<ExtensionTypeInfo>();
	extension_info->modifiers.emplace_back(Value::INTEGER(1));
	auto extended_integer = LogicalType(LogicalType::INTEGER).WithExtensionInfo(std::move(extension_info));
	expect_repeated_update(Value::INTEGER(1).WithType(extended_integer));
	settings.SetUserSetting(4, Value::INTEGER(1).WithType(extended_integer));
	const auto before_plain_integer = settings.GetSettings().version;
	settings.SetUserSetting(4, Value::INTEGER(1));
	REQUIRE(settings.GetSettings().version == before_plain_integer + 1);
	expect_same_value(Value(LogicalType::LIST(LogicalType::INTEGER)));
	expect_same_value(Value(LogicalType::STRUCT({{"a", LogicalType::INTEGER}})));
	expect_same_value(Value(LogicalType::MAP(LogicalType::INTEGER, LogicalType::VARCHAR)));
	expect_same_value(Value(LogicalType::UNION({{"a", LogicalType::INTEGER}})));
	expect_same_value(Value(LogicalType::ARRAY(LogicalType::INTEGER, 1)));
	expect_same_value(Value(LogicalType::VARIANT()));

	const auto before_clear = settings.GetSettings().version;
	settings.ClearSetting(0);
	REQUIRE(settings.GetSettings().version == before_clear + 1);
	REQUIRE_FALSE(static_cast<bool>(settings.TryGetSetting(0, value)));
	settings.ClearSetting(0);
	REQUIRE(settings.GetSettings().version == before_clear + 2);
}

TEST_CASE("Global settings invalidate the cache when representations change", "[api][settings]") {
	GlobalUserSettings settings;
	const vector<pair<Value, Value>> changes {
	    {Value::INTERVAL(1, 0, 0), Value::INTERVAL(0, 30, 0)},
	    {Value::FLOAT(0.0F), Value::FLOAT(-0.0F)},
	    {Value::DOUBLE(0.0), Value::DOUBLE(-0.0)},
	    {Value::LIST(LogicalType::INTEGER, {Value::INTEGER(1)}),
	     Value::LIST(LogicalType::INTEGER, {Value::INTEGER(2)})},
	    {Value::STRUCT({{"i", Value::INTERVAL(1, 0, 0)}}), Value::STRUCT({{"i", Value::INTERVAL(0, 30, 0)}})}};
	for (const auto &change : changes) {
		settings.SetUserSetting(0, change.first);
		const auto version = settings.GetSettings().version;
		settings.SetUserSetting(0, change.second);
		REQUIRE(settings.GetSettings().version == version + 1);
		Value stored;
		auto lookup = settings.TryGetSetting(0, stored);
		REQUIRE(lookup.GetScope() == SettingScope::GLOBAL);
		REQUIRE(stored.ToString() == change.second.ToString());
		settings.SetUserSetting(0, change.second);
		REQUIRE(settings.GetSettings().version == version + 1);
	}
}

namespace {
struct CountingSettingInfo : public ExtensionOptionInfo {
	mutable idx_t calls = 0;
	void OnSet(ClientContext &, SetScope, Value &, bool) const override {
		calls++;
	}
};
} // namespace

TEST_CASE("User settings mark a value that the callbacks have not seen", "[api][settings]") {
	GlobalUserSettings settings;
	const auto version = settings.GetSettings().version;
	settings.SetUncheckedSetting(0, Value("5"));
	REQUIRE(settings.GetSettings().version == version + 1);

	// a copy has the mark as well, taking the value removes it
	GlobalUserSettings copy(settings);
	Value value;
	REQUIRE(copy.TakeUncheckedSetting(0, value));
	REQUIRE(value == Value("5"));
	REQUIRE(!copy.TakeUncheckedSetting(0, value));
	REQUIRE(settings.GetUncheckedSettings().size() == 1);
}

TEST_CASE("Repeated settings still invoke setting callbacks", "[api][settings]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &config = DBConfig::GetConfig(*db.instance);
	auto info = make_shared_ptr<CountingSettingInfo>();
	ExtensionOption option("An option", LogicalType::INTEGER, nullptr, Value::INTEGER(0), SetScope::GLOBAL, false,
	                       false);
	option.info = info;
	config.AddExtensionOption("counting_setting", std::move(option));
	REQUIRE_NO_FAIL(con.Query("SET GLOBAL counting_setting=1"));
	const auto version = config.user_settings.GetSettings().version;
	REQUIRE_NO_FAIL(con.Query("SET GLOBAL counting_setting=1"));
	REQUIRE(info->calls == 2);
	REQUIRE(config.user_settings.GetSettings().version == version);
}

#endif

class FileCleaner {
public:
	FileCleaner(FileSystem *fs, string file) : fs(*fs), file(std::move(file)) {
	}

	~FileCleaner() {
		if (fs.FileExists(file)) {
			fs.RemoveFile(file);
		}
	}

private:
	FileSystem &fs;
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

	REQUIRE_THROWS_MATCHES(DBConfig(config_dict, false), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT,
	                                        Catch::Equals(StringUtil::Format(
	                                            "Cannot change/set %s before the database is started", option))));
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
	headers.InsertIfAbsent("Cache-Control", "max-age=600");
	headers.Append("cache-control", "no-store");

	REQUIRE(headers.GetHeaderValue("CACHE-CONTROL") == "max-age=600");
	headers.InsertIfAbsent("CACHE-CONTROL", "ignored");
	REQUIRE(headers.GetHeaderValues("Cache-Control") == vector<string> {"max-age=600", "no-store"});

	headers.Set("CACHE-CONTROL", "private");
	REQUIRE(headers.GetHeaderValue("cache-control") == "private");
	REQUIRE(headers.GetHeaderValues("Cache-Control") == vector<string> {"private"});

	headers.Set("X-Empty", "");
	headers.Append("Cache-Control", "no-cache");
	case_insensitive_map_t<vector<string>> fields;
	for (const auto &field : headers) {
		fields[field.first].push_back(field.second);
	}
	REQUIRE(fields.size() == 2);
	REQUIRE(fields.at("cache-control") == vector<string> {"private", "no-cache"});
	REQUIRE(fields.at("x-empty") == vector<string> {""});

	headers.RemoveAll("cAcHe-CoNtRoL");
	REQUIRE_FALSE(headers.HasHeader("Cache-Control"));
	headers.RemoveAll("Cache-Control");
	REQUIRE(headers.GetHeaderValue("X-Empty").empty());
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
	DuckDB fs_db(nullptr);
	auto &fs = FileSystem::GetLocal(*fs_db.instance);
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
	DuckDB fs_db(nullptr);
	auto &fs = FileSystem::GetLocal(*fs_db.instance);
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
	DuckDB fs_db(nullptr);
	auto &fs = FileSystem::GetLocal(*fs_db.instance);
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

TEST_CASE("Test disabled_compression_methods in the startup config", "[api][settings]") {
	DBConfig config;
	config.SetOptionByName("disabled_compression_methods", "rle");
	DuckDB db(nullptr, &config);
	Connection con(db);

	// Check the compression candidates used by the checkpointer.
	auto has_rle = [&]() {
		auto &db_config = DBConfig::GetConfig(*db.instance);
		for (auto &function : db_config.GetCompressionFunctions(PhysicalType::INT32)) {
			if (function.get().type == CompressionType::COMPRESSION_RLE) {
				return true;
			}
		}
		return false;
	};
	REQUIRE_FALSE(has_rle());
	REQUIRE_NO_FAIL(con.Query("RESET disabled_compression_methods"));
	REQUIRE(has_rle());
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

//! Stands in for an extension of the binary with the name of a known extension, two of its three options are in the
//! list of settings of known extensions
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

static void ReplaceWaitingOption(DatabaseInstance &db) {
	auto &config = DBConfig::GetConfig(db);
	config.SetOptionByName("my_count", Value("5"));
	config.AddExtensionOption("my_count", "An option", LogicalType::UBIGINT, Value::UBIGINT(1), IncrementOption);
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
	// of settings of known extensions, each is set once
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
	// a value that a callback of the startup creates is not a value of the caller, it stays as that callback stored it
	// and no connection is opened for it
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
	// one that it writes while the option is still missing waits like the value of the caller, it is set once
	{
		DBConfig config;
		AddDatabaseCallback(config, ReplaceWaitingOption);
		config.SetOptionByName("my_count", Value("1"));
		auto db = DuckDB::CreateEmpty(&config);
		REQUIRE(StoredValue(*db, "my_count") == Value::UBIGINT(6));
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

TEST_CASE("Test the per-connection progress bar options in the startup config", "[api]") {
	DBConfig config;
	REQUIRE_THROWS_WITH(config.SetOptionByName("enable_progress_bar", Value("true")),
	                    Catch::Contains("enable_progress_bar") && Catch::Contains("as a global option"));
	REQUIRE_THROWS_WITH(config.SetOptionByName("enable_progress_bar_print", Value("false")),
	                    Catch::Contains("enable_progress_bar_print") && Catch::Contains("as a global option"));
	REQUIRE_THROWS_WITH(config.SetOptionByName("progress_bar_time", Value("100")),
	                    Catch::Contains("progress_bar_time") && Catch::Contains("as a global option"));
	// the options remain settable per connection
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET progress_bar_time = 100"));
	auto result = con.Query("SELECT current_setting('progress_bar_time'), current_setting('enable_progress_bar')");
	REQUIRE(CHECK_COLUMN(result, 0, {100}));
	REQUIRE(CHECK_COLUMN(result, 1, {true}));
}

TEST_CASE("Test profiling_renderer_settings is rejected in the startup config", "[api]") {
	DBConfig config;
	auto settings =
	    Value::MAP(LogicalType::VARCHAR, LogicalType::VARCHAR, {Value("operator_casing")}, {Value("bogus")});
	REQUIRE_THROWS_WITH(config.SetOptionByName("profiling_renderer_settings", settings),
	                    Catch::Contains("profiling_renderer_settings") && Catch::Contains("as a global option"));
	DuckDB db(nullptr, &config);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("EXPLAIN SELECT 42"));
	REQUIRE_NO_FAIL(con.Query("SET profiling_renderer_settings = MAP {'operator_casing': 'title'}"));
	REQUIRE_FAIL(con.Query("SET profiling_renderer_settings = MAP {'operator_casing': 'bogus'}"));
}

TEST_CASE("Test buffer_manager_track_eviction_timestamps is fixed once the database is running", "[api]") {
	DBConfig config;
	REQUIRE_NOTHROW(config.SetOptionByName("buffer_manager_track_eviction_timestamps", Value::BOOLEAN(true)));
	DuckDB db(nullptr, &config);
	Connection con(db);
	auto result = con.Query("SET buffer_manager_track_eviction_timestamps = false");
	REQUIRE(result->HasError());
	REQUIRE(StringUtil::Contains(result->GetError(), "Cannot change buffer_manager_track_eviction_timestamps setting "
	                                                 "while database is running"));
	result = con.Query("SELECT current_setting('buffer_manager_track_eviction_timestamps')");
	REQUIRE(CHECK_COLUMN(result, 0, {true}));
}

TEST_CASE("Test tracked_metrics in the startup config", "[api]") {
	DBConfig config;
	REQUIRE_NOTHROW(config.SetOptionByName("tracked_metrics", Value("['query.*']")));
	REQUIRE_THROWS_WITH(config.SetOptionByName("tracked_metrics", Value("['query.*', NULL]")),
	                    Catch::Contains("cannot contain NULL entries"));
	DuckDB db(nullptr, &config);
	Connection con(db);
	auto expected = Value::LIST(LogicalType::VARCHAR, {Value("query.*")});
	auto result = con.Query("SELECT current_setting('tracked_metrics')");
	REQUIRE(CHECK_COLUMN(result, 0, {expected}));
	// a session value resets to the configured global value
	REQUIRE_NO_FAIL(con.Query("SET tracked_metrics = ['optimizer.*']"));
	REQUIRE_NO_FAIL(con.Query("RESET tracked_metrics"));
	result = con.Query("SELECT current_setting('tracked_metrics')");
	REQUIRE(CHECK_COLUMN(result, 0, {expected}));
}
