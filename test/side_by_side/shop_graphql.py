"""The GraphQL part of the shop, with Strawberry, the library FastAPI's documentation recommends.

Data loaders fetch the essays of all authors in one query, as its documentation says to do.
"""

from collections import defaultdict
from datetime import date

import duckdb
import strawberry
from fastapi.concurrency import run_in_threadpool
from strawberry.dataloader import DataLoader
from strawberry.fastapi import GraphQLRouter
from strawberry.schema.config import StrawberryConfig

SETUP = """
CREATE TABLE authors (id INTEGER PRIMARY KEY, name VARCHAR NOT NULL);
INSERT INTO authors SELECT i, 'Author ' || i FROM range(1, 101) t(i);
CREATE TABLE essays (
  id INTEGER PRIMARY KEY,
  author_id INTEGER NOT NULL REFERENCES authors (id),
  title VARCHAR NOT NULL,
  words INTEGER NOT NULL CHECK (words > 0),
  published DATE
);
INSERT INTO essays SELECT i, 1 + i % 100, 'Essay ' || i, 100 + i, DATE '2020-01-01' + i::INTEGER FROM range(1, 2001) t(i);
"""


@strawberry.type
class Author:
    id: int
    name: str

    @strawberry.field
    async def essays(self, info: strawberry.Info, limit: int = 100) -> list["Essay"]:
        return (await info.context["essays_of_author"].load(self.id))[:limit]


@strawberry.type
class Essay:
    id: int
    author_id: int
    title: str
    words: int
    published: date | None

    @strawberry.field
    async def author(self, info: strawberry.Info) -> Author:
        return await info.context["author"].load(self.author_id)


@strawberry.input
class NewEssay:
    id: int
    author_id: int
    title: str
    words: int
    published: date | None = None


def graphql_router(database: duckdb.DuckDBPyConnection) -> GraphQLRouter:
    database.execute(SETUP)

    async def read(kind, sql, *values):
        def run():
            with database.cursor() as connection:
                names = [column[0] for column in connection.execute(sql, values).description]
                return [kind(**dict(zip(names, row))) for row in connection.fetchall()]

        return await run_in_threadpool(run)

    async def load_authors(ids):
        found = {row.id: row for row in await read(Author, "SELECT id, name FROM authors WHERE id IN ?", list(ids))}
        return [found.get(id) for id in ids]

    async def load_essays(ids):
        essays = defaultdict(list)
        sql = "SELECT id, author_id, title, words, published FROM essays WHERE author_id IN ? ORDER BY published DESC"
        for essay in await read(Essay, sql, list(ids)):
            essays[essay.author_id].append(essay)
        return [essays[id] for id in ids]

    async def context():
        return {"author": DataLoader(load_authors), "essays_of_author": DataLoader(load_essays)}

    @strawberry.type
    class Query:
        @strawberry.field
        async def authors(self, limit: int = 100) -> list[Author]:
            return await read(Author, "SELECT id, name FROM authors ORDER BY id LIMIT ?", limit)

        @strawberry.field
        async def essays(self, limit: int = 100) -> list[Essay]:
            sql = "SELECT id, author_id, title, words, published FROM essays ORDER BY id LIMIT ?"
            return await read(Essay, sql, limit)

        @strawberry.field
        async def get_book(self, id: int) -> str | None:
            found = await read(dict, "SELECT title FROM books WHERE id = ?", id)
            if not found:
                raise ValueError(f"No book {id}")
            return found[0]["title"]

    @strawberry.type
    class Mutation:
        @strawberry.mutation
        async def create_essays(self, input: NewEssay) -> Essay:
            sql = "INSERT INTO essays VALUES (?, ?, ?, ?, ?) RETURNING id, author_id, title, words, published"
            return (await read(Essay, sql, input.id, input.author_id, input.title, input.words, input.published))[0]

    config = StrawberryConfig(auto_camel_case=False)
    schema = strawberry.Schema(Query, Mutation, config=config)
    return GraphQLRouter(schema, path="/graphql", context_getter=context)
