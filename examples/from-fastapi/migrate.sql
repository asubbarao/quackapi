-- Copies everything from the FastAPI app's SQLite file into an empty DuckDB file:
--
--   CONDUIT_SQLITE=original/conduit.sqlite duckdb conduit.duckdb -f migrate.sql
--
-- People keep their passwords, because both apps store the same kind of hash. With the same CONDUIT_SECRET they even
-- stay signed in.

.bail on
INSTALL sqlite;
LOAD sqlite;
.read schema.sql

SET VARIABLE old = getenv('CONDUIT_SQLITE');

BEGIN;

INSERT INTO users BY NAME
SELECT id, email, username, password_hash, bio, image FROM sqlite_scan(getvariable('old'), 'users');

INSERT INTO follows BY NAME FROM sqlite_scan(getvariable('old'), 'follows');
INSERT INTO favorites BY NAME FROM sqlite_scan(getvariable('old'), 'favorites');

-- Two tables of tags become one list. The times in SQLite are UTC, but don't say so.
INSERT INTO articles BY NAME
SELECT a.id, slug, title, description, body, author_id,
       created_at AT TIME ZONE 'UTC' AS created_at,
       updated_at AT TIME ZONE 'UTC' AS updated_at,
       coalesce((SELECT list(t.name ORDER BY t.name)
                 FROM sqlite_scan(getvariable('old'), 'article_tags') l
                 JOIN sqlite_scan(getvariable('old'), 'tags') t ON t.id = l.tag_id
                 WHERE l.article_id = a.id), []) AS tags
FROM sqlite_scan(getvariable('old'), 'articles') a;

INSERT INTO comments BY NAME
SELECT id, body, article_id, author_id,
       created_at AT TIME ZONE 'UTC' AS created_at,
       updated_at AT TIME ZONE 'UTC' AS updated_at
FROM sqlite_scan(getvariable('old'), 'comments');

-- New rows must get numbers after the copied ones.
SELECT max(nextval('user_ids')) FROM range((SELECT coalesce(max(id), 0) FROM users));
SELECT max(nextval('article_ids')) FROM range((SELECT coalesce(max(id), 0) FROM articles));
SELECT max(nextval('comment_ids')) FROM range((SELECT coalesce(max(id), 0) FROM comments));

COMMIT;

SELECT (SELECT count(*) FROM users) AS users, (SELECT count(*) FROM articles) AS articles,
       (SELECT count(*) FROM comments) AS comments;
