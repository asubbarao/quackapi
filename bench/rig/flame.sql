-- A flame graph of one saved profile, as a web page: width is CPU time per request, colour is the layer.
-- RUN_ID, BACKEND and TEST pick the profile. Needs tera and the runner's database, where profile_log.sql put the views.
COPY (
    WITH picked AS (                            -- sorting the stacks puts the parts of every box side by side
        SELECT *, sum(us_per_request) OVER (ORDER BY frames, stack_id) - us_per_request AS starts_at
        FROM profiled_stacks
        WHERE run_id = getenv('RUN_ID') AND backend = getenv('BACKEND') AND test = getenv('TEST') AND server = coalesce(nullif(getenv('SERVER'), ''), server)
    ), boxes AS (                               -- every start of a stack is one box
        SELECT frames[:depth] AS path, depth, min(starts_at) AS x, sum(us_per_request) AS width
        FROM picked CROSS JOIN UNNEST(range(1, len(frames) + 1)) AS d(depth) GROUP BY ALL
    ), steps AS (
        SELECT path, depth, x, width, UNNEST(path) AS frame, generate_subscripts(path, 1) AS step FROM boxes
    ), coloured AS (
        SELECT depth, x, width, path[-1] AS name, coalesce(arg_max(l.layer, step), 'other') AS layer
        FROM steps LEFT JOIN frame_layers l USING (frame) GROUP BY ALL
    ), page AS (
        SELECT any_value(concat_ws(' · ', getenv('BACKEND'), getenv('TEST'), getenv('RUN_ID'))) AS title,
               to_json(list({d: depth, x: round(x, 2), w: round(width, 2), n: name, l: layer} ORDER BY depth, x)) AS boxes
        FROM coloured WHERE width > 0.1
    )
    SELECT tera_render('flame.tera', {title: title, boxes: replace(boxes::VARCHAR, '<', '\u003c')}::JSON,
                       autoescape := false, template_path := 'templates/*.tera') AS html
    FROM page
) TO (concat(getenv('RIG_DIR'), '/flame-', getenv('BACKEND'), '-', replace(getenv('TEST'), ' ', '-'), '.html')) (FORMAT csv, HEADER false, QUOTE '', DELIMITER '\0', ESCAPE '');
