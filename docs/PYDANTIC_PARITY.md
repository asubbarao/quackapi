# Native request validation and Pydantic parity

QuackAPI validates request inputs with DuckDB values and JSON rather than a
mandatory Python/Pydantic process. It keeps FastAPI-compatible 422 envelopes
(detail[].loc, msg, type) so existing clients can handle validation responses
without a second error protocol.

## Use DuckDB types for a request body

~~~
CREATE ROUTE create_cart POST '/carts'
  BODY TYPE '{"items":[{"sku":"VARCHAR","qty":"INTEGER"}]}'
  AS
SELECT array_length($body.items) AS item_count;
~~~

BODY TYPE is the native DuckDB json_transform structure syntax. At request time
QuackAPI calls json_transform_strict, derives the matching DuckDB type, and
binds $body as the corresponding STRUCT, LIST, or scalar. The route handler
uses $body.items directly; it does not repeat a STRUCT cast. No Pydantic
runtime and no JSON Schema extension are needed for this path. A failed
transform returns 422 before handler SQL runs.

BODY TYPE accepts values DuckDB can convert, including compatible JSON strings
for numeric columns. For exact JSON-token types and field constraints, compose
it with BODY SCHEMA:

~~~
CREATE ROUTE create_cart_strict POST '/carts/strict'
  BODY TYPE '{"items":[{"sku":"VARCHAR","qty":"INTEGER"}]}'
  BODY SCHEMA '{"type":"object","required":["items"],"properties":{"items":{"type":"array","items":{"type":"object","required":["sku","qty"],"properties":{"sku":{"type":"string","minLength":1},"qty":{"type":"integer","minimum":1}}}}}}'
  AS SELECT array_length($body.items) AS item_count;
~~~

BODY SCHEMA is the strict/constraint layer: it supplies JSON Schema type,
required, bounds, length, enum, pattern, and nested-array checks. The optional
community json_schema extension is used only when that clause is declared.

## Error and null behavior

| Input situation | Native behavior |
|---|---|
| Several missing or invalid handler parameters | One 422 containing every independent field error; locations retain body, path, query, header, or cookie. |
| Nested BODY SCHEMA failure | A validator JSON Pointer such as /items/0/qty becomes ["body","items",0,"qty"]. |
| Field absent | PARAM ... DEFAULT ... applies its declared default; DEFAULT NULL binds SQL NULL. |
| Explicit JSON null | Distinct from a missing member and from the string "null". It binds SQL NULL when a BODY SCHEMA accepts null, the parameter declares DEFAULT NULL, or the parameter is JSON or VARIANT without constraints. |
| JSON string "null" | Remains a string and is type-checked normally. |
| Query/path integers | Reject decimal and scientific spellings that DuckDB would otherwise round; constraints run after a successful native cast. |
| Numbers of a JSON body for an integer | `5.0` is 5, as in Pydantic; `1.5` is refused. |
| Decimals | More decimal places than the type has are refused (`decimal_max_places`). |
| Dates and timestamps | A `DATE` refuses a time other than midnight. A `TIMESTAMP` has no offset, so one that is sent is applied and the value is in UTC; use `TIMESTAMPTZ` to say so in the type. |
| `PARAM ... JSON` | Any JSON value, bound as `JSON`: `"12"` stays a string and `12` a number. In a query, header or form it is JSON text. |

### Error types

A value of the wrong type is named as Pydantic 2 names it, with the same message:

| DuckDB type | Text that cannot be read | A JSON value of another kind, or null |
|---|---|---|
| Integers | `int_parsing` | `int_type`, or `int_from_float` for `1.5` |
| `FLOAT`, `DOUBLE` | `float_parsing` | `float_type` |
| `DECIMAL` | `decimal_parsing` | `decimal_type` |
| `BOOLEAN` | `bool_parsing` | `bool_type`, or `bool_parsing` for a whole number |
| `VARCHAR` | `string_unicode`, when it is not UTF-8 | `string_type`, for null |
| `DATE` | `date_from_datetime_parsing` | `date_type` |
| `TIMESTAMP`, `TIMESTAMPTZ` | `datetime_from_date_parsing` | `datetime_type` |
| `TIME` | `time_parsing` | `time_type` |
| `INTERVAL` | `time_delta_parsing` | `time_delta_type` |
| `UUID` | `uuid_parsing` | `uuid_type` |
| An `ENUM` | `enum` | `enum` |
| A list | `list_type` | `list_type` |
| `STRUCT` | `model_attributes_type` | `model_attributes_type` |
| `MAP` | `dict_type` | `dict_type` |
| `JSON` | `json_invalid` | |

A number outside the range of its type is `less_than_equal` or `greater_than_equal` with the limit of the type, and a
`DECIMAL` with too many digits is `decimal_max_digits`, `decimal_whole_digits` or `decimal_max_places`. Types that Pydantic
does not have, and values that the handler's own SQL refuses, are `value_error`. FastAPI also sends `input` and `ctx`,
which are left out here. Unlike Pydantic, a `VARCHAR` takes a JSON number or boolean as its text.

Declare `PARAM value VARIANT` when a request field accepts arbitrary JSON. For a
JSON body field, QuackAPI binds the JSON token as a native DuckDB `VARIANT`,
preserving object, list, scalar, and nested-null shapes; a JSON string such as
`"123"` stays distinct from the number `123`. An unconstrained VARIANT accepts
explicit null; a missing required field still fails validation. Constrained
VARIANT parameters accept null only through DEFAULT NULL or an accepting BODY
SCHEMA. Query, path, header, cookie, and form
values arrive as text, so a `VARIANT` parameter at those locations contains a
VARIANT string: a query value such as `[1]` is not parsed as a JSON array.
`PARAM ... DEFAULT` literals keep their declared SQL literal type for VARIANT
defaults.

## OpenAPI

/openapi.json publishes BODY SCHEMA directly as the operation requestBody. A
BODY TYPE-only route recursively projects its declared STRUCT fields, LIST
items, and scalar formats into OpenAPI properties, items, and types. The exact
native declaration remains in x-duckdb-json-transform. When both clauses are
present, OpenAPI intersects the JSON Schema and the generated native shape.
OpenAPI uses `{}` for a `VARIANT` JSON value, meaning any JSON shape; a
VARIANT parameter on a text wire location is documented as a string.
Numeric constraints require a JSON number and length constraints require a
string. OpenAPI describes these body alternatives and keeps declared BODY
SCHEMA/BODY TYPE restrictions through `allOf`. Nullable VARIANT defaults use
OpenAPI 3.1's JSON Schema null alternative.

## Deliberate boundaries

The native surface covers typed scalar, root LIST, and STRUCT request bodies;
required/default/null behavior; aggregate parameter errors; body-path errors;
and numeric/string parameter constraints. It does not import or execute Python
field_validator/model_validator functions, Python default_factory, or arbitrary
custom Pydantic types. Express those policies as DuckDB SQL, constraints, or a
declared JSON Schema and keep the validation close to the tables that own the
data.

FastAPI documents nested models and lists as request-body data that is
converted, validated, and included in OpenAPI. Pydantic documents coercion as
the default and strict validation as an opt-in configuration. QuackAPI maps
those contracts onto DuckDB typed values and explicit schema clauses:
[FastAPI nested bodies](https://fastapi.tiangolo.com/tutorial/body-nested-models/),
[FastAPI request bodies](https://fastapi.tiangolo.com/tutorial/body/), and
[Pydantic strict configuration](https://docs.pydantic.dev/latest/api/config/).
