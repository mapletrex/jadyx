# SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Local file servers of very different speeds for mods-http.exe, like GameBanana's."""
import hashlib, http.server, pathlib, random, subprocess, sys, tempfile, threading, time

payload = random.Random(1).randbytes(24_000_003)
md5 = hashlib.md5(payload).hexdigest()
requests = []
connections = []


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def setup(self):
        super().setup()
        connections.append(self.server.name)

    def do_GET(self):
        kind, speed = self.server.kind, self.server.speed
        requests.append((self.server.name, self.headers.get("Range")))
        if self.path == "/dl":  # The site's own address: sends to one server.
            self.send_response(302)
            self.send_header("Location", self.server.sends_to)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if kind in ("404", "429"):
            self.send_response(int(kind))
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        if kind == "hang":
            time.sleep(60)
            return
        wanted = self.headers.get("Range")
        first, last = 0, len(payload) - 1
        if wanted and kind != "whole":
            a, b = wanted[6:].split("-")
            first, last = int(a), int(b) if b else last
            self.send_response(206)
            self.send_header("Content-Range", f"bytes {first}-{last}/{len(payload)}")
        else:
            self.send_response(200)
        self.send_header("Content-Length", str(last - first + 1))
        self.end_headers()
        body = payload if kind != "corrupt" else bytes(len(payload))
        at, step = first, max(1024, int(speed * 1024 * 0.05))
        try:
            while at <= last:
                if kind == "drop" and at - first > 300_000:
                    self.close_connection = True
                    return
                if kind == "stall" and at - first > 300_000:
                    time.sleep(30)
                part = body[at : min(last + 1, at + step)]
                self.wfile.write(part)
                at += len(part)
                time.sleep(len(part) / 1024 / speed)
        except (BrokenPipeError, ConnectionResetError, ConnectionAbortedError):
            self.close_connection = True


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, name, kind="ok", speed=20000):
        super().__init__(("127.0.0.1", 0), Handler)
        self.name, self.kind, self.speed, self.sends_to = name, kind, speed, ""
        self.url = f"http://127.0.0.1:{self.server_port}/mods/file.zip"
        threading.Thread(target=self.serve_forever, daemon=True).start()

    def handle_error(self, request, client_address):
        pass


def run(name, servers, expected="done", have=0, stop=0, digest=md5, longest=60):
    """The site sends to servers[0]; the file must end complete, or as a good beginning."""
    servers = [Server(f"s{i}", *s) for i, s in enumerate(servers)]
    site = Server("site")
    site.sends_to = servers[0].url
    requests.clear()
    connections.clear()
    with tempfile.TemporaryDirectory() as folder:
        part = pathlib.Path(folder) / "file.part"
        if have:
            part.write_bytes(payload[:have])
        start = time.monotonic()
        command = [sys.argv[1], "local", str(part), digest, str(len(payload)), expected, str(stop),
                   f"http://127.0.0.1:{site.server_port}/dl"] + [s.url for s in servers]
        result = subprocess.run(command, capture_output=True, text=True, timeout=longest + 60)
        took = time.monotonic() - start
        print(f"{name}: {result.stdout.strip()} {result.stderr.strip()}", flush=True)
        assert result.returncode == 0, name
        assert took < longest, f"{name} took {took:.0f} s"
        data = part.read_bytes() if part.exists() else b""
        if expected == "done":
            assert data == payload, name
        else:
            assert payload.startswith(data), name
        if expected == "checksum":
            assert not part.exists(), name
        assert len(data) >= have or expected == "checksum", name
    for server in servers + [site]:
        server.shutdown()
        server.server_close()


slow, fast = ("ok", 150), ("ok", 12000)
run("a slow server first", [slow, slow, fast, ("ok", 100)], longest=30)  # Alone: 160 s.
run("the same, already fast", [fast, fast])
run("one server: its connections are reused", [("ok", 1500)], longest=30)
asked, opened = [[x if isinstance(x, str) else x[0] for x in xs].count("s0") for xs in (requests, connections)]
print(f"  {asked} requests over {opened} connections", flush=True)
assert opened < asked, "a connection that is still open is used again"
run("resumes", [slow, fast], have=9_999_999)
assert not any(r and r.startswith("bytes=0-") for name, r in requests), "nothing is asked for twice"
run("one drops, one stalls, one lacks it", [("stall", 5000), ("drop", 5000), ("404",), fast], longest=45)
run("the one the site picked does not answer", [("hang",), ("ok", 4000), ("ok", 4000)], longest=12)
run("it gives no ranges, another does", [("whole",), fast])
run("no ranges at all: one connection does it", [("whole",)], expected="unavailable")
run("asked for fewer requests, one connection goes on", [("ok", 6000), ("429",)], longest=60, expected="done")
run("nobody has it", [("404",), ("404",)], expected="unavailable")
run("a wrong file is deleted", [("corrupt",)], expected="checksum")
run("stops at once", [slow, slow], expected="cancelled", stop=1500, longest=10)
print("mods-http: PASS")
