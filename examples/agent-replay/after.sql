-- After the change: ask the same things again and fill `agent_replay`, one row for each different call.

FROM quackapi_record();
CREATE OR REPLACE TABLE answers_after AS
FROM ask_agent_calls('agent_calls', coalesce(getvariable('agent_headers'), MAP {}::MAP(VARCHAR, VARCHAR)));
FROM quackapi_record_stop();

-- The requests the agent's calls turn into now, each with the answer of before: quackapi_replay() then says what differs.
CREATE OR REPLACE TABLE recorded_after AS
SELECT now.* REPLACE (was.status AS status, was.answer_type AS answer_type, was.answer AS answer,
                      was.answer_sha256 AS answer_sha256, was.location AS location)
FROM quackapi_recorded() now JOIN recorded_before was USING (request_id);

CREATE OR REPLACE TABLE agent_replay AS
WITH compared_answers AS (
    SELECT now.tool, now.arguments, now.times_asked, now.last_asked, now.not_sent, was.not_sent AS not_sent_before,
           replay.detail AS difference,
           CASE WHEN now.not_sent = 'there is no such tool' AND was.not_sent IS DISTINCT FROM now.not_sent THEN 'broken'
                WHEN coalesce(now.not_sent, was.not_sent) IS NOT NULL THEN 'skipped'
                WHEN was.answer = now.answer THEN 'same'
                WHEN now.refused AND NOT was.refused THEN 'broken'
                ELSE coalesce(replay.outcome, 'changed') END AS outcome,
           was.answer AS answer_before, now.answer AS answer_after
    FROM answers_after now
    JOIN answers_before was USING (question_id)
    LEFT JOIN recorded_after request ON request.request_id = now.question_id
    LEFT JOIN quackapi_replay('recorded_after') replay ON replay.id = request.id
)
SELECT tool, arguments, times_asked, last_asked, outcome,
       CASE WHEN outcome = 'same' THEN NULL
            WHEN outcome = 'broken' THEN coalesce(not_sent, answer_after)
            WHEN outcome = 'skipped' THEN coalesce(not_sent, not_sent_before, difference)
            ELSE coalesce(difference, answer_after) END AS detail,
       answer_before, answer_after
FROM compared_answers;
