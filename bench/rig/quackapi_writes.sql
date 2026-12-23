-- Postgres track only: many processes cannot write one DuckDB file, so there is no matching FastAPI setup.
CREATE ROUTE write POST '/writes' STATUS 201 ENVELOPE object
  PARAM id BIGINT
  PARAM note VARCHAR MIN_LENGTH 1 MAX_LENGTH 64
  AS SELECT * FROM postgres_query('bench', 'INSERT INTO writes (id, note) VALUES ($1, $2) RETURNING id',
                                  params := row($id::BIGINT, $note::VARCHAR), use_transaction := false);
