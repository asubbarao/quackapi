-- The container's health check: fails unless the server answers on port 8000.
--
-- It asks for the container's own network name, not 127.0.0.1. A server that listens on 127.0.0.1 only cannot be
-- reached from outside the container, so it must not count as healthy.

LOAD quackapi;

SELECT CASE WHEN status = 200 THEN 'healthy' ELSE error(concat('no answer on port 8000: ', status, ' ', error)) END
FROM quackapi_get(concat('http://', getenv('HOSTNAME'), ':8000/healthz'));
