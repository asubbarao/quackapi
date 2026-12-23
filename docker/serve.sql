-- Runs after app.sql in the container, and serves its routes until the container is stopped.
--
-- If app.sql already served with `block := true`, the container is being stopped by now: do nothing. Starting a
-- server registers /healthz, and that stays after the server has stopped.

SET VARIABLE quackapi_next = (
  SELECT CASE
    WHEN EXISTS (FROM quackapi_servers()) THEN $$
      SELECT error('app.sql starts a server but does not wait for it. Remove its quackapi_serve line and the container serves port 8000 itself, or add: host := ''0.0.0.0'', block := true')
    $$
    WHEN EXISTS (FROM quackapi_routes() WHERE pattern = '/healthz') THEN $$
      SELECT 'stopped' AS server
    $$
    -- 'httplib' is the built-in client for calls to other services. The default downloads one at every start.
    ELSE $$
      FROM quackapi_serve(8000, host := '0.0.0.0', http_client := 'httplib', block := true)
    $$
  END
);
FROM query(getvariable('quackapi_next'));
