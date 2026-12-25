#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {

class DatabaseInstance;
struct QuackapiRoute;

//! What quackapi_serve(api_title := ...) and its relatives put at the top of the docs. Empty = the default.
struct QuackapiApiInfo {
	string title;
	string version;
	string description;
	//! openapi := '<json>': merged into the finished document. Contact, licence, servers, tag notes, webhooks, ...
	string openapi;
	//! Paths of the pages and the document. Empty: not served.
	string docs_url = "/docs";
	string redoc_url = "/redoc";
	string openapi_url = "/openapi.json";
	//! Where the pages load Swagger UI's and ReDoc's files from. Empty: public CDNs.
	string docs_assets;
	//! JSON object of Swagger UI settings.
	string swagger_ui_parameters;
	//! Describe errors as problem details, as error_format := 'problem' sends them.
	bool problem_errors = false;
};

//! Build an OpenAPI 3.1 document from the live route + auth registries.
//! Response column names/types come from Prepare() metadata (no execute).
//! Path params :id/{id} → {id}; query params = handler $params minus path/claims.
//! require_auth → security; CREATE AUTH kinds → components.securitySchemes.
//! Built-in — not registered in quackapi_routes().
string BuildOpenApiDocument(DatabaseInstance &db, const QuackapiApiInfo &info = {});
//! The same document for the given routes only. `inline_types` writes user-defined types where they are used, with
//! their name as the title, in place of a reference to components.schemas.
string BuildOpenApiDocument(DatabaseInstance &db, const vector<QuackapiRoute> &routes, const QuackapiApiInfo &info,
                            bool inline_types);

//! Swagger UI HTML shell that loads /openapi.json (CDN assets).
string OpenApiDocsHtml(const QuackapiApiInfo &info);

//! Optional Redoc shell at /redoc.
string OpenApiRedocHtml(const QuackapiApiInfo &info);

} // namespace duckdb
