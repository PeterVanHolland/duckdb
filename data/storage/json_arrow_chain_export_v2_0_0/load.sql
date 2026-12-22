COPY d FROM 'json_arrow_chain_export_v2_0_0/d.csv' (FORMAT 'csv', allow_quoted_nulls false, quote '"', delimiter ',', header 1);
COPY o FROM 'json_arrow_chain_export_v2_0_0/o.csv' (FORMAT 'csv', allow_quoted_nulls false, quote '"', delimiter ',', header 1);
