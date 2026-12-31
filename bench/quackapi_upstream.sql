-- Routes that call another service (upstream.py) and wait for it. They match fastapi_upstream.py one for one.
-- quackapi_get and quackapi_post keep their connections, and the calls of one query run at the same time.

CREATE ROUTE ready GET '/ready' ENVELOPE object AS SELECT true AS ready;

CREATE ROUTE fanout GET '/fanout' ENVELOPE object
  PARAM n INTEGER DEFAULT 10 GE 1 LE 64
  PARAM ms INTEGER DEFAULT 50 GE 0 LE 30000
  AS WITH answers AS (
         SELECT quackapi_get(concat('http://127.0.0.1:9790/slow?ms=', $ms, '&id=', i)) AS answer FROM range($n) AS r(i)
     )
     SELECT CASE WHEN bool_and(answer.status IS NOT DISTINCT FROM 200) THEN count(answer) ELSE quackapi_error(502, 'The other service failed') END AS n,
            sum((answer.body->>'id')::INTEGER)::BIGINT AS sum_ids
     FROM answers;

CREATE ROUTE ask POST '/llm/ask' ENVELOPE object
  PARAM model VARCHAR MIN_LENGTH 1 MAX_LENGTH 100
  PARAM prompt VARCHAR MIN_LENGTH 1 MAX_LENGTH 10000
  PARAM num_predict INTEGER DEFAULT 16 GE 1 LE 1000
  AS WITH called AS (
         SELECT quackapi_post('http://127.0.0.1:9790/api/generate',
                              {model: $model, prompt: $prompt, stream: false, options: {num_predict: $num_predict}}::JSON::VARCHAR) AS answer
     )
     SELECT CASE WHEN answer.status IS NOT DISTINCT FROM 200 THEN answer.body->>'response' ELSE quackapi_error(502, 'The other service failed') END AS response,
            (answer.body->>'eval_count')::INTEGER AS out_tokens
     FROM called;

CREATE ROUTE embed POST '/llm/embed' ENVELOPE object
  PARAM model VARCHAR MIN_LENGTH 1 MAX_LENGTH 100
  PARAM prompt VARCHAR MIN_LENGTH 1 MAX_LENGTH 10000
  AS WITH called AS (
         SELECT quackapi_post('http://127.0.0.1:9790/api/embeddings', {model: $model, prompt: $prompt}::JSON::VARCHAR) AS answer
     )
     SELECT CASE WHEN answer.status IS NOT DISTINCT FROM 200 THEN json_array_length(answer.body, '$.embedding') ELSE quackapi_error(502, 'The other service failed') END AS dims
     FROM called;
