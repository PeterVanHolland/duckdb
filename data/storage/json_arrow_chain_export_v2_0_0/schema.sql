CREATE TABLE d(k INTEGER, x VARCHAR DEFAULT((CAST('{"a": {"b": "dflt"}}' AS "JSON") -> ('a' ->> 'b'))), CHECK(((CAST('{"a": {"b": "c"}}' AS "JSON") -> ('a' ->> 'b')) IS NOT NULL)));
CREATE TABLE o(k INTEGER, j JSON);
CREATE MACRO total2024 (j) AS ((j -> ('2024' ->> 'total')));
CREATE MACRO keys () AS TABLE (SELECT k, (j -> ('a' ->> 'b')) AS x FROM o);
CREATE VIEW v_index AS SELECT k, ((j -> 'arr') -> (0 ->> 'n')) AS x FROM o;
CREATE VIEW v_json_key AS SELECT k, (j -> ('2024' ->> 'total')) AS x FROM o;
CREATE VIEW v_unnamed AS SELECT k, (j -> ('a' ->> 'b')) FROM o;
CREATE VIEW w_outer AS SELECT k, "(j -> ('a' ->> 'b'))" AS x FROM v_unnamed;

