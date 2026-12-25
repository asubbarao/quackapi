"""Sends the same requests to the FastAPI app in examples/from-fastapi/original and to its quackapi port, and compares
the answers. It also runs the commands in the example's README.md.

Usage: uv run --no-project --with-requirements examples/from-fastapi/original/requirements.txt \\
           python test/python/test_example_from_fastapi.py <duckdb binary> [<quackapi extension>]
"""

import concurrent.futures
import json
import re
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

import test_examples
from test_examples import App, check_curls, use_binaries

SECRET = "only-for-this-test-" * 3
TIME = re.compile(r"\d{4}-\d\d-\d\dT\d\d:\d\d:\d\d(\.\d{6})?Z")


class Conduit(App):
    def __init__(self, folder):
        super().__init__("from-fastapi", folder, {"CONDUIT_SECRET": SECRET}, "CONDUIT_PORT")
        self.tokens = {}

    def call(self, method, path, body=None, user=None, headers=None):
        """The status, the JSON body and the headers of an answer. `body` may also be raw text."""
        headers = dict(headers or {})
        if user:
            headers["Authorization"] = f"Token {self.tokens[user]}"
        raw = None
        if isinstance(body, str):
            body, raw = None, body
            headers["Content-Type"] = "application/json"
        answer = super().call(method, path, body, headers=headers, raw=raw)
        return answer.status, parsed(answer.text), answer.headers


class Original(Conduit):
    """The FastAPI app, run by the Python that runs this test."""

    def command(self, script):
        return [sys.executable, "-m", "uvicorn", "app.main:app", "--port", str(self.port)]

    def __init__(self, folder):
        super().__init__(folder)
        self.folder /= "original"
        self.ready = "/api/tags"
        self.database = Path(folder) / "conduit.sqlite"
        self.environment["CONDUIT_DATABASE_URL"] = f"sqlite:///{self.database}"


def parsed(text):
    try:
        return json.loads(text) if text else None
    except ValueError:
        return text


def comparable(value):
    """Times and tokens can't be equal, so check their form and put a mark in their place."""
    if isinstance(value, dict):
        out = {}
        for key, item in value.items():
            if key in ("createdAt", "updatedAt"):
                assert TIME.fullmatch(item), item
                item = "<time>"
            elif key == "token" and isinstance(item, str):
                assert item.count(".") == 2, item
                item = "<token>"
            out[key] = comparable(item)
        return out
    if isinstance(value, list):
        return [comparable(item) for item in value]
    return value


def setUpModule():
    fastapi.start()
    quack.start()


def tearDownModule():
    fastapi.stop()
    quack.stop()


class Case(unittest.TestCase):
    maxDiff = None

    def same(self, status, method, path, body=None, user=None, headers=None, errors=None):
        """Both answer with this status and the same body. Returns the body from quackapi."""
        theirs = fastapi.call(method, path, body, user, headers)
        ours = quack.call(method, path, body, user, headers)
        where = f"{method} {path} {body if body is not None else ''}"
        self.assertEqual((status, comparable(theirs[1])), (theirs[0], comparable(ours[1])), where)
        self.assertEqual(status, ours[0], where)
        self.assertEqual(theirs[2]["WWW-Authenticate"], ours[2]["WWW-Authenticate"], where)
        if errors is not None:
            self.assertEqual({"errors": errors}, ours[1], where)
        return ours[1]

    def differs(self, method, path, theirs, ours, **request):
        """A difference that the README explains: both answers are exactly the ones written here."""
        self.assertEqual(theirs, fastapi.call(method, path, **request)[:2], f"FastAPI: {method} {path}")
        self.assertEqual(ours, quack.call(method, path, **request)[:2], f"quackapi: {method} {path}")

    def person(self, name):
        """Signs up on both servers."""
        new = {"username": name, "email": f"{name}@example.com", "password": f"{name}-password"}
        for server in (fastapi, quack):
            status, answer, _ = server.call("POST", "/api/users", {"user": new})
            self.assertEqual(201, status, answer)
            server.tokens[name] = answer["user"]["token"]
        return name

    def article(self, user, title, tags=(), **more):
        new = {"title": title, "description": f"About {title}", "body": f"All of {title}"} | more
        answer = self.same(201, "POST", "/api/articles", {"article": new | {"tagList": list(tags)}}, user)
        return answer["article"]


class Users(Case):
    def test_sign_up_and_in(self):
        sign_up = {"username": "ursula", "email": "ursula@example.com", "password": "earthsea!"}
        user = self.same(201, "POST", "/api/users", {"user": sign_up})["user"]
        self.assertEqual({"email", "token", "username", "bio", "image"}, set(user))
        self.assertIsNone(user["bio"])
        login = {"email": "ursula@example.com", "password": "earthsea!"}
        self.same(200, "POST", "/api/users/login", {"user": login})
        wrong = {"credentials": ["are invalid"]}
        self.same(401, "POST", "/api/users/login", {"user": login | {"password": "nope"}}, errors=wrong)
        self.same(
            401,
            "POST",
            "/api/users/login",
            {"user": login | {"email": "x@example.com"}},
            errors=wrong,
        )
        taken = ["has already been taken"]
        self.same(409, "POST", "/api/users", {"user": sign_up}, errors={"username": taken})
        self.same(
            409,
            "POST",
            "/api/users",
            {"user": sign_up | {"username": "u2"}},
            errors={"email": taken},
        )

    def test_bad_sign_ups(self):
        good = {"username": "zoe", "email": "zoe@example.com", "password": "12345678"}
        for change in (
            {"username": ""}, {"username": "x" * 65}, {"username": None}, {"username": 5}, {"username": ["a"]},
            {"email": "zoe"}, {"email": "a b@c.d"}, {"email": 1}, {"password": "1234567"},
            {"password": "é" * 7}, {"username": "", "email": "", "password": ""},
        ):  # fmt: skip
            self.same(422, "POST", "/api/users", {"user": good | change})
        self.same(422, "POST", "/api/users", {"user": {}}, errors={
            "user.username": ["Field required"], "user.email": ["Field required"],
            "user.password": ["Field required"]})  # fmt: skip
        for body in ({}, {"user": 3}, {"user": "zoe"}, {"user": [good]}, [], "[1]", "{no json"):
            self.same(422, "POST", "/api/users", body)
        self.same(422, "POST", "/api/users/login", {"user": {"email": "zoe@example.com"}})
        self.same(422, "POST", "/api/users/login", {"user": {"email": None, "password": 3}})
        # Fields that nobody asked for are ignored.
        self.same(201, "POST", "/api/users", {"user": good | {"admin": True}, "more": 1})

    def test_current_user(self):
        self.person("cato")
        self.same(200, "GET", "/api/user", user="cato")
        self.same(401, "GET", "/api/user", errors={"token": ["is missing"]})
        good = quack.tokens["cato"]
        for header in (
            "Token",
            "Token ",
            "Token x.y.z",
            f"Bearer {good}",
            good,
            f"Token {good}x",
            f"token {good}",
        ):
            self.same(
                401,
                "GET",
                "/api/user",
                headers={"Authorization": header},
                errors={"token": ["is invalid"]},
            )
        # A bad token is refused where signing in is optional too.
        self.same(401, "GET", "/api/articles", headers={"Authorization": "Token x"})

    def test_update(self):
        self.person("eve")
        self.person("frank")

        def put(status, change, **more):
            return self.same(status, "PUT", "/api/user", {"user": change}, "eve", **more)

        self.assertEqual("Hi", put(200, {"bio": "Hi", "image": "https://example.com/e.png"})["user"]["bio"])
        self.assertEqual("Hi", put(200, {})["user"]["bio"])
        self.assertIsNone(put(200, {"bio": ""})["user"]["bio"])
        self.assertIsNone(put(200, {"image": None})["user"]["image"])
        # What a web page sends: the whole user, with the token and all.
        put(
            200,
            {
                "email": "eve@example.com",
                "username": "eve",
                "token": "x",
                "bio": "Hi",
                "image": None,
            },
        )
        put(409, {"username": "frank"}, errors={"username": ["has already been taken"]})
        put(409, {"email": "frank@example.com"}, errors={"email": ["has already been taken"]})
        for bad in ({"username": None}, {"email": None}, {"password": None}, {"email": "x"}, {"username": ""},
                    {"password": "short"}, {"bio": 3}, {"image": []}, {"email": None, "bio": 1}):  # fmt: skip
            put(422, bad)
        put(200, {"password": "a new password", "email": "eve2@example.com", "username": "eve2"})
        self.same(
            401,
            "POST",
            "/api/users/login",
            {"user": {"email": "eve2@example.com", "password": "eve-password"}},
        )
        self.same(
            200,
            "POST",
            "/api/users/login",
            {"user": {"email": "eve2@example.com", "password": "a new password"}},
        )
        self.same(200, "GET", "/api/user", user="eve")  # the token holds the id, not the name


class Profiles(Case):
    def test_follow(self):
        self.person("gina")
        self.person("hugo")
        self.same(200, "GET", "/api/profiles/hugo")
        self.same(404, "GET", "/api/profiles/nobody", errors={"profile": ["not found"]})
        self.same(401, "POST", "/api/profiles/hugo/follow")
        for _ in range(2):
            answer = self.same(200, "POST", "/api/profiles/hugo/follow", user="gina")
            self.assertTrue(answer["profile"]["following"])
        self.assertTrue(self.same(200, "GET", "/api/profiles/hugo", user="gina")["profile"]["following"])
        self.assertFalse(self.same(200, "GET", "/api/profiles/hugo")["profile"]["following"])
        self.assertFalse(self.same(200, "GET", "/api/profiles/gina", user="hugo")["profile"]["following"])
        self.same(
            422,
            "POST",
            "/api/profiles/gina/follow",
            user="gina",
            errors={"profile": ["can't be your own"]},
        )
        for _ in range(2):
            self.same(200, "DELETE", "/api/profiles/hugo/follow", user="gina")
        self.same(404, "POST", "/api/profiles/nobody/follow", user="gina")
        self.same(404, "DELETE", "/api/profiles/nobody/follow", user="gina")


class Articles(Case):
    def test_write_and_read(self):
        self.person("ines")
        self.person("jon")
        first = self.article("ines", "How to train your dragon", ["reactjs", "angular", "reactjs"])
        self.assertEqual("how-to-train-your-dragon", first["slug"])
        self.assertEqual(["angular", "reactjs"], first["tagList"])
        self.assertEqual("how-to-train-your-dragon-2", self.article("jon", "How to train your dragon!")["slug"])
        self.assertEqual("how-to-train-your-dragon-3", self.article("jon", "how to TRAIN your dragon")["slug"])
        for title in (
            "Crème brûlée & Straße",
            "日本語",
            "  --  ",
            "a/b?c=d'e\"f\\g\n",
            "🦆 quack",
            "How to train",
        ):
            self.article("jon", title)
        self.same(200, "GET", f"/api/articles/{first['slug']}")
        self.same(404, "GET", "/api/articles/nope", errors={"article": ["not found"]})
        self.same(404, "GET", "/api/articles/x%27%3B--")

        path = f"/api/articles/{first['slug']}"
        self.same(
            403,
            "PUT",
            path,
            {"article": {"title": "Mine now"}},
            "jon",
            errors={"article": ["is not yours"]},
        )
        self.same(401, "PUT", path, {"article": {"title": "Mine now"}})
        self.same(404, "PUT", "/api/articles/nope", {"article": {"title": "x"}}, "jon")
        same_title = self.same(200, "PUT", path, {"article": {"title": first["title"], "body": "New"}}, "ines")
        self.assertEqual(first["slug"], same_title["article"]["slug"])
        self.same(200, "PUT", path, {"article": {}}, "ines")
        self.same(200, "PUT", path, {"article": {"tagList": ["new", "a"]}}, "ines")
        self.same(200, "PUT", path, {"article": {"tagList": []}}, "ines")
        moved = self.same(200, "PUT", path, {"article": {"title": "How to train"}}, "ines")["article"]
        self.assertEqual("how-to-train-2", moved["slug"])
        self.same(404, "GET", path)
        self.assertLess(moved["createdAt"], moved["updatedAt"])

        path = f"/api/articles/{moved['slug']}"
        self.same(403, "DELETE", path, user="jon")
        self.same(401, "DELETE", path)
        self.same(200, "POST", f"{path}/favorite", user="jon")
        self.same(201, "POST", f"{path}/comments", {"comment": {"body": "Nice"}}, "jon")
        self.assertIsNone(self.same(204, "DELETE", path, user="ines"))
        self.same(404, "DELETE", path, user="ines")

    def test_bad_articles(self):
        self.person("kim")
        good = {"title": "t", "description": "d", "body": "b", "tagList": ["x"]}
        for change in (
            {"title": ""}, {"title": None}, {"title": 1.5}, {"body": {}}, {"description": True}, {"tagList": None},
            {"tagList": "x"}, {"tagList": [""]}, {"tagList": ["a", 1]}, {"title": "", "body": ""},
        ):  # fmt: skip
            self.same(422, "POST", "/api/articles", {"article": good | change}, "kim")
        self.same(422, "POST", "/api/articles", {"article": {"tagList": ["x"]}}, "kim", errors={
            "article.title": ["Field required"], "article.description": ["Field required"],
            "article.body": ["Field required"]})  # fmt: skip
        self.same(422, "POST", "/api/articles", {"article": []}, "kim")
        self.same(422, "POST", "/api/articles", {"title": "t"}, "kim")
        slug = self.article("kim", "Kim's")["slug"]
        for change in (
            {"title": ""},
            {"title": None},
            {"tagList": None},
            {"tagList": {}},
            {"body": 3},
        ):
            self.same(422, "PUT", f"/api/articles/{slug}", {"article": change}, "kim")
        # The first good one also shows that tagList may be left out.
        del good["tagList"]
        self.same(201, "POST", "/api/articles", {"article": good}, "kim")

    def test_lists(self):
        for name in ("lena", "max", "nora"):
            self.person(name)
        for n in range(1, 6):
            self.article("lena", f"Lena {n}", ["lists", f"n{n}"])
        self.article("max", "Max 1", ["lists"])
        self.same(200, "POST", "/api/articles/lena-1/favorite", user="nora")
        self.same(200, "POST", "/api/articles/max-1/favorite", user="nora")
        again = self.same(200, "POST", "/api/articles/max-1/favorite", user="nora")["article"]
        self.assertEqual((True, 1), (again["favorited"], again["favoritesCount"]))

        def titles(query, user=None, path="/api/articles"):
            answer = self.same(200, "GET", path + query, user=user)
            self.assertNotIn("body", (answer["articles"] or [{}])[0])
            return [a["title"] for a in answer["articles"]], answer["articlesCount"]

        self.assertEqual((["Max 1", "Lena 5"], 6), titles("?tag=lists&limit=2"))
        self.assertEqual((["Lena 1"], 6), titles("?tag=lists&limit=2&offset=5"))
        self.assertEqual(([], 6), titles("?tag=lists&offset=50"))
        self.assertEqual(([], 0), titles("?tag=none"))
        self.assertEqual(([], 0), titles("?tag="))
        self.assertEqual((["Lena 2"], 1), titles("?author=lena&tag=n2"))
        self.assertEqual((["Max 1", "Lena 1"], 2), titles("?favorited=nora", "nora"))
        self.assertEqual((["Lena 1"], 1), titles("?favorited=nora&author=lena", "max"))
        self.assertEqual(([], 0), titles("?author=nobody"))
        titles("?tag=lists")
        for query in ("?limit=0", "?limit=101", "?offset=-1", "?limit=0&offset=-1"):
            self.same(422, "GET", f"/api/articles{query}")

        self.same(401, "GET", "/api/articles/feed")
        self.assertEqual(([], 0), titles("", "nora", "/api/articles/feed"))
        self.same(200, "POST", "/api/profiles/lena/follow", user="nora")
        self.assertEqual((["Lena 5"], 5), titles("?limit=1", "nora", "/api/articles/feed"))

        self.same(200, "DELETE", "/api/articles/max-1/favorite", user="nora")
        self.same(200, "DELETE", "/api/articles/max-1/favorite", user="nora")
        self.same(404, "DELETE", "/api/articles/nope/favorite", user="nora")
        self.same(401, "POST", "/api/articles/max-1/favorite")
        self.assertIn("lists", self.same(200, "GET", "/api/tags")["tags"])


class Comments(Case):
    def test_comments(self):
        self.person("otto")
        self.person("pia")
        path = f"/api/articles/{self.article('otto', 'Otto')['slug']}/comments"
        other = f"/api/articles/{self.article('otto', 'Another')['slug']}/comments"
        self.assertEqual({"comments": []}, self.same(200, "GET", path))
        first = self.same(201, "POST", path, {"comment": {"body": "One"}}, "pia")["comment"]
        self.same(201, "POST", path, {"comment": {"body": "Two\n<b>\u2603"}}, "otto")
        self.same(200, "POST", "/api/profiles/pia/follow", user="otto")
        answer = self.same(200, "GET", path, user="otto")
        self.assertEqual([True, False], [c["author"]["following"] for c in answer["comments"]])
        for bad in ({"body": ""}, {"body": None}, {"body": 1}, {}, "x"):
            self.same(422, "POST", path, {"comment": bad}, "pia")
        self.same(401, "POST", path, {"comment": {"body": "x"}})
        self.same(404, "POST", "/api/articles/nope/comments", {"comment": {"body": "x"}}, "pia")
        self.same(404, "GET", "/api/articles/nope/comments")
        self.same(
            403,
            "DELETE",
            f"{path}/{first['id']}",
            user="otto",
            errors={"comment": ["is not yours"]},
        )
        self.same(401, "DELETE", f"{path}/{first['id']}")
        self.same(404, "DELETE", f"{other}/{first['id']}", user="pia", errors={"comment": ["not found"]})
        self.same(204, "DELETE", f"{path}/{first['id']}", user="pia")
        self.same(404, "DELETE", f"{path}/{first['id']}", user="pia")
        self.assertEqual(1, len(self.same(200, "GET", path)["comments"]))


class Framework(Case):
    def test_unknown_addresses(self):
        self.same(404, "GET", "/api/nope", errors={"detail": ["Not Found"]})
        self.same(405, "PATCH", "/api/tags", errors={"detail": ["Method Not Allowed"]})
        for server in (fastapi, quack):
            status, _, headers = server.call("GET", "/api/tags/")
            self.assertEqual((307, "/api/tags"), (status, headers["Location"].split(str(server.port))[-1]))

    def test_cors(self):
        origin = {"Origin": "https://app.example"}
        ask = origin | {
            "Access-Control-Request-Method": "PUT",
            "Access-Control-Request-Headers": "authorization",
        }
        for server in (fastapi, quack):
            self.assertEqual(
                "*",
                server.call("GET", "/api/tags", headers=origin)[2]["Access-Control-Allow-Origin"],
            )
            _, _, headers = server.call("OPTIONS", "/api/user", headers=ask)
            self.assertIn("PUT", headers["Access-Control-Allow-Methods"])

    def test_openapi_has_the_same_routes(self):
        def routes(server):
            paths = server.call("GET", "/openapi.json")[1]["paths"]
            return {(method, path) for path, item in paths.items() for method in item if path.startswith("/api")}

        self.assertEqual(routes(fastapi), routes(quack))
        self.assertEqual(19, len(routes(quack)))


class Explained(Case):
    """The differences that are left. The README gives the reason for each, by the same number."""

    @staticmethod
    def error(status, field, message):
        return status, {"errors": {field: [message]}}

    def setUp(self):
        self.user = self.person(f"sam{time.time_ns()}")

    def test_1_other_checks_come_before_the_token(self):
        missing = self.error(401, "token", "is missing")
        self.differs("GET", "/api/articles/feed?limit=0", missing,
                     self.error(422, "limit", "Input should be greater than or equal to 1"))  # fmt: skip
        self.differs("POST", "/api/articles", missing, self.error(422, "article", "Field required"), body={})
        # What the macros check comes after the token on both sides.
        self.same(401, "POST", "/api/articles", {"article": {}})

    def test_2_words_of_two_messages(self):
        words = "Input should be a valid integer"
        comment = f"/api/articles/{self.article(self.user, 'Words')['slug']}/comments/x"
        for method, path, field in (
            ("GET", "/api/articles?limit=x", "limit"),
            ("DELETE", comment, "comment_id"),
        ):
            self.differs(method, path, self.error(422, field, f"{words}, unable to parse string as an integer"),
                         self.error(422, field, words), user=self.user)  # fmt: skip
        for server in (fastapi, quack):
            status, answer, _ = server.call("PUT", "/api/user", {"user": None}, self.user)
            self.assertEqual((422, ["user"]), (status, list(answer["errors"])))

    def test_3_whole_numbers_are_strict(self):
        for number in ("1.0", "%201", "1_0"):
            path = f"/api/articles?author=nobody&limit={number}"
            self.differs("GET", path, (200, {"articles": [], "articlesCount": 0}),
                         self.error(422, "limit", "Input should be a valid integer"))  # fmt: skip

    def test_4_numbers_beyond_64_bits(self):
        path = "/api/articles?offset=99999999999999999999"
        self.differs("GET", path, (500, "Internal Server Error"),
                     self.error(422, "offset", "Input should be a valid BIGINT"))  # fmt: skip

    def test_5_head_works(self):
        self.differs("HEAD", "/api/tags", (405, None), (200, None))

    def test_6_double_slashes(self):
        self.assertEqual(404, fastapi.call("GET", "/api//tags")[0])
        self.assertEqual(200, quack.call("GET", "/api//tags")[0])

    def test_7_slugs_of_rare_letters(self):
        new = {"article": {"title": "\ufb01ne \u00bd", "description": "d", "body": "b"}}
        slugs = [server.call("POST", "/api/articles", new, self.user)[1]["article"]["slug"]
                 for server in (fastapi, quack)]  # fmt: skip
        self.assertEqual(["fine-12", "ne"], slugs)

    def test_8_white_space_in_patterns(self):
        new = {"user": {"email": "a\u00a0b@example.com"}}
        self.assertEqual(422, fastapi.call("PUT", "/api/user", new, self.user)[0])
        self.assertEqual(200, quack.call("PUT", "/api/user", new, self.user)[0])


class OnlyThePort(Case):
    @staticmethod
    def until_done(*request):
        """After a 409 that is about the moment, not about the request, sends it again, as the README says."""
        for _ in range(50):
            answer = quack.call(*request)
            if answer[0] != 409 or "detail" not in answer[1]["errors"]:
                break
            time.sleep(0.05)
        return answer

    def test_concurrent_writes(self):
        people = [self.person(f"r{n}") for n in range(8)]
        slug = self.article("r0", "Popular")["slug"]
        with concurrent.futures.ThreadPoolExecutor(8) as pool:
            call = lambda *request: pool.submit(self.until_done, *request)
            # Everyone likes it twice at the same moment.
            likes = [call("POST", f"/api/articles/{slug}/favorite", None, p) for p in people for _ in range(2)]
            self.assertEqual({200}, {like.result()[0] for like in likes})
            self.assertEqual(8, quack.call("GET", f"/api/articles/{slug}")[1]["article"]["favoritesCount"])

            new = {"title": "Same", "description": "d", "body": "b"}
            made = [call("POST", "/api/articles", {"article": new}, p).result for p in people]
            made = [result() for result in made]
            self.assertEqual({201}, {status for status, _, _ in made}, made)
            self.assertEqual(8, len({answer["article"]["slug"] for _, answer, _ in made}))

            user = {"username": "racer", "email": "racer@example.com", "password": "12345678"}
            answers = [call("POST", "/api/users", {"user": user}).result for _ in range(4)]
            answers = [result() for result in answers]
            self.assertEqual([201, 409, 409, 409], sorted(status for status, _, _ in answers), answers)

    def test_restart(self):
        self.person("rita")
        slug = self.article("rita", "Still here")["slug"]
        quack.stop()
        quack.start()
        self.same(200, "GET", f"/api/articles/{slug}", user="rita")
        self.article("rita", "And on")

    def test_moving_the_data(self):
        install = [*test_examples.SHELL, "-c", "INSTALL sqlite"]
        installed = subprocess.run(install, capture_output=True, text=True, timeout=120)
        if installed.returncode:
            self.skipTest(f"DuckDB's extension sqlite can't be installed: {installed.stderr}")
        self.person("mia")
        self.article("mia", "Moving", ["b", "a"])
        self.same(201, "POST", "/api/articles/moving/comments", {"comment": {"body": "Bye"}}, "mia")
        moved = Conduit(folder / "moved")
        done = moved.run("migrate.sql", CONDUIT_SQLITE=str(fastapi.database))
        self.assertEqual(0, done.returncode, done.stderr)
        moved.start()
        try:
            header = {"Authorization": f"Token {fastapi.tokens['mia']}"}
            for path in ("/api/articles?limit=100", "/api/articles/moving", "/api/articles/moving/comments",
                         "/api/tags", "/api/profiles/mia"):  # fmt: skip
                self.assertEqual(
                    fastapi.call("GET", path, headers=header)[:2],
                    moved.call("GET", path, headers=header)[:2],
                )
            login = {"user": {"email": "mia@example.com", "password": "mia-password"}}
            status, answer, _ = moved.call("POST", "/api/users/login", login)
            self.assertEqual(200, status)
            moved.tokens["mia"] = answer["user"]["token"]
            header = {"Authorization": f"Token {moved.tokens['mia']}"}
            self.assertEqual("mia", fastapi.call("GET", "/api/user", headers=header)[1]["user"]["username"])
            new = {"article": {"title": "Moving", "description": "d", "body": "b"}}
            self.assertEqual("moving-2", moved.call("POST", "/api/articles", new, "mia")[1]["article"]["slug"])
        finally:
            moved.stop()


class Page(Case):
    def test_commands(self):
        app = Conduit(folder / "readme").start()
        try:
            print(f"{check_curls((app.folder / 'README.md').read_text(), app.base)} commands answer as shown")
        finally:
            app.stop()

    def test_refuses_to_start_without_a_secret(self):
        app = Conduit(folder / "refuse")
        for secret in ("", "too short"):
            ran = app.run("app.sql", CONDUIT_SECRET=secret)
            self.assertNotEqual(0, ran.returncode)
            self.assertIn("CONDUIT_SECRET", ran.stderr)


if __name__ == "__main__":
    use_binaries(sys.argv)
    with tempfile.TemporaryDirectory() as name:
        folder = Path(name)
        fastapi, quack = Original(folder / "fastapi"), Conduit(folder / "quackapi")
        unittest.main(argv=sys.argv[:1], verbosity=2)
