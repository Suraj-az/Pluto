"""Runs Pluto's real update code against a pretend GitHub on this PC that stalls, refuses, breaks off, starts over and lies.

    python tools/test-update.py [--live]

--live also asks the real GitHub (read only, nothing is installed). Needs MSVC. Nothing outside build/update-test is touched.
"""
import hashlib, http.server, json, os, re, secrets, shutil, socket, subprocess, sys, threading, time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "build" / "update-test"
P = 0xFFFFFFFF00000001000000000000000000000000FFFFFFFFFFFFFFFFFFFFFFFF
N = 0xFFFFFFFF00000000FFFFFFFFFFFFFFFFBCE6FAADA7179E84F3B9CAC2FC632551
G = (0x6B17D1F2E12C4247F8BCE6E563A440F277037D812DEB33A0F4A13945D898C296, 0x4FE342E2FE1A7F9B8EE7EB4A7C0F9E162BCE33576B315ECECBB6406837BF51F5)


def add(a, b):
    if a is None or b is None: return a or b
    if a[0] == b[0] and (a[1] + b[1]) % P == 0: return None
    m = (3 * a[0] * a[0] - 3) * pow(2 * a[1], -1, P) if a == b else (b[1] - a[1]) * pow(b[0] - a[0], -1, P)
    x = (m * m - a[0] - b[0]) % P
    return x, (m * (a[0] - x) - a[1]) % P


def mul(k, q):
    r = None
    while k:
        if k & 1: r = add(r, q)
        q, k = add(q, q), k >> 1
    return r


def sign(body, d):   # a throwaway key made for this run
    e, k = int(hashlib.sha256(body).hexdigest(), 16), secrets.randbelow(N - 1) + 1
    r = mul(k, G)[0] % N
    return "%064x%064x" % (r, pow(k, -1, N) * (e + r * d) % N)


SETUP = secrets.token_bytes(6 << 20)
KEY = secrets.randbelow(N - 1) + 1
PUBLIC = "%064x%064x" % mul(KEY, G)
BODY = b"pluto-update 1\nversion 9.8.7\nsize %d\nsha256 %s\n" % (len(SETUP), hashlib.sha256(SETUP).hexdigest().encode())
MANIFEST = BODY + b"signature " + sign(BODY, KEY).encode() + b"\n"


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True
    def handle_error(self, *a): pass


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *a): pass

    def do_GET(self):
        s, path = self.server, self.path
        s.seen.append(path + (" " + self.headers["Range"] if self.headers["Range"] else ""))
        s.agents.add(self.headers["User-Agent"])
        api = path.startswith("/api/")
        step = s.plan(self, path, len(s.seen)) if s.plan else None
        if step == "stall": time.sleep(40); return self.drop()
        if step == "reset": return self.drop()
        if isinstance(step, int): return self.send(b"no", step)
        if path in ("/api/latest", "/api/tags/v9.8.7"):
            names = [("PlutoSetup-9.8.7.exe.sig", 5), ("Pluto-Dependency-Sources.zip", 1), ("PlutoSetup-9.8.7.exe", 2), ("pluto-update.txt", 3)]
            return self.send(json.dumps({"url": s.base + "/api/77", "body": 'a "name":"pluto-update.txt" in the notes', "assets": [
                {"url": s.base + "/api/assets/%d" % i, "id": i, "name": n, "uploader": {"login": "x", "url": "y"}} for n, i in names]}, separators=(",", ":")).encode())
        if path in ("/releases/latest/download/pluto-update.txt", "/api/assets/3"):
            return self.send(MANIFEST if step != "forged" else MANIFEST.replace(b"9.8.7", b"9.8.8"))
        if path in ("/releases/download/v9.8.7/PlutoSetup-9.8.7.exe", "/api/assets/2"):
            self.send_response(302); self.send_header("Location", s.base + "/files/setup"); self.send_header("Content-Length", "0"); return self.end_headers()
        if path == "/files/setup": return self.send_setup(step)
        self.send(b"not found", 404)

    def send_setup(self, step):
        data, start, code = SETUP, 0, 200
        if step == "wrong": data = bytes([data[0] ^ 1]) + data[1:]
        m = re.match(r"bytes=(\d+)-$", self.headers["Range"] or "")
        if m and step != "norange" and step != ("cut", "norange"): start, code = int(m[1]), 206
        self.send_response(code)
        self.send_header("Content-Length", str(len(data) - start))
        if code == 206: self.send_header("Content-Range", "bytes %d-%d/%d" % (start, len(data) - 1, len(data)))
        self.end_headers()
        end = len(data)
        if isinstance(step, tuple): end = min(end, start + 1500000)
        self.wfile.write(data[start:end]); self.wfile.flush()
        if end != len(data): self.drop()

    def send(self, data, code=200):
        self.send_response(code); self.send_header("Content-Length", str(len(data))); self.end_headers(); self.wfile.write(data)

    def drop(self):
        try: self.connection.shutdown(socket.SHUT_RDWR)
        except OSError: pass
        self.close_connection = True


def build():
    OUT.mkdir(parents=True, exist_ok=True)
    src = ROOT / "src"
    files = [src / "core" / f for f in ("tools/update_test.cpp", "app_update.cpp", "fetch.cpp", "util.cpp")]
    args = "/nologo /std:c++20 /utf-8 /EHsc /O1 /MT /DUNICODE /D_UNICODE /DNOMINMAX /D_WIN32_WINNT=0x0A00 /D_CRT_SECURE_NO_WARNINGS /DPLUTO_UPDATE_TEST".split()
    args += ["/I%s" % src, "/Fo%s/" % OUT.as_posix(), "/Fe%s" % (OUT / "update_test.exe"), *map(str, files), "/link"]
    args += "user32.lib shell32.lib ole32.lib advapi32.lib shlwapi.lib gdi32.lib version.lib".split()
    script = "$ErrorActionPreference='Stop'; Set-Location '%s'; . .\\tools\\msvc-env.ps1; Initialize-PlutoMsvc | Out-Null; & cl %s; exit $LASTEXITCODE" % (
        ROOT, " ".join("'%s'" % a for a in args))
    r = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", script], capture_output=True, text=True, timeout=300)
    if r.returncode: sys.exit(r.stdout[-3000:] + r.stderr[-2000:])


def run(plan, *args, base=None, api=None, live=False, name="127.0.0.1"):
    s = Server(("127.0.0.1", 0), Handler)
    s.base, s.plan, s.seen, s.agents = "http://%s:%d" % (name, s.server_port), plan, [], set()
    threading.Thread(target=s.serve_forever, daemon=True).start()
    env = dict(os.environ) if live else dict(os.environ, PLUTO_UPDATE_BASE=base or s.base + "/releases", PLUTO_UPDATE_API=api or s.base + "/api", PLUTO_UPDATE_KEY=PUBLIC)
    p = subprocess.run([str(OUT / "update_test.exe"), *map(str, args)], env=env, capture_output=True, timeout=400)
    s.shutdown(); s.server_close()
    out = p.stdout.decode("utf8").splitlines()
    return p.returncode == 0, next((l for l in out if l.startswith(("ok", "error"))), "no answer"), s, float(out[-1].split()[0]) / 1000 if out else 0


def main():
    build()
    failed = 0
    copy = OUT / "setup.bin"

    def check(name, good, detail=""):
        nonlocal failed
        failed += not good
        print("PASS " if good else "FAIL ", name, "" if good else " <- " + str(detail), flush=True)

    def same(): return copy.exists() and copy.read_bytes() == SETUP
    def nth(kind, steps):                    # the first requests to one kind of address misbehave
        n = [0]
        def plan(h, path, i):
            if not kind(path): return None
            n[0] += 1
            return steps[n[0] - 1] if n[0] <= len(steps) else None
        return plan
    manifest = lambda p: p.endswith("/pluto-update.txt")
    files = lambda p: p == "/files/setup"
    github = lambda p: p.startswith("/releases/")
    everything = lambda p: True

    def case(title, plan, args, good, words=None, most=None, least=None, **kw):
        copy.unlink(missing_ok=True)
        ok, line, s, secs = run(plan, *args, **kw)
        right = ok == good and (len(args) < 2 or not good or same()) and (words is None or words in line) and (most is None or secs < most)
        right = right and s.agents <= {"Pluto"} and (least is None or len(s.seen) >= least)
        check("%s (%.1f s, %d requests)" % (title, secs, len(s.seen)), right, (line, s.seen))
        return s

    case("a normal check asks once", None, ["lookup"], True, "ok 9.8.7 %d" % len(SETUP), 3)
    case("wake defers DNS once and ignores stale timers", None, ["wake"], True, "ok 9.8.7", 4)
    case("manual check retries DNS immediately", None, ["manual-dns"], True, "ok 9.8.7", 5)
    case("a normal update", None, ["install", copy], True, None, 6)
    case("the first connection is cut", nth(manifest, ["reset"]), ["lookup"], True, None, 6)
    case("GitHub accepts and never answers, the retry works", nth(manifest, ["stall"]), ["lookup"], True, None, 16)
    case("github.com is silent, its API answers", nth(github, ["stall"] * 9), ["lookup"], True, None, 30)
    case("github.com is unreachable, the whole update comes through the API", None, ["install", copy], True, None, 40, base="http://127.0.0.1:9/releases")
    case("a name with a dead address first (localhost: nothing listens on ::1)", None, ["install", copy], True, None, 4, name="localhost")
    case("a server error, then fine", nth(manifest, [503, 502]), ["lookup"], True, None, 6)
    case("the download is cut three times and goes on", nth(files, [("cut",)] * 3), ["install", copy], True, None, 20)
    case("the server can't resume: it starts over", nth(files, [("cut",), "norange"]), ["install", copy], True, None, 20)
    case("the download breaks off again and again but moves on", nth(files, [("cut",)] * 9), ["install", copy], True, None, 30)
    case("one forged answer is ignored", nth(manifest, ["forged"]), ["lookup"], True, None, 6)
    case("only forged answers", nth(lambda p: manifest(p) or p == "/api/assets/3", ["forged"] * 9), ["lookup"], False, "signed by Pluto", 10)
    case("a different setup is never kept", nth(files, ["wrong"] * 9), ["install", copy], False, "expected")
    case("too many requests", nth(everything, [429] * 20), ["lookup"], False, "limiting", 10)
    case("GitHub is down", nth(everything, [503] * 20), ["lookup"], False, "error 503", 10)
    case("no release", nth(everything, [404] * 20), ["lookup"], False, "no published release", 10)
    case("nothing answers: the internet isn't blamed on a PC that is online", None, ["lookup"], False, "Your connection may be fine", 40, base="http://127.0.0.1:9/releases", api="http://127.0.0.1:9/api")
    copy.unlink(missing_ok=True)
    ok, line, s, secs = run(None, "cancel", copy)
    check("cancel stops at once and says nothing", not ok and line.strip() == "error" and secs < 4, line)
    temp = Path(os.environ["TEMP"]) / "Pluto" / "update"
    check("no download is left behind", not temp.exists() or not any(d.name.split("-")[0].isdigit() and any(d.glob("PlutoSetup-9.8.7.exe")) for d in temp.iterdir()))
    if "--live" in sys.argv:
        for i in range(3):
            ok, line, s, secs = run(None, "lookup", live=True)
            check("the real GitHub: %s (%.1f s)" % (line, secs), ok, line)
        ok, line, s, secs = run(None, "install", copy, live=True)
        check("the real setup downloads and matches its signature: %s (%.1f s)" % (line, secs), ok, line)
        env = dict(os.environ, PLUTO_UPDATE_BASE="https://127.0.0.1:9/releases")
        p = subprocess.run([str(OUT / "update_test.exe"), "install", str(copy)], env=env, capture_output=True, timeout=400).stdout.decode("utf8")
        check("the same with github.com blocked, through the API: " + " ".join(p.split()), "ok " in p, p)
    copy.unlink(missing_ok=True)
    print("%d failed" % failed)
    return failed != 0


if __name__ == "__main__":
    sys.exit(main())
