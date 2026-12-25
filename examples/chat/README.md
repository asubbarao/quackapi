# Example: a team chat

Channels, private channels, messages with edit and delete, mentions, reactions, unread counts, search, who is here and
who types, and live updates in the browser. The server is one SQL file, [`app.sql`](app.sql). The pages are templates
in [`templates/`](templates), filled in by the
[`tera`](https://query.farm/products/extensions/tera/) extension, with a small script,
[`static/chat.js`](static/chat.js).

From this folder, with [DuckDB 2.0](https://duckdb.org/install):

```sql
-- once, in the DuckDB shell; tera for DuckDB 2.0 comes from its maker, Query.Farm
INSTALL quackapi FROM community;
SET allow_extension_repositories = 'allowed';
CREATE EXTENSION REPOSITORY IF NOT EXISTS query_farm
  WITH PREFIX 'https://duckdb-extensions.query.farm';
INSTALL tera FROM query_farm;
```

```sh
export CHAT_SECRET="$(openssl rand -hex 32)"    # signs the sessions; keep it, or a restart signs everybody out
duckdb chat.duckdb -f app.sql
```

Open <http://127.0.0.1:8000>, create an account and a channel. A second person needs another browser or a private window.
Press Ctrl-C to stop. Messages are kept in `chat.duckdb`.

| Variable | Default | |
|---|---|---|
| `CHAT_SECRET` | none: the chat refuses to start without it | At least 32 random characters |
| `CHAT_PORT` | `8000` | |
| `CHAT_HOST` | `127.0.0.1` | Leave it when a proxy on the same machine does HTTPS |

The session cookie is `Secure`. Most browsers accept that on `localhost` and `127.0.0.1`; anywhere else, put an
[HTTPS proxy](../../docs/guide/https.md) in front.

## The API

Everything the pages do is also a JSON API. The commands need a new, empty `chat.duckdb`, and
[`jq`](https://jqlang.org) to take the token out of an answer:

```sh
curl http://127.0.0.1:8000/signup -d name=ann -d password=correct-horse -o /dev/null -w '%{http_code}\n'
# 303

TOKEN=$(curl http://127.0.0.1:8000/api/login -H 'Content-Type: application/json' -d '{"name":"ann","password":"correct-horse"}' | jq -r .access_token)

curl http://127.0.0.1:8000/api/channels -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' -d '{"name":"general"}'
# {"id":1,"name":"general","topic":"","private":false}

curl http://127.0.0.1:8000/api/channels/1/messages -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' -d '{"text":"hello @ann"}'
# {"id":1,"author":"ann","text":"hello @ann","created_at":"…","edited":false,"deleted":false,"mentions":["ann"],"reactions":[]}

curl -X PATCH http://127.0.0.1:8000/api/channels/1/messages/1 -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' -d '{"text":"hello again"}'
# {"id":1,"author":"ann","text":"hello again","created_at":"…","edited":true,"deleted":false,"mentions":[],"reactions":[]}

curl 'http://127.0.0.1:8000/api/search?q=again' -H "Authorization: Bearer $TOKEN"
# [{"channel_id":1,"channel":"general","id":1,"author":"ann","text":"hello again","created_at":"…"}]
```

What happened in the channel, as server-sent events. Without `--max-time 1` it stays open and shows what happens next:

```sh
curl -N --max-time 1 'http://127.0.0.1:8000/api/channels/1/events?last_id=1' -H "Authorization: Bearer $TOKEN"
# event: edited
# id: 2
# data: {"id":2,"kind":"edited","message_id":1,"author":"ann","text":"hello again","created_at":"…","edited":true,"deleted":false,"mentions":[],"reactions":[]}
```

Someone else's private channel, or one that does not exist, status 404:

```sh
curl http://127.0.0.1:8000/api/channels/2/messages -H "Authorization: Bearer $TOKEN"
# {"detail":"No such channel"}
```

- The WebSocket `/api/channels/:id/ws` sends the same events as JSON. Every event has an `id`. After a disconnect, pass
  the last one as `?last_id=`, and nothing is missed or sent twice.
- It closes with 4401 when the session is signed out, and with 4404 when the person was removed from the channel.
- With an `Idempotency-Key` header, a message that is sent again after a lost connection is stored once.
- <http://127.0.0.1:8000/docs> lists the routes.

## What it shows

| In `app.sql` | Guide |
|---|---|
| Pages, forms and error pages | [HTML pages](../../docs/guide/html-pages.md) |
| Sign-in with a cookie, and sign-out that ends the session | [Your own sessions](../../docs/guide/auth.md#your-own-sessions) |
| One check for every route with a channel in its path | [Middleware](../../docs/MIDDLEWARE.md) |
| Live updates that go on where they stopped | [Event streams and WebSockets](../../docs/guide/stream.md) |
| Older messages, one page at a time | [Pagination](../../docs/guide/pagination.md) |

A page keeps three event streams open, and browsers allow six connections to a host over HTTP/1.1, so a third tab waits.
A proxy with HTTP/2 in front, as in the [HTTPS guide](../../docs/guide/https.md), takes that limit away.

[`test_example_chat.py`](../../test/python/test_example_chat.py) runs the `curl` commands on this page in CI, and checks
the rest of the chat: private channels, sign-out, cross-site requests, and many people writing at once.
