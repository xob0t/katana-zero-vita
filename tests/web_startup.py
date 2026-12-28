"""Smoke-test the staged site with no external network or game files. See docs/BUILDING.md."""
import argparse
from pathlib import Path

from playwright.sync_api import expect, sync_playwright

SITE = "https://example.test/katana-zero-vita/"
APK = {"name": "invalid.apk", "mimeType": "application/octet-stream", "buffer": b"bad apk"}


def check(page, root):
    # Intercept the worker's requests too. A CDN dependency must not be able to pass this test.
    def serve(route):
        url = route.request.url
        if not url.startswith(SITE):
            return route.abort()
        path = root / url.removeprefix(SITE)
        if not path.is_file():
            return route.fulfill(status=404)
        mime = {".js": "text/javascript", ".mjs": "text/javascript", ".wasm": "application/wasm"}
        route.fulfill(path=path, content_type=mime.get(path.suffix))

    page.context.route("**/*", serve)
    page.context.route("**/pyodide.mjs", lambda route: route.abort(), times=1)
    page.goto(SITE + "web/index.html")
    page.set_input_files("#file", APK)
    expect(page.locator("#status")).to_contain_text("Could not start the builder")
    expect(page.locator("#log-box")).to_be_visible()
    expect(page.locator("#log")).to_contain_text("pyodide.mjs")

    # Retrying the same file without a reload must now reach Python's APK validation.
    page.set_input_files("#file", APK)
    expect(page.locator("#status")).to_have_text("This file is not an APK.", timeout=60000)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path, help="Staged site root containing web/, scripts/ and livearea/")
    parser.add_argument("--channel", help="Use an installed browser, e.g. msedge or chrome")
    args = parser.parse_args()
    with sync_playwright() as playwright:
        browser = playwright.chromium.launch(channel=args.channel)
        check(browser.new_page(), args.root.resolve())
        browser.close()
