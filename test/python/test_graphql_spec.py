"""Compares /graphql with graphql-core, the Python port of GraphQL's reference implementation.

- The introspection answer builds a valid schema there, and it is the one /graphql/schema.graphql describes.
- Random queries over random rows get the answer graphql-core gives when plain Python looks the rows up.
- Random damaged queries are refused by both or by neither.

Usage: uv run --with graphql-core==3.2.6 python test/python/test_graphql_spec.py DUCKDB_BINARY QUACKAPI_EXTENSION [SEED]
       [QUERIES]
"""

import difflib
import http.client
import json
import random
import socket
import subprocess
import sys
import time
from pathlib import Path

import graphql
from graphql import (
    GraphQLEnumType,
    GraphQLInputObjectType,
    GraphQLList,
    GraphQLNonNull,
    GraphQLObjectType,
    get_named_type,
    get_nullable_type,
)

TABLES = """
CREATE TABLE authors (id INTEGER PRIMARY KEY, name VARCHAR NOT NULL, age INTEGER, city VARCHAR, active BOOLEAN,
  boss_id INTEGER REFERENCES authors (id));
CREATE TABLE posts (id BIGINT PRIMARY KEY, author_id INTEGER REFERENCES authors (id), title VARCHAR, score DOUBLE,
  day DATE);
CREATE TABLE post_tags (post_id BIGINT REFERENCES posts (id), tag VARCHAR, weight INTEGER, PRIMARY KEY (post_id, tag));
CREATE TABLE cities (name VARCHAR, country VARCHAR);
"""
EXPOSE = """
CREATE GRAPHQL RELATION home ON authors (city) REFERENCES cities (name) INVERSE people;
CREATE GRAPHQL FOR TABLE authors, posts, post_tags, cities;
"""

COLUMNS = {
    "authors": ["id", "name", "age", "city", "active", "boss_id"],
    "posts": ["id", "author_id", "title", "score", "day"],
    "post_tags": ["post_id", "tag", "weight"],
    "cities": ["name", "country"],
}
KEYS = {"authors": ["id"], "posts": ["id"], "post_tags": ["post_id", "tag"], "cities": []}
# (table, field): (columns, target, target columns, whether there can be many)
RELATIONS = {
    ("authors", "boss"): (["boss_id"], "authors", ["id"], False),
    ("authors", "authors"): (["id"], "authors", ["boss_id"], True),
    ("authors", "posts"): (["id"], "posts", ["author_id"], True),
    ("authors", "home"): (["city"], "cities", ["name"], False),
    ("cities", "people"): (["name"], "authors", ["city"], True),
    ("posts", "author"): (["author_id"], "authors", ["id"], False),
    ("posts", "post_tags"): (["id"], "post_tags", ["post_id"], True),
    ("post_tags", "post"): (["post_id"], "posts", ["id"], False),
}
NAMES = ["Ada", "Bob", "Cy", "Dee", "Élan", "it's", 'q"q', "a\\b", "", "100%", "日本"]
CITIES = ["Oslo", "Rome", "Lima", None]
DAYS = ["2026-01-01", "2026-02-28", "2025-12-31", None]


def make_rows(rng):
    authors = [
        {
            "id": i,
            "name": rng.choice(NAMES),
            "age": rng.choice([None, 20, 30, 40]),
            "city": rng.choice(CITIES),
            "active": rng.choice([True, False, None]),
            "boss_id": rng.choice([None, *range(1, i)]),
        }
        for i in range(1, 13)
    ]
    posts = [
        {
            "id": i,
            "author_id": rng.choice([None, *range(1, 9)]),
            "title": rng.choice([*NAMES, None]),
            "score": rng.choice([None, 0.5, 1.5, 2.0, -3.0]),
            "day": rng.choice(DAYS),
        }
        for i in range(1, 31)
    ]
    tags = [
        {"post_id": post, "tag": tag, "weight": rng.choice([None, 1, 2, 3])}
        for post in range(1, 31)
        for tag in ("a", "b", "c", "d")
        if rng.random() < 0.4
    ]
    # Unique names: which of two equal ones a relation answers with is not defined.
    cities = [{"name": "Oslo", "country": "NO"}, {"name": "Rome", "country": None}, {"name": "Paris", "country": "FR"}]
    return {"authors": authors, "posts": posts, "post_tags": tags, "cities": cities}


def sql_value(value):
    if value is None:
        return "NULL"
    if isinstance(value, str):
        return "'" + value.replace("'", "''") + "'"
    return str(value)


def inserts(rows):
    return "".join(
        f"INSERT INTO {table} VALUES ({', '.join(sql_value(row[column]) for column in COLUMNS[table])});\n"
        for table, items in rows.items()
        for row in items
    )


class Reference:
    """Looks up rows the way the guide says the API does."""

    def __init__(self, rows):
        self.rows = rows

    def matches(self, table, row, where):
        """SQL's three values: True, False and None."""
        if where is None:
            return True
        results = [True]
        for name, condition in where.items():
            if condition is None:
                continue
            if name == "AND":
                results += [self.matches(table, row, item) for item in condition]
            elif name == "OR":
                answers = [self.matches(table, row, item) for item in condition]
                results.append(True if True in answers else None if None in answers else False)
            elif name == "NOT":
                results.append(self.matches(table, row, condition) is not True)
            elif name in COLUMNS[table]:
                results += [self.compare(row[name], op, value) for op, value in condition.items()]
            else:
                target = RELATIONS[table, name][1]
                results.append(
                    any(self.matches(target, other, condition) is True for other in self.related(table, row, name))
                )
        return False if False in results else None if None in results else True

    @staticmethod
    def compare(value, op, operand):
        if op == "isnull":
            return (value is None) == operand
        if op == "ne":
            return value != operand
        if op == "in" and not operand:
            return False
        if value is None:
            return None
        return {
            "eq": lambda: value == operand,
            "gt": lambda: value > operand,
            "gte": lambda: value >= operand,
            "lt": lambda: value < operand,
            "lte": lambda: value <= operand,
            "in": lambda: value in operand,
            "contains": lambda: operand in value,
            "icontains": lambda: operand.lower() in value.lower(),
            "startswith": lambda: value.startswith(operand),
        }[op]()

    def related(self, table, row, name):
        columns, target, target_columns, _ = RELATIONS[table, name]
        values = [row[column] for column in columns]
        if None in values:
            return []
        return [other for other in self.rows[target] if [other[column] for column in target_columns] == values]

    def select(self, table, rows, args):
        rows = [row for row in rows if self.matches(table, row, args.get("where")) is True]
        order = [pair for item in args.get("order_by") or [] for pair in item.items()]
        if args.get("after") is not None:
            key = KEYS[table][0]
            down = bool(order) and order[0][1] == "desc"
            rows = [row for row in rows if (row[key] < args["after"] if down else row[key] > args["after"])]
        for name, direction in reversed([*order, *((key, "asc") for key in KEYS[table])]):
            rows = sort_by(rows, lambda row, name=name: row[name], direction)
        return rows[args["offset"] :][: args["limit"]]

    def groups(self, table, args):
        groups = {}
        for row in self.rows[table]:
            if self.matches(table, row, args.get("where")) is True:
                groups.setdefault(tuple((column, row[column]) for column in dict.fromkeys(args["by"])), []).append(row)
        result = [{"_group": dict(key), "_rows": rows} for key, rows in groups.items()]
        orders = []
        for item in args.get("order_by") or []:
            for name, direction in item.items():
                if name == "count":
                    orders.append((lambda group: len(group["_rows"]), direction))
                elif name == "key":
                    orders += [((lambda group, c=column: group["_group"][c]), way) for column, way in direction.items()]
                else:
                    orders += [
                        ((lambda group, f=name, c=column: aggregate(f, c, group["_rows"])), way)
                        for column, way in direction.items()
                    ]
        orders += [((lambda group, c=column: group["_group"][c]), "asc") for column in args["by"]]
        for value, direction in reversed(orders):
            result = sort_by(result, value, direction)
        return result[args["offset"] :][: args["limit"]]

    def resolve(self, source, info, **args):
        name = info.field_name
        parent = info.parent_type.name
        if parent == "Query":
            for table in sorted(self.rows, key=len, reverse=True):
                if name == table:
                    return [{"_table": table, **row} for row in self.select(table, self.rows[table], args)]
                if name == f"{table}_aggregate":
                    return {"_rows": [r for r in self.rows[table] if self.matches(table, r, args.get("where")) is True]}
                if name == f"{table}_groups":
                    return self.groups(table, args)
                if name.startswith(f"{table}_by_"):
                    found = [row for row in self.rows[table] if all(row[key] == value for key, value in args.items())]
                    return {"_table": table, **found[0]} if found else None
        if parent in self.rows:
            if name in COLUMNS[parent]:
                return source[name]
            if name.endswith("_aggregate"):
                relation = name.removesuffix("_aggregate")
                target = RELATIONS[parent, relation][1]
                rows = self.related(parent, source, relation)
                return {"_rows": [row for row in rows if self.matches(target, row, args.get("where")) is True]}
            _, target, _, many = RELATIONS[parent, name]
            rows = self.related(parent, source, name)
            if many:
                rows = self.select(target, rows, args)
                return [{"_table": target, **row} for row in rows]
            return {"_table": target, **rows[0]} if rows else None
        if parent.endswith("_group_key"):
            return source.get(name)
        if name == "count":
            return len(source["_rows"])
        if name == "key":
            return source["_group"]
        if "_function" in source:
            return aggregate(source["_function"], name, source["_rows"])
        return {"_function": name, "_rows": source["_rows"]}


def sort_by(rows, value, direction):
    known = sorted((row for row in rows if value(row) is not None), key=value, reverse=direction == "desc")
    return known + [row for row in rows if value(row) is None]


def aggregate(function, column, rows):
    values = [row[column] for row in rows if row[column] is not None]
    if function == "count_distinct":
        return len(set(values))
    if not values:
        return None
    return {"sum": sum, "min": min, "max": max, "avg": lambda items: sum(items) / len(items)}[function](values)


class QueryMaker:
    """Writes random queries that are valid for the schema."""

    def __init__(self, rng, schema):
        self.rng = rng
        self.schema = schema
        self.aliases = 0
        self.variables = {}
        self.fragments = []

    def query(self):
        self.variables = {}
        self.fragments = []
        body = self.selections(self.schema.query_type, self.rng.randint(2, 5))
        head = ""
        if self.variables:
            head = "query Q(" + ", ".join(f"${name}: {type_}" for name, (type_, _) in self.variables.items()) + ") "
        values = {name: value for name, (_, value) in self.variables.items()}
        return head + body + " ".join(self.fragments), values

    def selections(self, type_, depth):
        fields = [field for field in type_.fields.items() if depth > 1 or not is_object(field[1].type)]
        if not fields:
            return "{ __typename }"
        parts = []
        for name, field in self.rng.sample(fields, self.rng.randint(1, min(4, len(fields)))):
            self.aliases += 1
            text = f"a{self.aliases}: {name}" if self.rng.random() < 0.6 or type_ is self.schema.query_type else name
            text += self.arguments(field)
            if self.rng.random() < 0.05:
                text += self.rng.choice([" @include(if: true)", " @skip(if: false)", " @skip(if: true)"])
            if is_object(field.type):
                text += " " + self.selections(get_named_type(field.type), depth - 1)
            chance = self.rng.random()
            if chance < 0.05:
                text = f"... on {type_.name} {{ {text} }}"
            elif chance < 0.1:
                fragment = f"F{len(self.fragments)}"
                self.fragments.append(f"fragment {fragment} on {type_.name} {{ {text} }}")
                text = f"...{fragment}"
            parts.append(text)
        if self.rng.random() < 0.1:
            parts.append("__typename")
        return "{ " + " ".join(parts) + " }"

    def arguments(self, field):
        values = {}
        for name, argument in field.args.items():
            required = isinstance(argument.type, GraphQLNonNull)
            if name == "after" and "order_by" in values:
                continue
            if name in ("limit", "offset"):
                if self.rng.random() < 0.7:
                    values[name] = self.rng.randint(0, 5)
            elif required or self.rng.random() < 0.35:
                values[name] = self.value(argument.type, 3)
        if "by" in values:
            for item in values.get("order_by", []):
                if "key" in item:
                    item["key"] = {self.rng.choice(values["by"]): Enum("desc")}
        if get_named_type(field.type).name == "cities" and "order_by" in field.args:
            # Without a key, only an order that was asked for is one.
            values["order_by"] = [{"name": Enum(self.rng.choice(["asc", "desc"]))}]
        parts = []
        for name, value in values.items():
            text = literal(value)
            if self.rng.random() < 0.2:
                variable = f"v{len(self.variables)}"
                self.variables[variable] = (str(field.args[name].type), plain(value))
                text = f"${variable}"
            parts.append(f"{name}: {text}")
        return f"({', '.join(parts)})" if parts else ""

    def value(self, type_, depth):
        type_ = get_nullable_type(type_)
        if isinstance(type_, GraphQLList):
            count = self.rng.choice([1, 1, 2, 3])
            return [self.value(type_.of_type, depth) for _ in range(count)]
        if isinstance(type_, GraphQLEnumType):
            return Enum(self.rng.choice(list(type_.values)))
        if isinstance(type_, GraphQLInputObjectType):
            fields = [
                (name, field)
                for name, field in type_.fields.items()
                if depth > 0 or not isinstance(get_named_type(field.type), GraphQLInputObjectType)
            ]
            # graphql-core puts the fields of an input object in the schema's order, and an order_by would lose its own.
            count = 1 if "order" in type_.name else self.rng.choice([1, 1, 2])
            chosen = self.rng.sample(fields, min(len(fields), count))
            return {name: self.value(field.type, depth - 1) for name, field in chosen}
        return {
            "Int": lambda: self.rng.choice([0, 1, 2, 3, 8, 20, 30]),
            "BigInt": lambda: self.rng.choice([1, 2, 5, 17]),
            "Float": lambda: self.rng.choice([0.5, 1.5, -3.0, 2]),
            "Boolean": lambda: self.rng.random() < 0.5,
            "String": lambda: self.rng.choice([*NAMES, "a", "b", "Oslo", "NO"]),
            "Date": lambda: self.rng.choice(DAYS[:3]),
        }[type_.name]()


class Enum(str):
    __slots__ = ()


def is_object(type_):
    return isinstance(get_named_type(type_), GraphQLObjectType)


def plain(value):
    if isinstance(value, dict):
        return {name: plain(item) for name, item in value.items()}
    return [plain(item) for item in value] if isinstance(value, list) else value


def literal(value):
    if isinstance(value, Enum):
        return str(value)
    if isinstance(value, dict):
        return "{" + ", ".join(f"{name}: {literal(item)}" for name, item in value.items()) + "}"
    if isinstance(value, list):
        return "[" + ", ".join(map(literal, value)) + "]"
    return json.dumps(value)


def damage(rng, query):
    """Change a few tokens."""
    tokens = query.replace("(", " ( ").replace(")", " ) ").replace("{", " { ").replace("}", " } ")
    tokens = tokens.replace(":", " : ").replace(",", " , ").replace("[", " [ ").replace("]", " ] ").split(" ")
    tokens = [token for token in tokens if token]
    for _ in range(rng.choice([1, 1, 2])):
        at = rng.randrange(len(tokens))
        choice = rng.random()
        if choice < 0.3:
            del tokens[at]
        elif choice < 0.6:
            tokens[at] = rng.choice(tokens)
        elif choice < 0.8:
            tokens.insert(at, rng.choice([*tokens, "null", "$v0", "3", '"x"', "...", "@skip(if: true)", "&", "1.5"]))
        else:
            other = rng.randrange(len(tokens))
            tokens[at], tokens[other] = tokens[other], tokens[at]
        if not tokens:
            return "{"
    return " ".join(tokens)


def scalar_literals(schema):
    """Introspection does not say what a custom scalar accepts, and graphql-core then accepts anything."""

    def accept(*kinds):
        def parse(node, _variables=None):
            if not isinstance(node, kinds):
                raise graphql.GraphQLError(f"Not a value for this scalar: {graphql.print_ast(node)}", node)
            return graphql.value_from_ast_untyped(node)

        return parse

    schema.type_map["BigInt"].parse_literal = accept(graphql.IntValueNode, graphql.StringValueNode)
    schema.type_map["Date"].parse_literal = accept(graphql.StringValueNode)


class Server:
    def __init__(self, binary, extension, setup):
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        self.process = subprocess.Popen(
            [binary, "-unsigned"],
            stdin=subprocess.PIPE,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
            text=True,
        )
        self.process.stdin.write(
            f"LOAD '{extension}';\n{setup}\nFROM quackapi_serve({port}, http_client := 'httplib');\n"
        )
        self.process.stdin.flush()
        self.connection = http.client.HTTPConnection("127.0.0.1", port, timeout=20)
        for _ in range(200):
            try:
                self.connection.connect()
                return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("The server did not start")

    def get(self, path):
        self.connection.request("GET", path)
        return self.connection.getresponse().read().decode()

    def ask(self, query, variables=None):
        body = json.dumps({"query": query, "variables": variables or {}})
        self.connection.request("POST", "/graphql", body, {"Content-Type": "application/json"})
        try:
            return json.loads(self.connection.getresponse().read())
        except TimeoutError:
            sys.exit(f"NO ANSWER in 20 seconds: {body}")

    def ask_without_type(self, **headers):
        self.connection.request("POST", "/graphql", b'{"query": "{ __typename }"}', headers)
        answer = self.connection.getresponse()
        answer.read()
        return answer.status

    def stop(self):
        self.process.stdin.close()
        self.process.kill()


def same(a, b):
    """Equal, in the same order of fields, with room for the last digit of a float."""
    if isinstance(a, dict) and isinstance(b, dict):
        return list(a) == list(b) and all(same(a[name], b[name]) for name in a)
    if isinstance(a, list) and isinstance(b, list):
        return len(a) == len(b) and all(map(same, a, b))
    if isinstance(a, float) or isinstance(b, float):
        return a is not None and b is not None and abs(a - b) < 1e-9
    return a == b and type(a) is type(b)


def refused(answer):
    codes = {error["extensions"]["code"] for error in answer.get("errors", [])}
    return bool(codes & {"GRAPHQL_PARSE_FAILED", "GRAPHQL_VALIDATION_FAILED"})


def main():
    binary, extension = sys.argv[1], str(Path(sys.argv[2]).resolve())
    seed = int(sys.argv[3]) if len(sys.argv) > 3 else 1
    count = int(sys.argv[4]) if len(sys.argv) > 4 else 2000
    rng = random.Random(seed)
    rows = make_rows(rng)
    server = Server(binary, extension, TABLES + inserts(rows) + EXPOSE)
    failures = 0
    try:
        introspection = server.ask(
            graphql.get_introspection_query(
                specified_by_url=True, directive_is_repeatable=True, schema_description=True
            )
        )
        schema = graphql.build_client_schema(introspection["data"])
        assert not graphql.validate_schema(schema), graphql.validate_schema(schema)
        described = graphql.build_schema(server.get("/graphql/schema.graphql"))
        assert not graphql.find_breaking_changes(schema, described), graphql.find_breaking_changes(schema, described)
        texts = [graphql.print_schema(graphql.lexicographic_sort_schema(item)) for item in (schema, described)]
        difference = "\n".join(difflib.unified_diff(texts[0].split("\n"), texts[1].split("\n"), lineterm="", n=1))
        assert not difference, difference

        # A browser sends a body without a type to another site without asking first, but it names the origin.
        assert server.ask_without_type() == 200
        assert server.ask_without_type(Origin="https://other.example") == 415

        scalar_literals(schema)
        maker = QueryMaker(rng, schema)
        reference = Reference(rows)
        counts = {"answered": 0, "too complex": 0, "both refused": 0, "both accepted": 0}
        for _ in range(count):
            query, variables = maker.query()
            document = graphql.parse(query)
            errors = graphql.validate(schema, document)
            assert not errors, f"The test wrote an invalid query: {query}\n{errors}"
            expected = graphql.execute_sync(
                schema, document, variable_values=variables, field_resolver=reference.resolve
            )
            assert not expected.errors, f"The reference failed on {query}\n{expected.errors}"
            answer = server.ask(query, variables)
            if answer.get("errors") and answer["errors"][0]["extensions"]["code"] == "QUERY_TOO_COMPLEX":
                counts["too complex"] += 1
            elif "errors" in answer or not same(answer["data"], json.loads(json.dumps(expected.data))):
                failures += 1
                print("DIFFERENT ANSWER", query, json.dumps(variables), "\n  quackapi ", json.dumps(answer))
                print("  reference", json.dumps(expected.data))
            else:
                counts["answered"] += 1

            broken = damage(rng, query)
            try:
                problems = graphql.validate(schema, graphql.parse(broken))
            except graphql.GraphQLSyntaxError as error:
                problems = [error]
            answer = server.ask(broken, variables)
            if refused(answer) != bool(problems):
                failures += 1
                print(
                    "DIFFERENT VERDICT",
                    broken,
                    "\n  quackapi ",
                    json.dumps(answer)[:400],
                    "\n  reference",
                    problems[:3],
                )
            else:
                counts["both refused" if problems else "both accepted"] += 1
            if failures >= 10:
                break
    finally:
        server.stop()
    print(f"seed {seed}: {failures} differences, {counts}")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
