-- The LLM gateway of quackapi_upstream.sql, keeping every answer word for word: the row is in the file before the client gets its answer.
-- They match fastapi_upstream.py with LOG_DB.
CREATE TABLE IF NOT EXISTS bench.llm_calls (api VARCHAR, model VARCHAR, prompt VARCHAR, answer VARCHAR);

CREATE ROUTE ready GET '/ready' ENVELOPE object AS SELECT true AS ready;

CREATE ROUTE ask POST '/llm/ask' ENVELOPE object
  PARAM model VARCHAR MIN_LENGTH 1 MAX_LENGTH 100
  PARAM prompt VARCHAR MIN_LENGTH 1 MAX_LENGTH 10000
  PARAM num_predict INTEGER DEFAULT 16 GE 1 LE 1000
  AS INSERT INTO bench.llm_calls
     SELECT 'generate', $model, $prompt, CASE WHEN called.status IS NOT DISTINCT FROM 200 THEN called.body ELSE quackapi_error(502, 'The other service failed') END
     FROM (SELECT quackapi_post('http://127.0.0.1:9790/api/generate',
                                {model: $model, prompt: $prompt, stream: false, options: {num_predict: $num_predict}}::JSON::VARCHAR) AS called)
     RETURNING answer->>'response' AS response, (answer->>'eval_count')::INTEGER AS out_tokens;

CREATE ROUTE embed POST '/llm/embed' ENVELOPE object
  PARAM model VARCHAR MIN_LENGTH 1 MAX_LENGTH 100
  PARAM prompt VARCHAR MIN_LENGTH 1 MAX_LENGTH 10000
  AS INSERT INTO bench.llm_calls
     SELECT 'embeddings', $model, $prompt, CASE WHEN called.status IS NOT DISTINCT FROM 200 THEN called.body ELSE quackapi_error(502, 'The other service failed') END
     FROM (SELECT quackapi_post('http://127.0.0.1:9790/api/embeddings', {model: $model, prompt: $prompt}::JSON::VARCHAR) AS called)
     RETURNING json_array_length(answer, '$.embedding') AS dims;

-- Not measured: empties the log before each load, and counts it for the test that reads back what was logged.
CREATE ROUTE clear_log DELETE '/llm/log' ENVELOPE object AS DELETE FROM bench.llm_calls;
CREATE ROUTE count_log GET '/llm/log' ENVELOPE object AS
  SELECT count(answer) AS calls, count(DISTINCT prompt) AS prompts, coalesce(sum(length(answer)), 0)::BIGINT AS characters FROM bench.llm_calls;
