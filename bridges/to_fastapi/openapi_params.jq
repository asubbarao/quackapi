# One row per parameter of each operation the server documents.
# A user-defined type is a reference to its schema.
. as $document
| def described: (.anyOf[0]? // .)
    | if ."$ref" then $document.components.schemas[."$ref" | split("/") | last] else . end;
.paths[][] | .operationId as $op | (.parameters // []) | to_entries[]
| {op: $op, position: .key, name: .value.name, place: .value.in, required: .value.required,
   type: (.value.schema | described | .type), format: (.value.schema | described | .format)}
