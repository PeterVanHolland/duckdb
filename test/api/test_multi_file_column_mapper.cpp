#include "duckdb/function/table_function_input.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/common/multi_file/base_file_reader.hpp"
#include "duckdb/common/multi_file/multi_file_column_mapper.hpp"
#include "duckdb/common/multi_file/multi_file_list.hpp"
#include "duckdb/common/multi_file/multi_file_states.hpp"
#include "duckdb/parallel/async_result.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "duckdb/common/value_operations/value_operations.hpp"
#include "duckdb/function/scalar/nested_functions.hpp"
#include "duckdb/function/scalar/struct_functions.hpp"
#include "duckdb/function/table_function_input.hpp"

using namespace duckdb;

namespace {
class MappingTestReader : public BaseFileReader {
public:
	MappingTestReader() : BaseFileReader(OpenFileInfo("mapping-test")) {
	}
	bool TryInitializeScan(ClientContext &, GlobalTableFunctionState &, LocalTableFunctionState &) override {
		throw InternalException("Mapping test does not scan");
	}
	AsyncResult Scan(ClientContext &, GlobalTableFunctionState &, LocalTableFunctionState &, DataChunk &) override {
		throw InternalException("Mapping test does not scan");
	}
	string GetReaderType() const override {
		return "mapping test";
	}
};

MultiFileColumnDefinition Field(const string &name, const LogicalType &type, int32_t id) {
	MultiFileColumnDefinition result(name, type);
	result.identifier = Value::INTEGER(id);
	return result;
}

//! The filter that the mapping gave the first column of the reader
const Expression &LocalFilter(const MappingTestReader &reader) {
	return *reader.filters->GetFilterByColumnIndex(ProjectionIndex(0)).Cast<ExpressionFilter>().expr;
}

const Expression &Predicate(const Expression &optional_filter) {
	auto predicate = ExpressionFilter::GetOptionalFilterChild(optional_filter);
	REQUIRE(predicate);
	return *predicate;
}

const Expression &LocalPredicate(const MappingTestReader &reader) {
	return Predicate(LocalFilter(reader));
}

Value ComparedConstant(const Expression &comparison) {
	return BoundComparisonExpression::Right(comparison.Cast<BoundFunctionExpression>())
	    .Cast<BoundConstantExpression>()
	    .GetValue();
}
} // namespace

TEST_CASE("Field-id mapping requires a match or an explicit default", "[multifile]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto reader = make_shared_ptr<MappingTestReader>();
	MultiFileReaderData reader_data(reader);
	MultiFileReader multi_file_reader;
	SimpleMultiFileList files({OpenFileInfo("mapping-test")});
	vector<MultiFileColumnDefinition> columns;
	columns.push_back(Field("required_field", LogicalType::INTEGER, 42));
	vector<ColumnIndex> indexes {ColumnIndex(0)};
	virtual_column_map_t virtual_columns;
	MultiFileColumnMapper mapper(*con.context, multi_file_reader, reader_data, columns, indexes, nullptr, files,
	                             virtual_columns);

	SECTION("Missing field without a default raises a recoverable error") {
		REQUIRE_THROWS_WITH(
		    mapper.CreateMapping(MultiFileColumnMappingMode::BY_FIELD_ID),
		    Catch::Contains("(field id 42) is missing from the file schema and has no default expression"));
	}
	SECTION("Matching field does not need a default") {
		reader->columns.push_back(Field("file_field", LogicalType::INTEGER, 42));
		REQUIRE(mapper.CreateMapping(MultiFileColumnMappingMode::BY_FIELD_ID) == ReaderInitializeType::INITIALIZED);
		REQUIRE(reader->column_ids.size() == 1);
	}
	SECTION("Explicit NULL and non-NULL defaults are accepted") {
		auto value = GENERATE(Value(LogicalType::INTEGER), Value::INTEGER(7));
		columns[0].default_expression = ConstantExpression::FromValue(value);
		REQUIRE(mapper.CreateMapping(MultiFileColumnMappingMode::BY_FIELD_ID) == ReaderInitializeType::INITIALIZED);
		REQUIRE(reader_data.expressions.size() == 1);
		REQUIRE(ValueOperations::NotDistinctFrom(reader_data.expressions[0]->Cast<BoundConstantExpression>().GetValue(),
		                                         value));
	}
	SECTION("Missing MAP key without a default raises a recoverable error") {
		auto map_type = LogicalType::MAP(LogicalType::INTEGER, LogicalType::INTEGER);
		columns[0] = Field("m", map_type, 1);
		columns[0].children.push_back(Field("key", LogicalType::INTEGER, 42));
		columns[0].children.push_back(Field("value", LogicalType::INTEGER, 43));
		auto local_map = Field("m", map_type, 1);
		MultiFileColumnDefinition key_value("key_value", ListType::GetChildType(map_type));
		key_value.children.push_back(Field("key", LogicalType::INTEGER, 99));
		key_value.children.push_back(Field("value", LogicalType::INTEGER, 43));
		local_map.children.push_back(key_value);
		reader->columns.push_back(local_map);
		REQUIRE_THROWS_WITH(
		    mapper.CreateMapping(MultiFileColumnMappingMode::BY_FIELD_ID),
		    Catch::Contains("(field id 42) is missing from the file schema and has no default expression"));
	}
	con.Rollback();
	REQUIRE_NO_FAIL(con.Query("SELECT 42"));
}

TEST_CASE("Files that store a column with the same type share the converted filter of the scan", "[multifile]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	MultiFileReader multi_file_reader;
	SimpleMultiFileList files({OpenFileInfo("mapping-test")});
	vector<MultiFileColumnDefinition> columns;
	columns.emplace_back("id", LogicalType::BIGINT);
	vector<ColumnIndex> indexes {ColumnIndex(0)};
	virtual_column_map_t virtual_columns;
	MultiFileConvertedFilters converted_filters;
	TableFilterSet filters;
	auto map_reader = [&](shared_ptr<MappingTestReader> reader, MultiFileColumnMappingMode mode, bool in_scan) {
		MultiFileReaderData reader_data(reader);
		if (in_scan) {
			reader_data.converted_filters = converted_filters;
		}
		MultiFileColumnMapper mapper(*con.context, multi_file_reader, reader_data, columns, indexes, &filters, files,
		                             virtual_columns);
		REQUIRE(mapper.CreateMapping(mode) == ReaderInitializeType::INITIALIZED);
		return reader;
	};
	auto map_file = [&](const LogicalType &stored_type, bool in_scan = true) {
		auto reader = make_shared_ptr<MappingTestReader>();
		reader->columns.emplace_back("id", stored_type);
		return map_reader(std::move(reader), MultiFileColumnMappingMode::BY_NAME, in_scan);
	};

	auto optional_list = [](vector<Value> constants) {
		return CreateOptionalFilterExpression(
		    ExpressionFilter::CreateInExpression(make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0ULL),
		                                         std::move(constants)),
		    LogicalType::BIGINT);
	};
	auto set_list = [&](vector<Value> constants) {
		filters.ClearFilters();
		filters.PushFilter(ProjectionIndex(0), make_uniq<ExpressionFilter>(optional_list(std::move(constants))));
	};

	SECTION("An IN list is converted once for a type") {
		set_list({Value::BIGINT(1), Value::BIGINT(40000), Value::BIGINT(3000000000)});
		auto first = map_file(LogicalType::INTEGER);
		auto second = map_file(LogicalType::INTEGER);
		auto small = map_file(LogicalType::SMALLINT);
		auto &first_list = LocalPredicate(*first);
		// the column and the constants that the type of the file can store
		REQUIRE(first_list.Cast<BoundOperatorExpression>().GetChildren().size() == 3);
		REQUIRE(&LocalPredicate(*second) == &first_list);
		auto &small_list = LocalPredicate(*small);
		REQUIRE(&small_list != &first_list);
		REQUIRE(small_list.Cast<BoundOperatorExpression>().GetChildren().size() == 2);
		// a file outside of the scan converts the list for itself
		auto alone = map_file(LogicalType::INTEGER, false);
		REQUIRE(&LocalPredicate(*alone) != &first_list);
		REQUIRE(LocalPredicate(*alone).Equals(first_list));
		// an equal filter that was built on its own finds the converted list
		set_list({Value::BIGINT(1), Value::BIGINT(40000), Value::BIGINT(3000000000)});
		REQUIRE(&LocalPredicate(*map_file(LogicalType::INTEGER)) == &first_list);
		// and a filter with another list does not
		set_list({Value::BIGINT(1), Value::BIGINT(40001), Value::BIGINT(3000000000)});
		auto other = map_file(LogicalType::INTEGER);
		REQUIRE(&LocalPredicate(*other) != &first_list);
		REQUIRE_FALSE(LocalPredicate(*other).Equals(first_list));
	}
	SECTION("A filter that cannot be converted is not tried again for a type") {
		// the constant of a range is not converted to a narrower type
		filters.PushFilter(ProjectionIndex(0), ExpressionFilter::CreateComparisonFilter(
		                                           ExpressionType::COMPARE_LESSTHAN, Value::BIGINT(10)));
		auto &filter = *filters.GetFilterByColumnIndex(ProjectionIndex(0)).Cast<ExpressionFilter>().expr;
		unique_ptr<Expression> converted;
		const MultiFileGlobalIndex column(0);
		REQUIRE_FALSE(converted_filters.Find(column, filter, LogicalType::INTEGER, converted));
		auto reader = map_file(LogicalType::INTEGER);
		REQUIRE(LocalFilter(*reader).Equals(filter));
		REQUIRE(converted_filters.Find(column, filter, LogicalType::INTEGER, converted));
		REQUIRE_FALSE(converted);
		REQUIRE_FALSE(converted_filters.Find(column, filter, LogicalType::SMALLINT, converted));
		REQUIRE_FALSE(converted_filters.Find(MultiFileGlobalIndex(1), filter, LogicalType::INTEGER, converted));
	}
	SECTION("A dynamic filter is converted for every file") {
		auto bound = make_shared_ptr<DynamicFilterData>(ExpressionType::COMPARE_EQUAL, Value::BIGINT(10));
		bound->SetValue(Value::BIGINT(10));
		filters.PushFilter(ProjectionIndex(0),
		                   make_uniq<ExpressionFilter>(CreateOptionalFilterExpression(
		                       CreateDynamicFilterExpression(bound, LogicalType::BIGINT), LogicalType::BIGINT)));
		auto first = map_file(LogicalType::INTEGER);
		bound->SetValue(Value::BIGINT(5));
		auto second = map_file(LogicalType::INTEGER);
		INFO(LocalFilter(*first).ToString() << " and " << LocalFilter(*second).ToString());
		REQUIRE(ComparedConstant(LocalPredicate(*first)) == Value::INTEGER(10));
		REQUIRE(ComparedConstant(LocalPredicate(*second)) == Value::INTEGER(5));
	}
	SECTION("An IN list next to a dynamic filter is converted once") {
		auto bound = make_shared_ptr<DynamicFilterData>(ExpressionType::COMPARE_EQUAL, Value::BIGINT(10));
		bound->SetValue(Value::BIGINT(10));
		auto filter = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND);
		filter->GetChildrenMutable().push_back(optional_list({Value::BIGINT(1), Value::BIGINT(2)}));
		filter->GetChildrenMutable().push_back(CreateOptionalFilterExpression(
		    CreateDynamicFilterExpression(bound, LogicalType::BIGINT), LogicalType::BIGINT));
		filters.PushFilter(ProjectionIndex(0), make_uniq<ExpressionFilter>(std::move(filter)));
		auto first = map_file(LogicalType::INTEGER);
		bound->SetValue(Value::BIGINT(5));
		auto second = map_file(LogicalType::INTEGER);
		auto &first_filters = LocalFilter(*first).Cast<BoundConjunctionExpression>().GetChildren();
		auto &second_filters = LocalFilter(*second).Cast<BoundConjunctionExpression>().GetChildren();
		INFO(LocalFilter(*first).ToString() << " and " << LocalFilter(*second).ToString());
		REQUIRE(first_filters.size() == 2);
		REQUIRE(second_filters.size() == 2);
		REQUIRE(&Predicate(*first_filters[0]) == &Predicate(*second_filters[0]));
		REQUIRE(ComparedConstant(Predicate(*first_filters[1])) == Value::INTEGER(10));
		REQUIRE(ComparedConstant(Predicate(*second_filters[1])) == Value::INTEGER(5));
	}
	SECTION("Files with one stored type and other field mappings convert a filter on a field separately") {
		auto global_type = LogicalType::STRUCT({{"x", LogicalType::BIGINT}, {"y", LogicalType::BIGINT}});
		columns[0] = Field("s", global_type, 1);
		columns[0].children.push_back(Field("x", LogicalType::BIGINT, 2));
		columns[0].children.push_back(Field("y", LogicalType::BIGINT, 3));
		// the first field of the scan
		vector<unique_ptr<Expression>> arguments;
		arguments.push_back(make_uniq<BoundReferenceExpression>(global_type, 0ULL));
		arguments.push_back(make_uniq<BoundConstantExpression>(Value::BIGINT(1)));
		BoundScalarFunction extract(GetExtractAtFunction());
		extract.SetReturnType(LogicalType::BIGINT);
		auto field = make_uniq<BoundFunctionExpression>(std::move(extract), std::move(arguments),
		                                                StructExtractAtFun::GetBindData(0));
		filters.PushFilter(
		    ProjectionIndex(0),
		    make_uniq<ExpressionFilter>(CreateOptionalFilterExpression(
		        ExpressionFilter::CreateInExpression(std::move(field), {Value::BIGINT(1)}), global_type)));
		// the files store the field of the scan as their first or as their second field
		auto map_struct_file = [&](int32_t first_id, int32_t second_id) {
			auto stored_type = LogicalType::STRUCT({{"a", LogicalType::INTEGER}, {"b", LogicalType::INTEGER}});
			auto reader = make_shared_ptr<MappingTestReader>();
			reader->columns.push_back(Field("s", stored_type, 1));
			reader->columns[0].children.push_back(Field("a", LogicalType::INTEGER, first_id));
			reader->columns[0].children.push_back(Field("b", LogicalType::INTEGER, second_id));
			return map_reader(std::move(reader), MultiFileColumnMappingMode::BY_FIELD_ID, true);
		};
		auto first = map_struct_file(2, 3);
		auto swapped = map_struct_file(3, 2);
		auto again = map_struct_file(2, 3);
		INFO(LocalFilter(*first).ToString() << " and " << LocalFilter(*swapped).ToString());
		REQUIRE_FALSE(LocalPredicate(*first).Equals(LocalPredicate(*swapped)));
		REQUIRE(LocalPredicate(*first).Equals(LocalPredicate(*again)));
		REQUIRE(&LocalPredicate(*first) != &LocalPredicate(*again));
	}
	con.Rollback();
}
