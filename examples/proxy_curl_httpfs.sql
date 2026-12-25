-- Example: reverse-proxy another site through a quackapi route, with outbound I/O
-- accelerated by curl_httpfs (libcurl MultiCurl) when that extension is loaded.
--
-- Prerequisites (once):
--   INSTALL curl_httpfs FROM community;
--   INSTALL quackapi FROM community;   -- or LOAD a local build
--
-- Recommended load order:
--   LOAD curl_httpfs;   -- sets HTTPUtil to MultiCurl; embeds/loads httpfs
--   LOAD quackapi;

LOAD curl_httpfs;
LOAD quackapi;

-- Confirm the outbound client is MultiCurl (curl_httpfs default).
SELECT curl_httpfs_http_util_name() AS curl_httpfs_util;
-- QuackAPI's selected backend is also visible in quackapi_servers() after serve.

-- Optional: libcurl verbose logs to stderr (proof that libcurl, not httplib, runs).
-- SET curl_httpfs_enable_verbose_logging = true;

-- Proxy route for one host. Clients call:  GET /proxy/<path on that host>
-- The host is part of the SQL: read_text() of an address from the request would also read this machine's files.
CREATE OR REPLACE ROUTE proxy GET '/proxy/{file:path}'
	PARAM file VARCHAR PATTERN '^[A-Za-z0-9_-][A-Za-z0-9_./-]*$' AS
SELECT
	$file AS requested_file,
	content AS body,
	length(content) AS bytes
FROM read_text('https://raw.githubusercontent.com/' || $file);

-- Health / diagnostics route (no outbound I/O).
CREATE OR REPLACE ROUTE http_util GET '/http_util' AS
SELECT curl_httpfs_http_util_name() AS http_util;

SELECT * FROM quackapi_serve(18080, host := '127.0.0.1');

-- Manual check (from another shell):
--   curl -sS http://127.0.0.1:18080/proxy/dentiny/duck-read-cache-fs/main/test/data/stock-exchanges.csv | head -c 200
--   curl -sS http://127.0.0.1:18080/http_util
--
-- Expect http_util body like: [{"http_util":"MultiCurl"}]
