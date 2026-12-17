from playwright.sync_api import sync_playwright
import threading, os, http.server, functools


class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, format, *args):
        pass


srv = http.server.ThreadingHTTPServer(
    ("127.0.0.1", 0),
    functools.partial(Quiet, directory=os.environ.get("WEB_DIR", "web-dist")),
)
threading.Thread(target=srv.serve_forever, daemon=True).start()
w = sync_playwright().start()
b = w.chromium.launch(
    executable_path=os.environ.get("CHROME", "/usr/bin/google-chrome")
)
p = b.new_page(viewport={"width": 1360, "height": 900})
errors = []
p.on("pageerror", lambda e: errors.append(str(e)))
p.on("console", lambda msg: errors.append(msg.text) if msg.type == "error" else None)
p.goto(os.getenv("DEMO_URL", f"http://127.0.0.1:{srv.server_port}/"))
p.wait_for_function('typeof ready!=="undefined" && ready')
ev = p.evaluate
p.wait_for_timeout(2000)


def verify(count, mute):
    p.wait_for_function(
        f'lastStats && lastStats.txFrames==={count} && !document.getElementById("sendA").disabled && lastStats.stateJson["mute.pager"]==={mute}',
        timeout=6500,
    )
    print(
        p.inner_text("#receipt"),
        ev("[lastStats.ready,lastStats.pending,lastStats.drops]"),
        flush=True,
    )
    assert ev("!lastStats.drops")


verify(0, 0)
p.click("#sendA")
verify(1, 1)
p.click("#sendA")
verify(2, 0)
p.keyboard.press("z", delay=160)
verify(3, 1)
p.click("#restart")
p.wait_for_timeout(1100)
verify(3, 0)
p.click("#resetBtn")
p.wait_for_timeout(1700)
verify(0, 0)
p.keyboard.down("ArrowDown")
assert ev("padMask!==0")
p.focus("#editor")
p.keyboard.up("ArrowDown")
assert ev("padMask===0")
p.fill("#editor", "")
p.locator("#editor").press_sequentially("xZ")
assert p.input_value("#editor") == "xZ"
for width in [320, 390, 768, 1024, 1360]:
    p.set_viewport_size({"width": width, "height": 800})
    assert ev("document.documentElement.scrollWidth") <= width
    print("No horizontal overflow", width)
assert not errors, errors
print("PASS: no console errors or page exceptions")
b.close()
w.stop()