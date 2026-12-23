"""Use the admin page in Chrome: sign in, read a hostile request, cancel a running one, sign out.

Usage: uv run --with playwright==1.56.0 python test/python/test_admin_page_browser.py DUCKDB_BINARY QUACKAPI_EXTENSION [CHROME]

CHROME is the browser to run; without it, the installed Google Chrome. The page's own policy is in force, so a script
that broke it would show nothing here.
"""

import sys
from pathlib import Path

from playwright.sync_api import expect, sync_playwright

sys.path.insert(0, str(Path(__file__).parent))
from test_admin_page import HOSTILE, KEY, PORT, call
from test_live_requests import SLOW, Request, Shell, check

ADDRESS = f"http://127.0.0.1:{PORT}/quackapi/admin"
MARKUP = "<img src=x onerror=alert(1)>"


def use_page(page, slow):
    problems = []
    page.on("pageerror", lambda error: problems.append(f"error: {error}"))
    page.on("dialog", lambda dialog: (problems.append("a dialog opened"), dialog.dismiss()))
    page.on("console", lambda line: "Content Security Policy" in line.text and problems.append(line.text))
    page.on("request", lambda request: request.url.startswith(ADDRESS) or problems.append(f"loaded {request.url}"))

    page.goto(ADDRESS)
    credential = page.get_by_label("API key or token")
    credential.fill("wrong")
    page.get_by_role("button", name="Sign in").click()
    expect(page.get_by_text("That key or token was not accepted.")).to_be_visible()
    expect(page.locator("#page")).to_be_hidden()

    credential.fill(KEY)
    page.get_by_role("button", name="Sign in").click()
    expect(page.get_by_role("heading", name="of 4 workers busy")).to_be_visible()
    check(credential.input_value() == "", "The credential stays in the field")

    # Names, SQL, paths and request IDs that are markup are shown as text.
    for box in ["#routes", "#requests"]:
        expect(page.locator(box)).to_contain_text(MARKUP)
    page.locator("#requests").get_by_role("button", name=MARKUP).first.click()
    expect(page.locator("#requests")).to_contain_text("<b>id</b>")
    expect(page.locator("#requests .stages")).to_contain_text("Finding the route")
    check(page.locator("#page img, #page b").count() == 0, "Text became markup")

    running = page.locator("#running tbody", has_text="GET /slow")
    running.get_by_role("button", name="Cancel GET /slow").click()
    expect(running).to_contain_text("Cancel this?")
    check(slow.is_alive(), "One click cancelled the request")
    running.get_by_role("button", name="Cancel GET /slow").click()
    check(slow.answer()[0] == 503, "The request was not cancelled")
    expect(page.get_by_text("No request is running.")).to_be_visible()

    page.get_by_role("button", name="Errors only").click()
    expect(page.locator("#requests")).to_contain_text("503")
    for width in [1280, 390]:
        page.set_viewport_size({"width": width, "height": 844})
        extra = page.evaluate("document.documentElement.scrollWidth - innerWidth")
        check(extra <= 0, f"At {width} pixels the page scrolls sideways by {extra}")

    page.get_by_role("button", name="Sign out").click()
    expect(credential).to_be_visible()
    page.reload()
    expect(credential).to_be_visible()
    stored = page.evaluate("[localStorage.length, sessionStorage.length, document.cookie]")
    check(stored == [0, 0, ""], f"The page stored something: {stored}")
    check(not problems, f"Problems in the browser: {problems}")


def main():
    if len(sys.argv) not in (3, 4):
        raise SystemExit(__doc__)
    extension = str(Path(sys.argv[2]).resolve()).replace("'", "''")
    browser = {"executable_path": sys.argv[3]} if len(sys.argv) == 4 else {"channel": "chrome"}
    shell = Shell(str(Path(sys.argv[1]).resolve()))
    try:
        shell.query(f"LOAD '{extension}'")
        shell.query("CREATE AUTH admins AS API_KEY")
        shell.query(f"FROM quackapi_add_api_key('admins', '{KEY}', 'alice', scopes := ['admin'])")
        shell.query(f"CREATE ROUTE slow GET '/slow' AS {SLOW}")
        shell.query(f"CREATE ROUTE markup GET '/markup/{MARKUP}' AS SELECT '</script>{MARKUP}' AS text")
        shell.query(
            f"SELECT * FROM quackapi_serve({PORT}, access_log := false, worker_threads := 4, admin_auth := 'admins', "
            "admin_claim := 'scope=admin')"
        )
        check(shell.query(f"FROM quackapi_wait({PORT}, 10000)")[0]["ready"], "The server did not become ready")
        call("GET", HOSTILE, {"X-Request-ID": "<b>id</b>"})
        slow = Request("/slow", "slow-1")
        with sync_playwright() as playwright:
            use_page(playwright.chromium.launch(**browser).new_page(), slow)
    finally:
        shell.process.kill()
    print("Passed: signing in, showing hostile text, cancelling, and signing out in a browser")


if __name__ == "__main__":
    main()
