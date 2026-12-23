-- Saves the page that rig.sql saves at the end of every run, for the newest run or the one named by RUN_ID: $RIG_DIR/dashboard.html.
-- Load after dashboard.sql.
WITH page_to_save AS (
    SELECT tera_render('save_page.tera', {wanted_run: coalesce(getenv('RUN_ID'), ''), rig_dir: getenv('RIG_DIR')}::JSON,
                       autoescape := false, template_path := 'templates/*.tera') AS executable_sql
), saved AS MATERIALIZED (
    SELECT array_agg(quackapi_selfdispatch(executable_sql)) AS receipts FROM page_to_save
)
SELECT receipt.status, coalesce(receipt.error, CASE WHEN receipt.status <> 200 THEN receipt.body END) AS error FROM saved CROSS JOIN UNNEST(receipts) AS u(receipt);
