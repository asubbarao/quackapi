# HTML pages

A route whose only column is `html` answers a web page. The [`tera`](https://query.farm/products/extensions/tera/)
extension fills in templates, so that the HTML stays out of your SQL. It comes from
[Query.Farm's repository](install.md#extensions-that-quackapi-can-use), which you add once.

```sql
INSTALL tera FROM query_farm;
LOAD tera FROM query_farm;
LOAD quackapi;

CREATE ROUTE hello GET '/hello' HIDDEN AS
SELECT tera_render('<h1>Hello {{ name }}</h1>', json_object('name', $name)) AS html;
```

```sh
curl 'http://127.0.0.1:8000/hello?name=%3Cscript%3E'
# <h1>Hello &lt;script&gt;</h1>
```

**Never put a value into HTML with `||`.** `'<h1>Hello ' || $name || '</h1>'` would run that script in your visitor's
browser, and the same goes for text that comes out of a table. `tera` escapes every `{{ … }}`, unless you write
`{{ … | safe }}` or pass `autoescape := false`. In attributes, write the quotes: `value="{{ name }}"`. Escaping does not
make an address safe: check that one which a visitor typed starts with `https://` before you put it in `href`.

`HIDDEN` keeps pages out of the API description.

## Templates in files

```html
<!-- templates/base.html -->
<!doctype html>
<html lang="en">
<head><meta charset="utf-8"><title>{% block title %}Notes{% endblock title %}</title></head>
<body>{% block body %}{% endblock body %}</body>
</html>
```

```html
<!-- templates/notes.html -->
{% extends "base.html" %}
{% block body %}
<ul>{% for note in notes %}<li><b>{{ note.author }}</b> {{ note.words }}</li>{% endfor %}</ul>
<form method="post" action="/notes">
  <label>Your name <input name="author" required></label>
  <label>Note <input name="words" required maxlength="200"></label>
  <button>Add note</button>
</form>
{% endblock body %}
```

```sql
CREATE TABLE notes (id INTEGER PRIMARY KEY, author VARCHAR, words VARCHAR);
CREATE SEQUENCE note_ids;

CREATE MACRO page(name, context) AS tera_render(name, context, template_path := 'templates/*.html');

CREATE ROUTE notes_page GET '/notes' HIDDEN AS
SELECT page('notes.html', json_object('notes', (SELECT coalesce(list(n ORDER BY id), []) FROM notes n))) AS html;
```

`template_path` starts at the folder that the server was started in. Files are read at each request, so a change shows
at the next reload. Put CSS, scripts and pictures in a [folder of files](static-files.md).

## Forms

A form's fields are [parameters](request-bodies.md#form-urlencoded) like any others. Answer it with status 303 and a
`location`, so that reloading the next page does not send the form again:

```sql
CREATE ROUTE add_note POST '/notes' STATUS 303 HIDDEN
  PARAM author VARCHAR MIN_LENGTH 1
  PARAM words VARCHAR MIN_LENGTH 1 MAX_LENGTH 200
AS
INSERT INTO notes VALUES (nextval('note_ids'), $author, $words) RETURNING '/notes' AS location;
```

```sh
curl -i http://127.0.0.1:8000/notes -d 'author=ann' --data-urlencode 'words=<b>hi</b>'
# HTTP/1.1 303 See Other
# Location: /notes
```

A form that signs somebody in also sets a cookie: see [your own sessions](auth.md#your-own-sessions). For routes behind
such a cookie, quackapi refuses forms that another website sends.

## Errors as pages

Without these, a visitor sees JSON. Clients that do not ask for HTML still get it.

```html
<!-- templates/error.html -->
{% extends "base.html" %}
{% block body %}<h1>{% if status == 404 %}There is no such page{% else %}That did not work{% endif %}</h1>{% endblock body %}
```

```sql
CREATE ERROR HANDLER FOR ANY AS
SELECT page('error.html', json_object('status', $status, 'detail', $detail)) AS html
WHERE $accept LIKE '%text/html%';

-- Send a visitor who is not signed in to the sign-in page.
CREATE ERROR HANDLER FOR 401 AS
SELECT '' AS html, 303 AS response_status, {'Location': '/login'} AS response_headers
WHERE $accept LIKE '%text/html%';
```

More on these: [your own error pages](headers-cookies-redirects.md#your-own-error-pages).
