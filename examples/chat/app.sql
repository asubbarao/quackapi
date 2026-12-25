-- Team chat: channels, private channels, messages, mentions, reactions, unread counts, search and live updates.
--
--   cd examples/chat
--   CHAT_SECRET="$(openssl rand -hex 32)" duckdb chat.duckdb -f app.sql
--
-- Run it from this folder: templates/ and static/ are found relative to it. See README.md.
--
-- Contents:  1 tables   2 helpers   3 sign-in   4 middleware, error pages, static files
--            5 pages and forms   6 JSON API   7 live updates   8 serve

LOAD quackapi;
LOAD tera FROM query_farm;       -- fills in the HTML templates; README.md says how to install it, once

-- Don't print a result for every statement below, and stop at the first error.
.mode trash
.bail on

------------------------------------------------------------------------------------------------------------------------
-- 1  Tables
------------------------------------------------------------------------------------------------------------------------

CREATE SEQUENCE IF NOT EXISTS user_ids;
CREATE SEQUENCE IF NOT EXISTS channel_ids;

CREATE TABLE IF NOT EXISTS users (
  id         INTEGER PRIMARY KEY DEFAULT nextval('user_ids'),
  name       VARCHAR NOT NULL UNIQUE,
  password   VARCHAR NOT NULL,
  created_at TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- A session token is valid only while its row is here, so signing out really ends the session.
CREATE TABLE IF NOT EXISTS sessions (
  id         VARCHAR PRIMARY KEY,
  user_id    INTEGER NOT NULL,
  expires_at TIMESTAMPTZ NOT NULL
);

CREATE TABLE IF NOT EXISTS channels (
  id         INTEGER PRIMARY KEY DEFAULT nextval('channel_ids'),
  name       VARCHAR NOT NULL UNIQUE,
  topic      VARCHAR NOT NULL DEFAULT '',
  private    BOOLEAN NOT NULL DEFAULT false,
  created_by INTEGER NOT NULL,
  created_at TIMESTAMPTZ NOT NULL DEFAULT now()
);

-- One counter per channel numbers its messages and events. Two writers in one channel collide on this row, and
-- quackapi runs the later one again, so numbers become visible in order. A sequence would not promise that, and a
-- reader that has seen event 8 would then miss an event 7 that commits later.
CREATE TABLE IF NOT EXISTS channel_seq (channel_id INTEGER PRIMARY KEY, last_seq BIGINT NOT NULL);

CREATE TABLE IF NOT EXISTS members (
  channel_id INTEGER NOT NULL,
  user_id    INTEGER NOT NULL,
  last_read  BIGINT  NOT NULL DEFAULT 0,
  PRIMARY KEY (channel_id, user_id)
);

CREATE TABLE IF NOT EXISTS messages (
  channel_id INTEGER NOT NULL,
  id         BIGINT  NOT NULL,          -- numbered per channel
  user_id    INTEGER NOT NULL,
  body       VARCHAR NOT NULL,
  created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
  edited_at  TIMESTAMPTZ,
  deleted_at TIMESTAMPTZ,
  PRIMARY KEY (channel_id, id)
);

CREATE TABLE IF NOT EXISTS mentions (channel_id INTEGER, message_id BIGINT, user_id INTEGER,
  PRIMARY KEY (channel_id, message_id, user_id));

CREATE TABLE IF NOT EXISTS reactions (channel_id INTEGER, message_id BIGINT, user_id INTEGER, emoji VARCHAR,
  PRIMARY KEY (channel_id, message_id, user_id, emoji));

-- What happened, in order. The live updates read it, and a client that was away catches up from it.
CREATE TABLE IF NOT EXISTS events (
  channel_id INTEGER NOT NULL,
  seq        BIGINT  NOT NULL,
  kind       VARCHAR NOT NULL CHECK (kind IN ('created', 'edited', 'deleted', 'reaction')),
  message_id BIGINT  NOT NULL,
  PRIMARY KEY (channel_id, seq)
);

CREATE TABLE IF NOT EXISTS presence (
  channel_id INTEGER, user_id INTEGER,
  seen_at    TIMESTAMPTZ NOT NULL,
  typing_at  TIMESTAMPTZ,
  PRIMARY KEY (channel_id, user_id)
);

------------------------------------------------------------------------------------------------------------------------
-- 2  Helpers
------------------------------------------------------------------------------------------------------------------------

-- May this person read the channel? Public ones: everybody who is signed in. Private ones: members.
CREATE OR REPLACE MACRO can_read(ch, uid) AS EXISTS (
  FROM channels c WHERE c.id = ch
  AND (NOT c.private OR EXISTS (FROM members m WHERE m.channel_id = c.id AND m.user_id = uid)));

CREATE OR REPLACE MACRO is_member(ch, uid) AS EXISTS (FROM members m WHERE m.channel_id = ch AND m.user_id = uid);

CREATE OR REPLACE MACRO message_there(ch, mid) AS EXISTS (
  FROM messages m WHERE m.channel_id = ch AND m.id = mid AND m.deleted_at IS NULL);

CREATE OR REPLACE MACRO session_open(sid) AS EXISTS (FROM sessions WHERE id = sid AND expires_at > now());

-- The names after an @ in a text.
CREATE OR REPLACE MACRO mentioned(txt) AS regexp_extract_all(txt, '@([a-z0-9_]{2,32})', 1);

-- The channels a person can see, with their unread messages and mentions.
CREATE OR REPLACE MACRO my_channels(uid) AS TABLE
  SELECT c.id, c.name, c.topic, c.private, mb.user_id IS NOT NULL AS joined,
    CASE WHEN mb.user_id IS NULL THEN 0 ELSE (SELECT count(*) FROM messages m WHERE m.channel_id = c.id
      AND m.id > mb.last_read AND m.user_id <> uid AND m.deleted_at IS NULL) END AS unread,
    CASE WHEN mb.user_id IS NULL THEN 0 ELSE (SELECT count(*) FROM mentions t JOIN messages m
        ON m.channel_id = t.channel_id AND m.id = t.message_id
      WHERE t.channel_id = c.id AND t.user_id = uid AND m.id > mb.last_read AND m.deleted_at IS NULL) END AS mentions
  FROM channels c LEFT JOIN members mb ON mb.channel_id = c.id AND mb.user_id = uid
  WHERE NOT c.private OR mb.user_id IS NOT NULL;

-- Messages as the API, the pages and the live updates show them. A deleted one keeps its place, not its text.
CREATE OR REPLACE VIEW message_list AS
  SELECT m.channel_id, m.id, m.user_id, u.name AS author,
    CASE WHEN m.deleted_at IS NULL THEN m.body ELSE '' END AS text,
    m.created_at, m.edited_at IS NOT NULL AS edited, m.deleted_at IS NOT NULL AS deleted,
    coalesce((SELECT list(t.name ORDER BY t.name) FROM mentions x JOIN users t ON t.id = x.user_id
      WHERE x.channel_id = m.channel_id AND x.message_id = m.id AND m.deleted_at IS NULL), []) AS mentions,
    coalesce((SELECT list({'emoji': emoji, 'count': n, 'names': names} ORDER BY emoji) FROM (
      SELECT r.emoji, count(*) AS n, list(ru.name ORDER BY ru.name) AS names
      FROM reactions r JOIN users ru ON ru.id = r.user_id
      WHERE r.channel_id = m.channel_id AND r.message_id = m.id AND m.deleted_at IS NULL GROUP BY r.emoji)), [])
      AS reactions
  FROM messages m JOIN users u ON u.id = m.user_id;

-- Text to HTML: tera escapes it first, then the @names in the escaped text are marked.
CREATE OR REPLACE MACRO text_html(txt) AS
  regexp_replace(tera_render('{{ b }}', json_object('b', txt)), '@([a-z0-9_]{2,32})', '<span class="mention">@\1</span>', 'g');

CREATE OR REPLACE MACRO page(name, ctx) AS tera_render(name, ctx, template_path := 'templates/*.html');

------------------------------------------------------------------------------------------------------------------------
-- 3  Sign-in
------------------------------------------------------------------------------------------------------------------------

-- The secret signs the session tokens, so whoever knows it can be anyone. There is no default: without it the chat
-- doesn't start.
SELECT error('Set CHAT_SECRET to at least 32 random characters, as from: openssl rand -hex 32')
WHERE length(coalesce(getenv('CHAT_SECRET'), '')) < 32;

-- With COOKIE, quackapi refuses writes and WebSockets whose Origin is another site (403). That is the CSRF protection.
CREATE AUTH session AS JWT (SECRET getenv('CHAT_SECRET'), COOKIE '__Host-chat');

-- A session lasts 12 hours: its row, its token and its cookie.
CREATE OR REPLACE MACRO session_token(sid, uid, name) AS
  quackapi_sign_token('session', json_object('sid', sid, 'sub', uid::VARCHAR, 'name', name), 43200);

CREATE OR REPLACE MACRO session_cookie(token) AS
  '__Host-chat=' || token || '; Path=/; Max-Age=43200; Secure; HttpOnly; SameSite=Lax';

-- Expired sessions go when the server starts.
CREATE HOOK old_sessions ON START AS DELETE FROM sessions WHERE expires_at < now();

------------------------------------------------------------------------------------------------------------------------
-- 4  Middleware, error pages, static files
------------------------------------------------------------------------------------------------------------------------

-- Both checks run before every route and before every stream opens, so that no route can forget them.

-- A token whose session was signed out is refused. Routes without a sign-in have no $claims_sid and pass.
CREATE MIDDLEWARE session_alive BEFORE AS
  SELECT quackapi_error(401, 'Signed out')::BOOLEAN AS allow
  WHERE $claims_sid IS NOT NULL AND NOT session_open($claims_sid);

-- In every path, :id is a channel. A private one looks like one that does not exist.
CREATE MIDDLEWARE channel_access BEFORE AS
  SELECT quackapi_error(404, 'No such channel')::BOOLEAN AS allow
  WHERE ($path_json ->> 'id') IS NOT NULL
    AND NOT can_read(TRY_CAST($path_json ->> 'id' AS INTEGER), $claims_sub::INTEGER);

CREATE MIDDLEWARE content_security AFTER AS
  SELECT true AS allow, NULL::INTEGER AS status, NULL::VARCHAR AS body, 'Content-Security-Policy' AS header_name,
    'default-src ''self''; frame-ancestors ''none''; form-action ''self''; base-uri ''none''' AS header_value;

-- Browsers get a page; everyone else keeps the JSON.
CREATE ERROR HANDLER FOR ANY AS
  SELECT page('error.html', json_object('status', $status, 'detail', $detail, 'request_id', $request_id,
      'problems', CASE WHEN $status = 422 AND json_valid($detail) AND json_type($detail) = 'ARRAY'
        THEN list_transform($detail::JSON[], lambda d: concat(d ->> '$.loc[1]', ': ', d ->> 'msg')) END)) AS html
  WHERE $accept LIKE '%text/html%';

-- A browser that is not signed in goes to the sign-in page.
CREATE ERROR HANDLER FOR 401 AS
  SELECT '' AS html, 303 AS response_status, {'Location': '/login'} AS response_headers
  WHERE $accept LIKE '%text/html%';

CREATE STATIC assets '/static' FROM './static' WITH (max_age = '1h');

------------------------------------------------------------------------------------------------------------------------
-- 5  Pages and forms. A form answers 303, so that reloading the next page does not send it again.
------------------------------------------------------------------------------------------------------------------------

CREATE ROUTE login_page GET '/login' HIDDEN AS SELECT page('login.html', '{}') AS html;
CREATE ROUTE signup_page GET '/signup' HIDDEN AS SELECT page('signup.html', '{}') AS html;

-- The form is public, so quackapi does not check its Origin. Sec-Fetch-Site keeps other sites from signing people in.
CREATE ROUTE login_form POST '/login' HIDDEN RATE LIMIT 20 PER 60
  PARAM name VARCHAR
  PARAM password VARCHAR
  PARAM site VARCHAR HEADER 'Sec-Fetch-Site' DEFAULT 'none'
AS $$
  SELECT quackapi_error(403, 'Sign in on our own page') WHERE $site NOT IN ('none', 'same-origin');
  -- An unknown name has no hash to look up, and is refused after as long as a wrong password takes.
  LET password AS SELECT quackapi_verify_password($password, (SELECT password FROM users WHERE name = $name)) AS good;
  LET s AS INSERT INTO sessions SELECT uuid()::VARCHAR, id, now() + INTERVAL 12 HOUR FROM users, password WHERE good AND name = $name
    RETURNING id, user_id;
  SELECT 303 AS response_status, '/' AS location, session_cookie(session_token(id, user_id, $name)) AS set_cookie, '' AS html FROM s
  UNION ALL
  SELECT 401, NULL, NULL, page('login.html', json_object('error', 'Wrong name or password', 'name', $name))
  FROM password WHERE NOT good;
$$;

CREATE ROUTE signup_form POST '/signup' HIDDEN STATUS 303 RATE LIMIT 20 PER 60
  PARAM name VARCHAR PATTERN '^[a-z0-9_]{2,32}$'
  PARAM password VARCHAR MIN_LENGTH 8 MAX_LENGTH 200
  PARAM site VARCHAR HEADER 'Sec-Fetch-Site' DEFAULT 'none'
AS $$
  SELECT quackapi_error(403, 'Sign up on our own page') WHERE $site NOT IN ('none', 'same-origin');
  SELECT quackapi_error(409, 'That name is taken') FROM users WHERE name = $name;
  LET u AS INSERT INTO users (name, password) VALUES ($name, quackapi_hash_password($password)) RETURNING id;
  LET s AS INSERT INTO sessions SELECT uuid()::VARCHAR, id, now() + INTERVAL 12 HOUR FROM u RETURNING id, user_id;
  SELECT '/' AS location, session_cookie(session_token(id, user_id, $name)) AS set_cookie FROM s;
$$;

CREATE ROUTE logout_form POST '/logout' STATUS 303 REQUIRE session HIDDEN AS
  DELETE FROM sessions WHERE id = $claims_sid
  RETURNING '/login' AS location, '__Host-chat=; Path=/; Max-Age=0; Secure; HttpOnly; SameSite=Lax' AS set_cookie;

CREATE ROUTE home GET '/' STATUS 303 REQUIRE session HIDDEN AS
  SELECT coalesce('/c/' || (SELECT id FROM my_channels($claims_sub::INTEGER) ORDER BY joined DESC, name LIMIT 1),
                  '/channels') AS location;

CREATE ROUTE channels_page GET '/channels' REQUIRE session HIDDEN AS
  SELECT page('channels.html', json_object('me', $claims_name,
    'channels', (SELECT coalesce(list(c ORDER BY name), []) FROM my_channels($claims_sub::INTEGER) c))) AS html;

CREATE ROUTE channel_page GET '/c/:id' REQUIRE session HIDDEN AS
  SELECT page('channel.html', json_object(
    'me', $claims_name,
    'channel', c,
    'channels', (SELECT list(x ORDER BY name) FROM my_channels($claims_sub::INTEGER) x),
    'last_seq', (SELECT last_seq FROM channel_seq WHERE channel_id = c.id),
    'messages', (SELECT coalesce(list({'m': m, 'html': text_html(m.text),
          'at': strftime(m.created_at AT TIME ZONE 'UTC', '%H:%M')} ORDER BY m.id), [])
        FROM (FROM message_list WHERE channel_id = c.id ORDER BY id DESC LIMIT 100) m),
    'members', (SELECT coalesce(list(u.name ORDER BY u.name), []) FROM members mb JOIN users u ON u.id = mb.user_id
        WHERE mb.channel_id = c.id))) AS html
  FROM my_channels($claims_sub::INTEGER) c WHERE c.id = $id::INTEGER;

CREATE ROUTE search_page GET '/search' REQUIRE session HIDDEN
  PARAM q VARCHAR DEFAULT '' MAX_LENGTH 200
AS
  SELECT page('search.html', json_object('me', $claims_name, 'q', $q, 'hits', (
    SELECT coalesce(list({'channel_id': c.id, 'channel': c.name, 'author': m.author, 'html': text_html(m.text)}
      ORDER BY m.created_at DESC), [])
    FROM message_list m JOIN my_channels($claims_sub::INTEGER) c ON c.id = m.channel_id
    WHERE $q <> '' AND NOT m.deleted AND contains(lower(m.text), lower($q))))) AS html;

CREATE ROUTE create_channel_form POST '/channels' STATUS 303 REQUIRE session HIDDEN
  PARAM name VARCHAR PATTERN '^[a-z0-9-]{2,40}$'
  PARAM topic VARCHAR DEFAULT '' MAX_LENGTH 200
  PARAM private BOOLEAN DEFAULT false
AS $$
  LET c AS INSERT INTO channels (name, topic, private, created_by)
    VALUES ($name, $topic, $private, $claims_sub::INTEGER) RETURNING id;
  INSERT INTO channel_seq SELECT id, 0 FROM c;
  INSERT INTO members (channel_id, user_id) SELECT id, $claims_sub::INTEGER FROM c;
  SELECT '/c/' || id AS location FROM c;
$$;

CREATE ROUTE join_form POST '/c/:id/join' STATUS 303 REQUIRE session HIDDEN AS $$
  INSERT INTO members (channel_id, user_id, last_read)
    SELECT channel_id, $claims_sub::INTEGER, last_seq FROM channel_seq WHERE channel_id = $id::INTEGER
    ON CONFLICT DO NOTHING;
  SELECT '/c/' || $id::INTEGER AS location;
$$;

-- Sending without JavaScript. With JavaScript the page uses POST /api/channels/:id/messages.
CREATE ROUTE send_form POST '/c/:id/messages' STATUS 303 REQUIRE session HIDDEN RATE LIMIT 20 PER 10 BY token
  PARAM text VARCHAR MIN_LENGTH 1 MAX_LENGTH 4000
AS $$
  SELECT quackapi_error(403, 'Join the channel first') WHERE NOT is_member($id::INTEGER, $claims_sub::INTEGER);
  LET named AS SELECT id, name FROM users WHERE list_contains(mentioned($text), name);
  LET s AS UPDATE channel_seq SET last_seq = last_seq + 1 WHERE channel_id = $id::INTEGER
    RETURNING channel_id, last_seq;
  LET msg AS INSERT INTO messages (channel_id, id, user_id, body) SELECT channel_id, last_seq, $claims_sub::INTEGER, $text FROM s
    RETURNING channel_id, id;
  INSERT INTO mentions SELECT channel_id, msg.id, named.id FROM msg, named;
  INSERT INTO events SELECT channel_id, id, 'created', id FROM msg;
  UPDATE members SET last_read = msg.id FROM msg WHERE members.channel_id = msg.channel_id AND members.user_id = $claims_sub::INTEGER;
  SELECT '/c/' || $id::INTEGER || '#m' || id AS location FROM msg;
$$;

------------------------------------------------------------------------------------------------------------------------
-- 6  JSON API. Clients send the token as `Authorization: Bearer`, or the browser's cookie with an Origin header.
------------------------------------------------------------------------------------------------------------------------

CREATE GROUP api WITH (prefix = '/api', auth = session, tags = 'chat');

CREATE ROUTE api_login POST '/api/login' ENVELOPE object RATE LIMIT 20 PER 60 TAGS ('chat')
  PARAM name VARCHAR
  PARAM password VARCHAR
AS $$
  LET password AS SELECT quackapi_verify_password($password, (SELECT password FROM users WHERE name = $name)) AS good;
  SELECT quackapi_error(401, 'Wrong name or password') FROM password WHERE NOT good;
  LET s AS INSERT INTO sessions SELECT uuid()::VARCHAR, id, now() + INTERVAL 12 HOUR FROM users WHERE name = $name
    RETURNING id, user_id;
  SELECT session_token(id, user_id, $name) AS access_token, 'bearer' AS token_type FROM s;
$$;

CREATE ROUTE api_logout POST '/logout' GROUP api STATUS 204 AS DELETE FROM sessions WHERE id = $claims_sid;

CREATE ROUTE me GET '/me' GROUP api ENVELOPE object AS SELECT $claims_sub::INTEGER AS id, $claims_name AS name;

CREATE ROUTE list_channels GET '/channels' GROUP api AS FROM my_channels($claims_sub::INTEGER) ORDER BY name;

CREATE ROUTE create_channel POST '/channels' GROUP api STATUS 201 ENVELOPE object
  PARAM name VARCHAR PATTERN '^[a-z0-9-]{2,40}$'
  PARAM topic VARCHAR DEFAULT '' MAX_LENGTH 200
  PARAM private BOOLEAN DEFAULT false
AS $$
  LET c AS INSERT INTO channels (name, topic, private, created_by)
    VALUES ($name, $topic, $private, $claims_sub::INTEGER) RETURNING id, name, topic, private;
  INSERT INTO channel_seq SELECT id, 0 FROM c;
  INSERT INTO members (channel_id, user_id) SELECT id, $claims_sub::INTEGER FROM c;
  SELECT c.*, {'Location': '/api/channels/' || id} AS response_headers FROM c;
$$;

CREATE ROUTE get_channel GET '/channels/:id' GROUP api ENVELOPE object AS
  FROM my_channels($claims_sub::INTEGER) WHERE id = $id::INTEGER;

CREATE ROUTE join_channel POST '/channels/:id/join' GROUP api STATUS 204 AS $$
  INSERT INTO members (channel_id, user_id, last_read)
    SELECT channel_id, $claims_sub::INTEGER, last_seq FROM channel_seq WHERE channel_id = $id::INTEGER
    ON CONFLICT DO NOTHING;
$$;

CREATE ROUTE list_members GET '/channels/:id/members' GROUP api AS
  SELECT u.id, u.name FROM members m JOIN users u ON u.id = m.user_id WHERE m.channel_id = $id::INTEGER ORDER BY u.name;

-- Any member may add people. New members start with nothing unread.
CREATE ROUTE add_member PUT '/channels/:id/members/:name' GROUP api STATUS 204 AS $$
  SELECT quackapi_error(403, 'Join the channel first') WHERE NOT is_member($id::INTEGER, $claims_sub::INTEGER);
  SELECT quackapi_error(404, 'No such person') WHERE NOT EXISTS (FROM users WHERE name = $name);
  INSERT INTO members (channel_id, user_id, last_read)
    SELECT channel_id, users.id, last_seq FROM users, channel_seq WHERE name = $name AND channel_id = $id::INTEGER
    ON CONFLICT DO NOTHING;
$$;

-- People can leave; only the channel's creator can remove others.
CREATE ROUTE remove_member DELETE '/channels/:id/members/:name' GROUP api STATUS 204 AS $$
  SELECT quackapi_error(403, 'Join the channel first') WHERE NOT is_member($id::INTEGER, $claims_sub::INTEGER);
  SELECT quackapi_error(403, 'Only the creator of the channel can remove others') FROM channels
  WHERE id = $id::INTEGER AND $name <> $claims_name AND created_by <> $claims_sub::INTEGER;
  LET gone AS DELETE FROM members WHERE channel_id = $id::INTEGER AND user_id = (SELECT id FROM users WHERE name = $name)
    RETURNING user_id;
  SELECT quackapi_error(404, 'Not a member') WHERE NOT EXISTS (FROM gone);
$$;

-- Newest first; the Link header leads to older ones.
CREATE ROUTE list_messages GET '/channels/:id/messages' GROUP api PAGINATE BY id DESC LIMIT 50 MAX 200 AS
  SELECT id, author, text, created_at, edited, deleted, mentions, reactions
  FROM message_list WHERE channel_id = $id::INTEGER;

CREATE ROUTE send_message POST '/channels/:id/messages' GROUP api STATUS 201 ENVELOPE object IDEMPOTENT
  RATE LIMIT 20 PER 10 BY token
  PARAM text VARCHAR MIN_LENGTH 1 MAX_LENGTH 4000
AS $$
  SELECT quackapi_error(403, 'Join the channel first') WHERE NOT is_member($id::INTEGER, $claims_sub::INTEGER);
  LET named AS SELECT id, name FROM users WHERE list_contains(mentioned($text), name);
  LET s AS UPDATE channel_seq SET last_seq = last_seq + 1 WHERE channel_id = $id::INTEGER
    RETURNING channel_id, last_seq;
  LET msg AS INSERT INTO messages (channel_id, id, user_id, body) SELECT channel_id, last_seq, $claims_sub::INTEGER, $text FROM s
    RETURNING channel_id, id, created_at;
  INSERT INTO mentions SELECT channel_id, msg.id, named.id FROM msg, named;
  INSERT INTO events SELECT channel_id, id, 'created', id FROM msg;
  UPDATE members SET last_read = msg.id FROM msg WHERE members.channel_id = msg.channel_id AND members.user_id = $claims_sub::INTEGER;
  SELECT id, $claims_name AS author, $text AS text, created_at, false AS edited, false AS deleted,
    coalesce((SELECT list(name ORDER BY name) FROM named), []) AS mentions, []::VARCHAR[] AS reactions FROM msg;
$$;

CREATE ROUTE edit_message PATCH '/channels/:id/messages/:mid' GROUP api ENVELOPE object
  PARAM text VARCHAR MIN_LENGTH 1 MAX_LENGTH 4000
AS $$
  SELECT quackapi_error(403, 'Join the channel first') WHERE NOT is_member($id::INTEGER, $claims_sub::INTEGER);
  SELECT quackapi_error(404, 'No such message') WHERE NOT message_there($id::INTEGER, $mid::BIGINT);
  SELECT quackapi_error(403, 'Only the author can change a message') FROM messages
  WHERE channel_id = $id::INTEGER AND id = $mid::BIGINT AND user_id <> $claims_sub::INTEGER;
  LET s AS UPDATE channel_seq SET last_seq = last_seq + 1 WHERE channel_id = $id::INTEGER
    RETURNING channel_id, last_seq;
  UPDATE messages SET body = $text, edited_at = now() WHERE channel_id = $id::INTEGER AND id = $mid::BIGINT;
  DELETE FROM mentions WHERE channel_id = $id::INTEGER AND message_id = $mid::BIGINT;
  INSERT INTO mentions SELECT $id::INTEGER, $mid::BIGINT, u.id FROM users u
    WHERE list_contains(mentioned($text), u.name);
  INSERT INTO events SELECT channel_id, last_seq, 'edited', $mid::BIGINT FROM s;
  SELECT id, author, text, created_at, edited, deleted, mentions, reactions
  FROM message_list WHERE channel_id = $id::INTEGER AND id = $mid::BIGINT;
$$;

-- The text is erased, not only hidden.
CREATE ROUTE delete_message DELETE '/channels/:id/messages/:mid' GROUP api STATUS 204 AS $$
  SELECT quackapi_error(403, 'Join the channel first') WHERE NOT is_member($id::INTEGER, $claims_sub::INTEGER);
  SELECT quackapi_error(404, 'No such message') WHERE NOT message_there($id::INTEGER, $mid::BIGINT);
  SELECT quackapi_error(403, 'Only the author can change a message') FROM messages
  WHERE channel_id = $id::INTEGER AND id = $mid::BIGINT AND user_id <> $claims_sub::INTEGER;
  LET s AS UPDATE channel_seq SET last_seq = last_seq + 1 WHERE channel_id = $id::INTEGER
    RETURNING channel_id, last_seq;
  UPDATE messages SET body = '', deleted_at = now() WHERE channel_id = $id::INTEGER AND id = $mid::BIGINT;
  INSERT INTO events SELECT channel_id, last_seq, 'deleted', $mid::BIGINT FROM s;
$$;

-- Reacting twice is the same as once, and makes no second event.
CREATE ROUTE add_reaction PUT '/channels/:id/messages/:mid/reactions/:emoji' GROUP api STATUS 204
  PARAM emoji VARCHAR MIN_LENGTH 1 MAX_LENGTH 8
AS $$
  SELECT quackapi_error(403, 'Join the channel first') WHERE NOT is_member($id::INTEGER, $claims_sub::INTEGER);
  SELECT quackapi_error(404, 'No such message') WHERE NOT message_there($id::INTEGER, $mid::BIGINT);
  LET added AS INSERT INTO reactions VALUES ($id::INTEGER, $mid::BIGINT, $claims_sub::INTEGER, $emoji)
    ON CONFLICT DO NOTHING RETURNING message_id;
  LET s AS UPDATE channel_seq SET last_seq = last_seq + 1 WHERE channel_id = $id::INTEGER AND EXISTS (FROM added) RETURNING channel_id, last_seq;
  INSERT INTO events SELECT channel_id, last_seq, 'reaction', $mid::BIGINT FROM s;
$$;

CREATE ROUTE remove_reaction DELETE '/channels/:id/messages/:mid/reactions/:emoji' GROUP api STATUS 204 AS $$
  SELECT quackapi_error(403, 'Join the channel first') WHERE NOT is_member($id::INTEGER, $claims_sub::INTEGER);
  LET gone AS DELETE FROM reactions WHERE channel_id = $id::INTEGER AND message_id = $mid::BIGINT
    AND user_id = $claims_sub::INTEGER AND emoji = $emoji RETURNING message_id;
  LET s AS UPDATE channel_seq SET last_seq = last_seq + 1 WHERE channel_id = $id::INTEGER AND EXISTS (FROM gone) RETURNING channel_id, last_seq;
  INSERT INTO events SELECT channel_id, last_seq, 'reaction', $mid::BIGINT FROM s;
$$;

CREATE ROUTE mark_read PUT '/channels/:id/read' GROUP api STATUS 204
  PARAM up_to BIGINT GE 0
AS $$
  SELECT quackapi_error(403, 'Join the channel first') WHERE NOT is_member($id::INTEGER, $claims_sub::INTEGER);
  UPDATE members SET last_read = greatest(last_read, least($up_to, (SELECT last_seq FROM channel_seq WHERE channel_id = $id::INTEGER)))
  WHERE channel_id = $id::INTEGER AND user_id = $claims_sub::INTEGER;
$$;

CREATE ROUTE search GET '/search' GROUP api
  PARAM q VARCHAR MIN_LENGTH 1 MAX_LENGTH 200
  PARAM n INTEGER DEFAULT 50 GE 1 LE 200
AS
  SELECT m.channel_id, c.name AS channel, m.id, m.author, m.text, m.created_at
  FROM message_list m JOIN my_channels($claims_sub::INTEGER) c ON c.id = m.channel_id
  WHERE NOT m.deleted AND contains(lower(m.text), lower($q))
  ORDER BY m.created_at DESC, m.id DESC LIMIT $n;

-- The page calls this every 20 seconds, and while someone types.
CREATE ROUTE here PUT '/channels/:id/presence' GROUP api STATUS 204
  PARAM typing BOOLEAN DEFAULT false
AS $$
  SELECT quackapi_error(403, 'Join the channel first') WHERE NOT is_member($id::INTEGER, $claims_sub::INTEGER);
  INSERT INTO presence VALUES ($id::INTEGER, $claims_sub::INTEGER, now(), CASE WHEN $typing THEN now() END)
    ON CONFLICT DO UPDATE SET seen_at = excluded.seen_at, typing_at = excluded.typing_at;
$$;

------------------------------------------------------------------------------------------------------------------------
-- 7  Live updates
------------------------------------------------------------------------------------------------------------------------

-- The middleware checked the session and the channel when the stream opened. A stream asks again at each poll, so that
-- signing out, or being removed from a private channel, also ends a stream that is open.
CREATE OR REPLACE MACRO still_signed_in(sid) AS
  CASE WHEN session_open(sid) THEN true ELSE quackapi_error(401, 'Signed out') END;

CREATE OR REPLACE MACRO still_allowed(ch, uid, sid) AS
  CASE WHEN still_signed_in(sid) AND can_read(ch, uid) THEN true ELSE quackapi_error(404, 'No such channel') END;

-- What happened in a channel after the event `since`, or the last 50 events. No event is missed: see channel_seq.
-- The news is one list next to the check, because DuckDB leaves out a check that is joined to rows when there are none.
CREATE OR REPLACE MACRO channel_news(ch, uid, sid, since) AS TABLE
  SELECT unnest(news, max_depth := 2)    -- the list to rows, and each row to columns
  FROM (SELECT still_allowed(ch, uid, sid) AS allowed, (
    SELECT list(n ORDER BY n.id) FROM (
      SELECT e.seq AS id, e.kind, m.id AS message_id, m.author, m.text, m.created_at, m.edited, m.deleted, m.mentions, m.reactions
      FROM events e
      JOIN channel_seq s ON s.channel_id = e.channel_id AND e.seq > coalesce(since, s.last_seq - 50)
      JOIN message_list m ON m.channel_id = e.channel_id AND m.id = e.message_id
      WHERE e.channel_id = ch) n) AS news)
  WHERE allowed;

-- The same news as server-sent events, for the page, and over a WebSocket. $last_id is the last event that this client
-- got, so each is sent once. A browser that reconnects to the event stream sends that id by itself (Last-Event-ID). A
-- WebSocket client passes it as ?last_id=.
CREATE STREAM channel_events GET '/channels/:id/events' GROUP api WITH (interval = '250ms') AS
  SELECT kind AS sse_event, * FROM channel_news($id::INTEGER, $claims_sub::INTEGER, $claims_sid, $last_id::BIGINT);

CREATE STREAM channel_socket WS '/channels/:id/ws' GROUP api WITH (interval = '250ms') AS
  FROM channel_news($id::INTEGER, $claims_sub::INTEGER, $claims_sid, $last_id::BIGINT);

-- Who is here and who types. The id is a hash of the answer, so an event goes out only when something changed. The last
-- id is compared only after the check, so that the check always runs.
CREATE STREAM channel_presence GET '/channels/:id/presence' GROUP api WITH (interval = '500ms') AS
  SELECT md5(here::VARCHAR || typing::VARCHAR) AS sse_id, here, typing
  FROM (SELECT coalesce(list(u.name ORDER BY u.name), []) AS here,
               coalesce(list(u.name ORDER BY u.name) FILTER (WHERE typing_at > now() - INTERVAL 5 SECOND), []) AS typing
        FROM presence p JOIN users u ON u.id = p.user_id
        WHERE p.channel_id = $id::INTEGER AND seen_at > now() - INTERVAL 45 SECOND)
  WHERE sse_id IS DISTINCT FROM CASE WHEN still_allowed($id::INTEGER, $claims_sub::INTEGER, $claims_sid) THEN $last_id END;

CREATE STREAM unread GET '/unread' GROUP api WITH (interval = '1s') AS
  SELECT md5(channels::VARCHAR) AS sse_id, channels
  FROM (SELECT coalesce(list({'id': id, 'unread': unread, 'mentions': mentions} ORDER BY id), []) AS channels
        FROM my_channels($claims_sub::INTEGER) WHERE joined)
  WHERE sse_id IS DISTINCT FROM CASE WHEN still_signed_in($claims_sid) THEN $last_id END;

------------------------------------------------------------------------------------------------------------------------
-- 8  Serve
------------------------------------------------------------------------------------------------------------------------

.print Chat is starting (press Ctrl-C to stop)
FROM quackapi_serve(coalesce(nullif(getenv('CHAT_PORT'), ''), '8000')::INTEGER,
  host := coalesce(nullif(getenv('CHAT_HOST'), ''), '127.0.0.1'),
  block := true,
  drain_timeout_sec := 5,
  security_headers := true,
  hide_errors := true,
  http_client := 'httplib',    -- the chat calls no other service, so it needs no faster client
  api_title := 'Team chat');
