-- Saves the newest run's page, or the one named by RUN_ID, as one file that opens anywhere: $RIG_DIR/dashboard.html. Load after dashboard.sql.
-- The links that need a server are left out.
COPY (
    WITH picked AS (
        SELECT run_id FROM runs SEMI JOIN speeds_against_fastapi USING (run_id)
        WHERE run_id = coalesce(nullif(getenv('RUN_ID'), ''), run_id) QUALIFY row_number() OVER (ORDER BY started_at DESC) = 1
    )
    SELECT tera_render('page.tera', {title: 'Quackapi against FastAPI', nav: '', body: replace(body, '<div class="runs">', '<div class="runs" hidden>')}::JSON,
                       autoescape := false, template_path := 'templates/*.tera') AS html
    FROM dashboard_pages SEMI JOIN picked USING (run_id)
) TO (concat(getenv('RIG_DIR'), '/dashboard.html')) (FORMAT csv, HEADER false, QUOTE '', DELIMITER '\0', ESCAPE '');
