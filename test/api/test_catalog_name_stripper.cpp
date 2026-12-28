#include "catch.hpp"

#include "duckdb/parser/catalog_name_stripper.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/statement/select_statement.hpp"

using namespace duckdb;

TEST_CASE("CatalogNameStripper asks for the name of a function that is left without a qualifier", "[api]") {
	Parser parser(ParserOptions::Builtin());
	parser.ParseQuery("SELECT db1.f(db1.s.g(1)), h(2), db1.w(3) OVER (), db1.kept(4) FROM db1.t(db1.f(5))");
	REQUIRE(parser.statements.size() == 1);
	auto &select = parser.statements[0]->Cast<SelectStatement>();

	idx_t asked = 0;
	CatalogNameStripper::unqualified_function_t function_name = [&](const QualifiedName &name, bool table_function) {
		asked++;
		if (name.Name() == "kept") {
			return name;
		}
		return QualifiedName(Identifier(), table_function ? "tf" : "sf", name.Name());
	};
	CatalogNameStripper::Strip(*select.node, "db1", nullptr, nullptr, function_name);
	REQUIRE(select.ToString() == "SELECT sf.f(s.g(1)), h(2), sf.w(3) OVER (), db1.kept(4) FROM tf.t(sf.f(5))");
	REQUIRE(asked == 5);
	REQUIRE(CatalogNameStripper::StripFunctionName(QualifiedName("f"), "db1", function_name) == QualifiedName("f"));
	REQUIRE(asked == 5);
}
