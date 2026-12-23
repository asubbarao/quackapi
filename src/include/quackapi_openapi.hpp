#pragma once

#include "duckdb/common/string.hpp"

namespace duckdb {

class DatabaseInstance;

//! What quackapi_serve(api_title := ...) and its relatives put at the top of the docs. Empty = the default.
struct QuackapiApiInfo {
	string title;
	string version;
	string description;
	//! Describe errors as problem details, as error_format := 'problem' sends them.
	bool problem_errors = false;
};

//! Build an OpenAPI 3.1 document from the live route + auth registries.
//! Response column names/types come from Prepare() metadata (no execute).
//! Path params :id/{id} → {id}; query params = handler $params minus path/claims.
//! require_auth → security; CREATE AUTH kinds → components.securitySchemes.
//! Built-in — not registered in quackapi_routes().
string BuildOpenApiDocument(DatabaseInstance &db, const QuackapiApiInfo &info = {});

//! Swagger UI HTML shell that loads /openapi.json (CDN assets).
string OpenApiDocsHtml();

//! Optional Redoc shell at /redoc.
string OpenApiRedocHtml();

} // namespace duckdb
