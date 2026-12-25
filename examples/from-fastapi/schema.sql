-- The tables, in place of original/app/models.py. app.sql and migrate.sql read this file; it changes nothing when the
-- tables are there already.
--
-- What is different from the SQLAlchemy models:
--   * Tags are a list in the article. A list column replaces the tables tags and article_tags.
--   * No REFERENCES. Every id written below comes from a row that the same request just read, and DuckDB refuses
--     some updates of a row that others point to.
CREATE SEQUENCE IF NOT EXISTS user_ids;
CREATE SEQUENCE IF NOT EXISTS article_ids;
CREATE SEQUENCE IF NOT EXISTS comment_ids;

CREATE TABLE IF NOT EXISTS users (
  id            INTEGER PRIMARY KEY DEFAULT nextval('user_ids'),
  email         VARCHAR NOT NULL UNIQUE,
  username      VARCHAR NOT NULL UNIQUE,
  password_hash VARCHAR NOT NULL,
  bio           VARCHAR,
  image         VARCHAR
);

CREATE TABLE IF NOT EXISTS follows (
  follower_id INTEGER,
  followed_id INTEGER,
  PRIMARY KEY (follower_id, followed_id)
);

CREATE TABLE IF NOT EXISTS articles (
  id          INTEGER PRIMARY KEY DEFAULT nextval('article_ids'),
  slug        VARCHAR NOT NULL UNIQUE,
  title       VARCHAR NOT NULL,
  description VARCHAR NOT NULL,
  body        VARCHAR NOT NULL,
  tags        VARCHAR[] NOT NULL DEFAULT [],
  author_id   INTEGER NOT NULL,
  created_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
  updated_at  TIMESTAMPTZ NOT NULL DEFAULT now()
);

CREATE TABLE IF NOT EXISTS favorites (
  user_id    INTEGER,
  article_id INTEGER,
  PRIMARY KEY (user_id, article_id)
);

CREATE TABLE IF NOT EXISTS comments (
  id         INTEGER PRIMARY KEY DEFAULT nextval('comment_ids'),
  body       VARCHAR NOT NULL,
  article_id INTEGER NOT NULL,
  author_id  INTEGER NOT NULL,
  created_at TIMESTAMPTZ NOT NULL DEFAULT now(),
  updated_at TIMESTAMPTZ NOT NULL DEFAULT now()
);
