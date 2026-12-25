-- Conduit, the RealWorld blogging API, ported from the FastAPI app in original/.
--
--   cd examples/from-fastapi
--   CONDUIT_SECRET="$(openssl rand -hex 32)" duckdb conduit.duckdb -f app.sql
--
-- Run it from this folder, because it reads schema.sql. It serves on http://127.0.0.1:8000 until you press Ctrl-C.
-- CONDUIT_PORT names another port.
-- The parts come in the order of the original's files, and each says what it replaces.

LOAD quackapi;

-- Stop at the first mistake in this file, and don't print a result for every statement.
.bail on
.mode trash


-- ============================================================ config.py and security.py

-- The secret signs the tokens, so whoever knows it can be anyone. There is no default: without it nothing starts.
SELECT error('Set CONDUIT_SECRET to at least 32 random characters, as from: openssl rand -hex 32')
WHERE length(coalesce(getenv('CONDUIT_SECRET'), '')) < 32;

CREATE AUTH session AS JWT (SECRET getenv('CONDUIT_SECRET'));


-- ============================================================ models.py

.read schema.sql


-- ============================================================ main.py: the shape of errors

-- @app.exception_handler(...): Conduit's clients expect {"errors": {"<field>": ["<what is wrong>"]}}.
-- $detail is text: a message, the object given to quackapi_error, or the list of mistakes that a 422 has.
CREATE OR REPLACE MACRO validation_errors(mistakes) AS (
  -- [{"loc": ["query", "limit"], "msg": "…", …}] becomes {"limit": ["…"]}
  SELECT map_from_entries(list({'k': field, 'v': messages}))
  FROM (
    SELECT coalesce(nullif(array_to_string((mistake->>'$.loc[*]')[2:], '.'), ''), 'body') AS field,
           list(mistake->>'msg') AS messages
    FROM (SELECT unnest(json_extract(mistakes, '$[*]')) AS mistake)
    GROUP BY field
  )
);

CREATE ERROR HANDLER FOR ANY AS
SELECT CASE json_type(detail) WHEN 'ARRAY' THEN validation_errors(detail)::JSON ELSE detail END AS errors
FROM (SELECT CASE WHEN json_valid($detail) THEN $detail::JSON ELSE {'detail': [$detail]}::JSON END AS detail);


-- ============================================================ schemas.py: request bodies

-- A Pydantic model for a request becomes a table macro here: it takes the JSON and gives one row with typed
-- columns, or ends the request with a 422 that lists every mistake.
--
-- Most APIs need none of this. A field at the top of the body is a PARAM with MIN_LENGTH, PATTERN or DEFAULT, checked
-- before the handler runs. Conduit wraps its fields in "user" or "article", and inside a wrapper there are no such
-- limits. (BODY SCHEMA has them, from a JSON Schema, but needs one more extension.)

-- One field of type str: what is wrong with it, or NULL. `required` false means that it may be left out.
CREATE OR REPLACE MACRO text_error(value, required := true, min_length := 0, max_length := NULL) AS
CASE
  WHEN value IS NULL THEN CASE WHEN required THEN 'Field required' END
  WHEN json_type(value) = 'NULL' AND NOT required THEN 'Value error, can''t be null'
  WHEN json_type(value) <> 'VARCHAR' THEN 'Input should be a valid string'
  WHEN length(value->>'$') < min_length THEN
    'String should have at least ' || min_length || CASE min_length WHEN 1 THEN ' character' ELSE ' characters' END
  WHEN length(value->>'$') > max_length THEN 'String should have at most ' || max_length || ' characters'
END;

CREATE OR REPLACE MACRO email_error(value, required := true) AS
CASE
  WHEN text_error(value, required := required) IS NOT NULL THEN text_error(value, required := required)
  WHEN NOT regexp_matches(value->>'$', '^[^@\s]+@[^@\s]+\.[^@\s]+$')
    THEN 'String should match pattern ''^[^@\s]+@[^@\s]+\.[^@\s]+$'''
END;

-- str | None
CREATE OR REPLACE MACRO optional_text_error(value) AS
CASE WHEN json_type(value) <> 'NULL' THEN text_error(value, required := false) END;

-- list[NonEmpty], which may be left out
CREATE OR REPLACE MACRO tags_error(value, null_message) AS
CASE
  WHEN json_type(value) = 'NULL' THEN null_message
  WHEN json_type(value) <> 'ARRAY' THEN 'Input should be a valid list'
  ELSE list_filter(list_transform(value::JSON[], lambda tag: text_error(tag, min_length := 1)),
                   lambda message: message IS NOT NULL)[1]
END;

-- True when every message is NULL. Otherwise it answers 422 {"errors": {"article.title": ["…"]}}.
CREATE OR REPLACE MACRO valid(messages) AS
CASE
  WHEN len(list_filter(map_values(messages), lambda message: message IS NOT NULL)) = 0 THEN true
  ELSE quackapi_error(422, map_from_entries(list_transform(
         list_filter(map_entries(messages), lambda e: e.value IS NOT NULL),
         lambda e: {'k': e.key, 'v': [e.value]})))
END;

-- The object inside the wrapper.
CREATE OR REPLACE MACRO wrapped(name, value) AS
CASE
  WHEN json_type(value) = 'OBJECT' THEN value
  ELSE quackapi_error(422, MAP {name: ['Input should be a valid dictionary or object to extract fields from']})
END;

-- class NewUser
CREATE OR REPLACE MACRO new_user(payload) AS TABLE
SELECT j->>'username' AS username, j->>'email' AS email, j->>'password' AS password
FROM (SELECT wrapped('user', payload) AS j)
WHERE valid(MAP {
  'user.username': text_error(j->'username', min_length := 1, max_length := 64),
  'user.email': email_error(j->'email'),
  'user.password': text_error(j->'password', min_length := 8)
});

-- class LoginUser
CREATE OR REPLACE MACRO login_user(payload) AS TABLE
SELECT j->>'email' AS email, j->>'password' AS password
FROM (SELECT wrapped('user', payload) AS j)
WHERE valid(MAP {
  'user.email': text_error(j->'email'),
  'user.password': text_error(j->'password')
});

-- class UpdateUser. model_dump(exclude_unset=True) becomes: NULL means "not sent", and for bio and image, which
-- may be set to null, has_bio and has_image tell.
CREATE OR REPLACE MACRO update_user(payload) AS TABLE
SELECT j->>'username' AS username, j->>'email' AS email, j->>'password' AS password,
       (j->'bio') IS NOT NULL AS has_bio, nullif(j->>'bio', '') AS bio,
       (j->'image') IS NOT NULL AS has_image, nullif(j->>'image', '') AS image
FROM (SELECT wrapped('user', payload) AS j)
WHERE valid(MAP {
  'user.email': email_error(j->'email', required := false),
  'user.username': text_error(j->'username', required := false, min_length := 1, max_length := 64),
  'user.password': text_error(j->'password', required := false, min_length := 8),
  'user.bio': optional_text_error(j->'bio'),
  'user.image': optional_text_error(j->'image')
});

-- class NewArticle. Tags are stored sorted and once each.
CREATE OR REPLACE MACRO new_article(payload) AS TABLE
SELECT j->>'title' AS title, j->>'description' AS description, j->>'body' AS body,
       coalesce(list_sort(list_distinct((j->'tagList')::VARCHAR[])), []) AS tags
FROM (SELECT wrapped('article', payload) AS j)
WHERE valid(MAP {
  'article.title': text_error(j->'title', min_length := 1),
  'article.description': text_error(j->'description', min_length := 1),
  'article.body': text_error(j->'body', min_length := 1),
  'article.tagList': tags_error(j->'tagList', 'Input should be a valid list')
});

-- class UpdateArticle
CREATE OR REPLACE MACRO update_article(payload) AS TABLE
SELECT j->>'title' AS title, j->>'description' AS description, j->>'body' AS body,
       list_sort(list_distinct((j->'tagList')::VARCHAR[])) AS tags
FROM (SELECT wrapped('article', payload) AS j)
WHERE valid(MAP {
  'article.title': text_error(j->'title', required := false, min_length := 1),
  'article.description': text_error(j->'description', required := false, min_length := 1),
  'article.body': text_error(j->'body', required := false, min_length := 1),
  'article.tagList': tags_error(j->'tagList', 'Value error, can''t be null')
});

-- class NewComment
CREATE OR REPLACE MACRO new_comment(payload) AS TABLE
SELECT j->>'body' AS body
FROM (SELECT wrapped('comment', payload) AS j)
WHERE valid(MAP {'comment.body': text_error(j->'body', min_length := 1)});


-- ============================================================ security.py: dependencies

-- A dependency is a table macro too. A route runs it in a LET, before anything else:
--
--   LET me AS FROM signed_in($authorization);          -- user: CurrentUser
--   LET me AS FROM maybe_signed_in($authorization);    -- user: OptionalUser
--
-- With "Authorization: Bearer <jwt>" none of this is needed: write REQUIRE session, or REQUIRE session OPTIONAL,
-- on the route and use $claims_sub. Conduit's clients say "Token" instead of "Bearer", which REQUIRE doesn't
-- take, so these macros read the header and check the token with quackapi_verify_auth.

-- One row: the caller, or NULLs without a token. A bad token is a 401 on every route.
CREATE OR REPLACE MACRO maybe_signed_in(header) AS TABLE
SELECT CASE
         WHEN header IS NULL THEN NULL
         WHEN u.id IS NULL
           THEN quackapi_error(401, {'token': ['is invalid']}, {'WWW-Authenticate': 'Token'})
         ELSE u.id
       END AS id
FROM (SELECT quackapi_verify_auth('session', regexp_extract(header, '^Token (.+)$', 1)) AS token)
LEFT JOIN users u ON token.ok AND u.id = TRY_CAST(token.claims_json->>'sub' AS INTEGER);

CREATE OR REPLACE MACRO signed_in(header) AS TABLE
SELECT CASE
         WHEN header IS NULL
           THEN quackapi_error(401, {'token': ['is missing']}, {'WWW-Authenticate': 'Token'})
         ELSE id
       END AS id
FROM maybe_signed_in(header);

CREATE OR REPLACE MACRO create_token(user_id) AS
quackapi_sign_token('session', {'sub': user_id::VARCHAR}::JSON, 7 * 24 * 3600);


-- ============================================================ schemas.py: answers

-- A response_model is a macro that names the fields to send. `u` is a row of users, and `viewer` the id of the
-- caller, NULL for a visitor.

-- class UserOut
CREATE OR REPLACE MACRO user_out(u) AS {
  'email': u.email,
  'token': create_token(u.id),
  'username': u.username,
  'bio': u.bio,
  'image': u.image
};

-- class Profile
CREATE OR REPLACE MACRO profile_of(u, viewer) AS {
  'username': u.username,
  'bio': u.bio,
  'image': u.image,
  'following': EXISTS (FROM follows f WHERE f.follower_id = viewer AND f.followed_id = u.id)
};

-- class ArticleSummary, for lists, which leave out the body
CREATE OR REPLACE MACRO article_summary(a, u, viewer) AS {
  'slug': a.slug,
  'title': a.title,
  'description': a.description,
  'tagList': a.tags,
  'createdAt': a.created_at,
  'updatedAt': a.updated_at,
  'favorited': EXISTS (FROM favorites f WHERE f.article_id = a.id AND f.user_id = viewer),
  'favoritesCount': (SELECT count(*) FROM favorites f WHERE f.article_id = a.id),
  'author': profile_of(u, viewer)
};

-- class ArticleOut(ArticleSummary)
CREATE OR REPLACE MACRO article_out(slug_, viewer) AS TABLE
SELECT struct_insert(article_summary(a, u, viewer), body := a.body) AS article
FROM articles a JOIN users u ON u.id = a.author_id
WHERE a.slug = slug_;

-- class ArticlesResponse: one page of the articles with these ids, and how many there are in all
CREATE OR REPLACE MACRO articles_page(article_ids, viewer, limit_, offset_) AS TABLE
SELECT coalesce(list(article ORDER BY created_at DESC, id DESC), []) AS articles,
       len(article_ids) AS "articlesCount"
FROM (
  SELECT a.id, a.created_at, article_summary(a, u, viewer) AS article
  FROM articles a JOIN users u ON u.id = a.author_id
  WHERE list_contains(article_ids, a.id)
  ORDER BY a.created_at DESC, a.id DESC
  LIMIT limit_ OFFSET offset_
);

-- class CommentOut
CREATE OR REPLACE MACRO comment_out(c, u, viewer) AS {
  'id': c.id,
  'createdAt': c.created_at,
  'updatedAt': c.updated_at,
  'body': c.body,
  'author': profile_of(u, viewer)
};


-- ============================================================ helpers of the routers

-- check_unique: the username, unless someone else has it or the e-mail address. Without this the UNIQUE columns
-- would still refuse with a 409, but in the database's words.
CREATE OR REPLACE MACRO check_unique(name, address, own_id) AS
CASE
  WHEN EXISTS (FROM users WHERE username = name AND id <> own_id)
    THEN quackapi_error(409, {'username': ['has already been taken']})
  WHEN EXISTS (FROM users WHERE email = address AND id <> own_id)
    THEN quackapi_error(409, {'email': ['has already been taken']})
  ELSE name
END;

-- get_user_or_404
CREATE OR REPLACE MACRO user_or_404(name) AS
coalesce((SELECT id FROM users WHERE username = name), quackapi_error(404, {'profile': ['not found']}));

-- get_article_or_404
CREATE OR REPLACE MACRO article_or_404(slug_) AS
coalesce((SELECT id FROM articles WHERE slug = slug_), quackapi_error(404, {'article': ['not found']}));

-- get_own_article
CREATE OR REPLACE MACRO own_article(slug_, user_id) AS
CASE
  WHEN (SELECT author_id FROM articles WHERE id = article_or_404(slug_)) = user_id THEN article_or_404(slug_)
  ELSE quackapi_error(403, {'article': ['is not yours']})
END;

-- unique_slug: 'How to train' gives how-to-train, then how-to-train-2 and so on when it is taken
CREATE OR REPLACE MACRO slug_base(title) AS
coalesce(nullif(trim(regexp_replace(
  lower(regexp_replace(strip_accents(title), '[^\x00-\x7F]', '', 'g')), '[^a-z0-9]+', '-', 'g'), '-'), ''), 'article');

CREATE OR REPLACE MACRO unique_slug(title, own_id) AS (
  WITH base AS (SELECT slug_base(title) AS slug),
       taken AS (SELECT a.slug FROM articles a, base WHERE starts_with(a.slug, base.slug) AND a.id <> own_id),
       candidates AS (SELECT unnest(range(1, (SELECT count(*) FROM taken) + 2)) AS n)
  SELECT base.slug || CASE n WHEN 1 THEN '' ELSE '-' || n END AS candidate
  FROM base, candidates
  WHERE candidate NOT IN (SELECT slug FROM taken)
  ORDER BY n
  LIMIT 1
);


-- ============================================================ routers: APIRouter(prefix=…, tags=…)

CREATE GROUP users WITH (prefix = '/api', tags = 'users');
CREATE GROUP profiles WITH (prefix = '/api/profiles', tags = 'profiles');
CREATE GROUP articles WITH (prefix = '/api', tags = 'articles');
CREATE GROUP comments WITH (prefix = '/api/articles', tags = 'comments');

-- How to read the routes below:
--   * A route between $$ and $$ is one transaction, like a session with one commit at the end. LET keeps rows for the
--     statements after it, and quackapi_error in any of them ends the request and undoes the earlier ones.
--   * BODY TYPE '{"user": "JSON"}' is the wrapper model: the body must be JSON with a "user" in it. The macro of the
--     model inside then checks $user.
--   * REQUIRE would put the padlock in /docs. With a header of our own, OPENAPI does, and HIDDEN keeps the header out
--     of the list of parameters, where Swagger UI wouldn't send it.
--   * ENVELOPE object sends the one row as {…} instead of [{…}].


-- ============================================================ routers/users.py

CREATE ROUTE register POST '/users' GROUP users STATUS 201 ENVELOPE object
  SUMMARY 'Sign up'
  OPENAPI '{"requestBody": {"content": {"application/json": {"example":
            {"user": {"username": "ada", "email": "ada@example.com", "password": "analytical"}}}}}}'
  BODY TYPE '{"user": "JSON"}'
AS $$
  LET new AS
    SELECT * REPLACE (check_unique(username, email, 0) AS username) FROM new_user($user);
  LET u AS
    INSERT INTO users (username, email, password_hash)
    SELECT username, email, quackapi_hash_password(password) FROM new
    RETURNING *;
  SELECT user_out(u) AS "user" FROM u;
$$;

CREATE ROUTE login POST '/users/login' GROUP users ENVELOPE object
  SUMMARY 'Sign in'
  OPENAPI '{"requestBody": {"content": {"application/json": {"example":
            {"user": {"email": "ada@example.com", "password": "analytical"}}}}}}'
  BODY TYPE '{"user": "JSON"}'
AS $$
  LET sent AS FROM login_user($user);
  -- DUMMY_HASH: without an account the hash is NULL, which is refused after as long as a wrong password takes.
  SELECT quackapi_error(401, {'credentials': ['are invalid']}) FROM sent
  WHERE NOT quackapi_verify_password(password, (SELECT password_hash FROM users u WHERE u.email = sent.email));
  SELECT user_out(u) AS "user" FROM users u WHERE email = (SELECT email FROM sent);
$$;

CREATE ROUTE get_user GET '/user' GROUP users ENVELOPE object
  SUMMARY 'The signed-in user'
  OPENAPI '{"security": [{"Token": []}]}' PARAM authorization HEADER DEFAULT NULL HIDDEN
AS $$
  LET me AS FROM signed_in($authorization);
  SELECT user_out(u) AS "user" FROM users u WHERE id = (SELECT id FROM me);
$$;

CREATE ROUTE update_user PUT '/user' GROUP users ENVELOPE object
  SUMMARY 'Change some fields of the signed-in user'
  OPENAPI '{"security": [{"Token": []}], "requestBody": {"content": {"application/json": {"example":
            {"user": {"bio": "I write programs."}}}}}}'
  BODY TYPE '{"user": "JSON"}'
  PARAM authorization HEADER DEFAULT NULL HIDDEN
AS $$
  LET me AS FROM signed_in($authorization);
  LET new AS
    SELECT n.* REPLACE (check_unique(n.username, n.email, me.id) AS username) FROM update_user($user) n, me;
  LET u AS
    UPDATE users SET
      username = coalesce(new.username, users.username),
      email = coalesce(new.email, users.email),
      password_hash = CASE WHEN new.password IS NULL THEN users.password_hash
                           ELSE quackapi_hash_password(new.password) END,
      bio = CASE WHEN new.has_bio THEN new.bio ELSE users.bio END,
      image = CASE WHEN new.has_image THEN new.image ELSE users.image END
    FROM me, new
    WHERE users.id = me.id
    RETURNING users.*;
  SELECT user_out(u) AS "user" FROM u;
$$;


-- ============================================================ routers/profiles.py

CREATE ROUTE get_profile GET '/:username' GROUP profiles ENVELOPE object
  OPENAPI '{"security": [{"Token": []}]}' PARAM authorization HEADER DEFAULT NULL HIDDEN
AS $$
  LET me AS FROM maybe_signed_in($authorization);
  SELECT profile_of(u, (SELECT id FROM me)) AS profile FROM users u WHERE id = user_or_404($username);
$$;

CREATE ROUTE follow POST '/:username/follow' GROUP profiles ENVELOPE object
  OPENAPI '{"security": [{"Token": []}]}' PARAM authorization HEADER DEFAULT NULL HIDDEN
AS $$
  LET me AS FROM signed_in($authorization);
  LET them AS SELECT user_or_404($username) AS id;
  INSERT OR IGNORE INTO follows
    SELECT me.id, CASE WHEN them.id = me.id THEN quackapi_error(422, {'profile': ['can''t be your own']})
                       ELSE them.id END
    FROM me, them;
  SELECT profile_of(u, me.id) AS profile FROM me, them JOIN users u USING (id);
$$;

CREATE ROUTE unfollow DELETE '/:username/follow' GROUP profiles ENVELOPE object
  OPENAPI '{"security": [{"Token": []}]}' PARAM authorization HEADER DEFAULT NULL HIDDEN
AS $$
  LET me AS FROM signed_in($authorization);
  LET them AS SELECT user_or_404($username) AS id;
  DELETE FROM follows WHERE follower_id = (SELECT id FROM me) AND followed_id = (SELECT id FROM them);
  SELECT profile_of(u, me.id) AS profile FROM me, them JOIN users u USING (id);
$$;


-- ============================================================ routers/articles.py: reading

-- tag: str | None = None becomes PARAM … DEFAULT NULL, and Query(20, ge=1, le=100) becomes DEFAULT 20 GE 1 LE 100.
CREATE ROUTE list_articles GET '/articles' GROUP articles ENVELOPE object
  SUMMARY 'The newest articles, or those with a tag, by an author or liked by someone'
  OPENAPI '{"security": [{"Token": []}]}' PARAM authorization HEADER DEFAULT NULL HIDDEN
  PARAM tag VARCHAR DEFAULT NULL
  PARAM author VARCHAR DEFAULT NULL
  PARAM favorited VARCHAR DEFAULT NULL
  PARAM limit INTEGER DEFAULT 20 GE 1 LE 100
  PARAM offset BIGINT DEFAULT 0 GE 0
AS $$
  LET me AS FROM maybe_signed_in($authorization);
  LET found AS
    SELECT coalesce(list(a.id), []) AS ids
    FROM articles a JOIN users u ON u.id = a.author_id
    WHERE ($tag IS NULL OR list_contains(a.tags, $tag))
      AND ($author IS NULL OR u.username = $author)
      AND ($favorited IS NULL OR a.id IN (
            SELECT f.article_id FROM favorites f JOIN users fan ON fan.id = f.user_id
            WHERE fan.username = $favorited));
  FROM articles_page((SELECT ids FROM found), (SELECT id FROM me), $limit, $offset);
$$;

-- FastAPI needs this before /articles/{slug}. Here the more exact path wins in any order.
CREATE ROUTE feed GET '/articles/feed' GROUP articles ENVELOPE object
  SUMMARY 'Articles by the people you follow'
  OPENAPI '{"security": [{"Token": []}]}' PARAM authorization HEADER DEFAULT NULL HIDDEN
  PARAM limit INTEGER DEFAULT 20 GE 1 LE 100
  PARAM offset BIGINT DEFAULT 0 GE 0
AS $$
  LET me AS FROM signed_in($authorization);
  LET found AS
    SELECT coalesce(list(a.id), []) AS ids
    FROM articles a
    WHERE a.author_id IN (SELECT followed_id FROM follows, me WHERE follower_id = me.id);
  FROM articles_page((SELECT ids FROM found), (SELECT id FROM me), $limit, $offset);
$$;

-- For a missing row, EMPTY STATUS is shorter than an error in the handler. Its body goes through the error handler too.
CREATE ROUTE get_article GET '/articles/:slug' GROUP articles
  ENVELOPE object EMPTY STATUS 404 BODY '{"article": ["not found"]}'
  OPENAPI '{"security": [{"Token": []}]}' PARAM authorization HEADER DEFAULT NULL HIDDEN
AS $$
  LET me AS FROM maybe_signed_in($authorization);
  FROM article_out($slug, (SELECT id FROM me));
$$;

CREATE ROUTE list_tags GET '/tags' GROUP articles ENVELOPE object TAGS ('tags') AS
SELECT coalesce(list_sort(list_distinct(flatten(list(tags)))), []) AS tags FROM articles;


-- ============================================================ routers/articles.py: writing

CREATE ROUTE create_article POST '/articles' GROUP articles STATUS 201 ENVELOPE object
  OPENAPI '{"security": [{"Token": []}], "requestBody": {"content": {"application/json": {"example":
            {"article": {"title": "How to train", "description": "Ever wonder?", "body": "Slowly.", "tagList": ["dragons"]}}}}}}'
  BODY TYPE '{"article": "JSON"}'
  PARAM authorization HEADER DEFAULT NULL HIDDEN
AS $$
  LET me AS FROM signed_in($authorization);
  LET new AS SELECT *, unique_slug(title, 0) AS slug FROM new_article($article);
  INSERT INTO articles (slug, title, description, body, tags, author_id)
    SELECT slug, title, description, body, tags, me.id FROM new, me;
  FROM article_out((SELECT slug FROM new), (SELECT id FROM me));
$$;

CREATE ROUTE update_article PUT '/articles/:slug' GROUP articles ENVELOPE object
  SUMMARY 'Change some fields of your article. A new title gives a new slug'
  OPENAPI '{"security": [{"Token": []}], "requestBody": {"content": {"application/json": {"example":
            {"article": {"title": "How to train, again"}}}}}}'
  BODY TYPE '{"article": "JSON"}'
  PARAM authorization HEADER DEFAULT NULL HIDDEN
AS $$
  LET me AS FROM signed_in($authorization);
  LET it AS SELECT own_article($slug, (SELECT id FROM me)) AS id;
  LET new AS
    SELECT n.*, CASE WHEN title IS NULL THEN $slug ELSE unique_slug(title, it.id) END AS slug
    FROM update_article($article) n, it;
  UPDATE articles SET
      slug = new.slug,
      title = coalesce(new.title, articles.title),
      description = coalesce(new.description, articles.description),
      body = coalesce(new.body, articles.body),
      tags = coalesce(new.tags, articles.tags),
      updated_at = now()
    FROM new, it
    WHERE articles.id = it.id;
  FROM article_out((SELECT slug FROM new), (SELECT id FROM me));
$$;

-- cascade="all, delete-orphan" is spelled out here.
CREATE ROUTE delete_article DELETE '/articles/:slug' GROUP articles STATUS 204
  OPENAPI '{"security": [{"Token": []}]}' PARAM authorization HEADER DEFAULT NULL HIDDEN
AS $$
  LET me AS FROM signed_in($authorization);
  LET it AS SELECT own_article($slug, (SELECT id FROM me)) AS id;
  DELETE FROM comments WHERE article_id = (SELECT id FROM it);
  DELETE FROM favorites WHERE article_id = (SELECT id FROM it);
  DELETE FROM articles WHERE id = (SELECT id FROM it);
$$;

CREATE ROUTE favorite POST '/articles/:slug/favorite' GROUP articles ENVELOPE object
  OPENAPI '{"security": [{"Token": []}]}' PARAM authorization HEADER DEFAULT NULL HIDDEN
AS $$
  LET me AS FROM signed_in($authorization);
  LET it AS SELECT article_or_404($slug) AS id;
  INSERT OR IGNORE INTO favorites SELECT me.id, it.id FROM me, it;
  FROM article_out($slug, (SELECT id FROM me));
$$;

CREATE ROUTE unfavorite DELETE '/articles/:slug/favorite' GROUP articles ENVELOPE object
  OPENAPI '{"security": [{"Token": []}]}' PARAM authorization HEADER DEFAULT NULL HIDDEN
AS $$
  LET me AS FROM signed_in($authorization);
  LET it AS SELECT article_or_404($slug) AS id;
  DELETE FROM favorites WHERE user_id = (SELECT id FROM me) AND article_id = (SELECT id FROM it);
  FROM article_out($slug, (SELECT id FROM me));
$$;


-- ============================================================ routers/comments.py

CREATE ROUTE list_comments GET '/:slug/comments' GROUP comments ENVELOPE object
  OPENAPI '{"security": [{"Token": []}]}' PARAM authorization HEADER DEFAULT NULL HIDDEN
AS $$
  LET me AS FROM maybe_signed_in($authorization);
  LET it AS SELECT article_or_404($slug) AS id;
  SELECT coalesce(list(comment_out(c, u, (SELECT id FROM me)) ORDER BY c.id), []) AS comments
  FROM comments c JOIN users u ON u.id = c.author_id
  WHERE c.article_id = (SELECT id FROM it);
$$;

CREATE ROUTE add_comment POST '/:slug/comments' GROUP comments STATUS 201 ENVELOPE object
  OPENAPI '{"security": [{"Token": []}], "requestBody": {"content": {"application/json": {"example":
            {"comment": {"body": "Thank you!"}}}}}}'
  BODY TYPE '{"comment": "JSON"}'
  PARAM authorization HEADER DEFAULT NULL HIDDEN
AS $$
  LET me AS FROM signed_in($authorization);
  LET new AS FROM new_comment($comment);
  LET it AS SELECT article_or_404($slug) AS id;
  LET c AS
    INSERT INTO comments (body, article_id, author_id)
    SELECT new.body, it.id, me.id FROM new, it, me
    RETURNING *;
  SELECT comment_out(c, u, (SELECT id FROM me)) AS "comment" FROM c JOIN users u ON u.id = c.author_id;
$$;

CREATE ROUTE delete_comment DELETE '/:slug/comments/:comment_id' GROUP comments STATUS 204
  OPENAPI '{"security": [{"Token": []}]}' PARAM authorization HEADER DEFAULT NULL HIDDEN
  PARAM comment_id BIGINT
AS $$
  LET me AS FROM signed_in($authorization);
  LET it AS SELECT article_or_404($slug) AS id;
  LET c AS
    SELECT CASE
      WHEN c.id IS NULL THEN quackapi_error(404, {'comment': ['not found']})
      WHEN c.author_id <> me.id THEN quackapi_error(403, {'comment': ['is not yours']})
      ELSE c.id END AS id
    FROM me, it LEFT JOIN comments c ON c.id = $comment_id AND c.article_id = it.id;
  DELETE FROM comments WHERE id = (SELECT id FROM c);
$$;


-- ============================================================ main.py: run it

.print Conduit is starting. Press Ctrl-C to stop it.
FROM quackapi_serve(
  coalesce(nullif(getenv('CONDUIT_PORT'), ''), '8000')::INTEGER,
  cors_origins := '*',              -- CORSMiddleware
  api_title := 'Conduit',           -- FastAPI(title=…, version=…)
  api_version := '1.0.0',
  -- APIKeyHeader(name="Authorization", scheme_name="Token"): the Authorize button of /docs
  openapi := '{"components": {"securitySchemes": {"Token": {"type": "apiKey", "in": "header", "name": "Authorization",
               "description": "Token <jwt>, with the word Token"}}}}',
  hide_errors := true,              -- FastAPI's "Internal Server Error"
  http_client := 'httplib',         -- no route calls another service, so it needs no faster client
  block := true
);
