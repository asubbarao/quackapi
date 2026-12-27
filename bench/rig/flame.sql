-- A flame graph of one saved profile, as a web page: width is CPU time per request, colour is the layer.
-- RUN_ID, BACKEND and TEST pick the profile. Needs tera and the runner's database, where profile_log.sql put the views.
COPY (
    WITH page AS (
        SELECT any_value(concat_ws(' · ', backend, test, run_id)) AS title,
               to_json(list({d: depth, x: round(starts_us, 2), w: round(width_us, 2), n: frame, l: layer} ORDER BY depth, starts_us)) AS boxes
        FROM flame_boxes
        WHERE run_id = getenv('RUN_ID') AND backend = getenv('BACKEND') AND test = getenv('TEST') AND server = coalesce(nullif(getenv('SERVER'), ''), server)
    )
    SELECT tera_render('flame.tera', {title: title, boxes: replace(boxes::VARCHAR, '<', '\u003c')}::JSON,
                       autoescape := false, template_path := 'templates/*.tera') AS html
    FROM page
) TO (concat(getenv('RIG_DIR'), '/flame-', getenv('BACKEND'), '-', replace(getenv('TEST'), ' ', '-'), '.html')) (FORMAT csv, HEADER false, QUOTE '', DELIMITER '\0', ESCAPE '');
