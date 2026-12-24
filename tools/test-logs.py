"""Logs that are long or grow while they are shown: every byte once, characters cut in half, trimmed front, scrolled up, rotated, replaced.
usage: test-logs.py <Pluto.exe> <new work folder> [--only name,..]"""
import argparse, concurrent.futures, os, re, subprocess, sys, threading, time, zlib
from pathlib import Path

ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path); ap.add_argument("--only", default="")
a = ap.parse_args(); exe = a.exe.resolve(strict=True); work = a.work.resolve(); work.mkdir(parents=True)
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
lock, failed = threading.Lock(), []

def checksum(text): return "%08x" % zlib.crc32(text.encode("utf-16-le", "surrogatepass"))

class Run:
    """Pluto with a script; at each "log: N" change[N] runs."""
    def __init__(self, name, file, data, script, changes=()):
        self.dir = work / name; self.dir.mkdir(); self.path = self.dir / file; self.path.write_bytes(data); self.err = None
        env = {**os.environ, "PLUTO_TEST_LIVE": "1", "PLUTO_TEST_DUMP_INFO": "1"}
        q = subprocess.Popen([str(exe), "--snap", str(self.path), str(self.dir / "end.png"), "--log", "--script", script], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env)
        kill = threading.Timer(55, q.kill); kill.start(); lines = []
        for raw in q.stdout:
            s = raw.decode("utf-8", "replace").rstrip("\r\n"); lines.append(s)
            if m := re.match(r"  log: (\d+)", s):
                try: changes[int(m[1])](self.path)
                except Exception as e: self.err = e
        q.wait(); kill.cancel()
        self.text = "\n".join(lines); self.code = q.returncode; self.loads = self.text.count("live: reloaded")
        keys = ("begin", "end", "size", "lines", "before", "entries", "sum", "follow", "rows", "words", "chars", "cur", "found")
        self.v = [dict(zip(keys, [int(x) if k != "sum" else x for k, x in zip(keys, m.groups()[:13])]), topn=int(m[14]), top=m[15], lastn=int(m[16]), last=m[17]) for m in re.finditer(
            r"text part (\d+) (\d+) of (\d+) lines (\d+) before (-?\d+) entries (\d+) sum (\w+) follow (\d) stats (\d+) (\d+) (\d+) find (-?\d+) of (\d+)\ntext top (-?\d+) (.*)\ntext end (-?\d+) (.*)", self.text)]
        self.data = self.path.read_bytes() if self.path.exists() else b""

def check(name, r, **tests):
    bad = [k for k, ok in tests.items() if not (ok() if callable(ok) else ok)]
    if r.code: bad.append(f"exit {r.code}")
    if r.err: bad.append(f"the change failed: {r.err}")
    with lock:
        if bad: failed.append(name)
        print("FAIL" if bad else "ok  ", name, *([bad, "loads", r.loads, *(f"\n    {v}" for v in r.v), "\n" + "\n".join(l[:200] for l in r.text.splitlines() if "live" in l or "ready" in l)] if bad else []), flush=True)

def add(p, data):
    with open(p, "ab") as f: f.write(data)
def slowly(pieces, pause):
    def go(p):
        def work():
            with open(p, "ab", buffering=0) as f:
                for x in pieces: f.write(x); time.sleep(pause)
        threading.Thread(target=work).start()
    return go
line = lambda i: f"2026-12-23 10:00:00 INFO request {i:08} took {i % 97} ms, ok ✓\n".encode()
MB = 1 << 20
END = "key:end;wait:500;"

def whole(v, data, enc="utf-8"):   # what is shown is what the file says there
    t = data[v["begin"]:v["end"]].decode(enc)
    return checksum(t) == v["sum"]

def grows():
    parts = [line(i) for i in range(300, 340)]
    r = Run("grows", "server.log", b"".join(map(line, range(300))), END + "view;log:0;wait:5500;view;info", [slowly(parts, .1)])
    v = r.v[-1]
    check("new lines appear and stay in view", r, same=whole(v, r.data), all=v["end"] == len(r.data) and v["lines"] == 340, last="00000339" in v["last"] and v["lastn"] == 340, follow=v["follow"] == 1, read_once=r.loads == 0, counted=v["rows"] == 340 and v["words"] == 340 * 10)

def away():
    r = Run("away", "server.log", b"".join(map(line, range(3000))), "key:pgdn;wait:500;key:pgdn;wait:700;view;log:0;wait:3000;view;" + END + "view", [slowly([line(i) for i in range(3000, 3010)], .1)])
    v = r.v
    check("scrolled up: nothing moves", r, still=v[0]["top"] == v[1]["top"] and v[0]["topn"] > 5, new=v[1]["lines"] == 3010, follow=v[1]["follow"] == 0 and v[2]["follow"] == 1, end="00003009" in v[2]["last"])

def halves():
    text = "größer 日本語 😀 ende\n".encode() * 40
    r = Run("halves", "words.log", "añadir\n".encode() * 60, END + "log:0;wait:11000;view", [slowly([text[i:i + 7] for i in range(0, 270, 7)], .13)])
    check("characters cut in half between two writes", r, same=whole(r.v[-1], r.data), once=r.loads == 0, all=r.v[-1]["end"] == len(r.data))

def wide():
    enc = lambda s: s.encode("utf-16-le")
    more = enc("".join(f"Zeile {i} 日本 😀\r\n" for i in range(40)))
    r = Run("wide", "setup.log", b"\xff\xfe" + enc("start\r\n" * 50), END + "log:0;wait:6000;view", [slowly([more[i:i + 37] for i in range(0, len(more), 37)], .08)])
    v = r.v[-1]
    check("UTF-16 in odd pieces, CR and LF apart", r, same=checksum(r.data[2:].decode("utf-16-le")) == v["sum"], lines=v["lines"] == 90, once=r.loads == 0)

def long():
    n = 12 * MB // len(line(0)); data = b"".join(map(line, range(n)))
    r = Run("long", "big.log", data, "wait:900;view;key:pgup;wait:500;view;key:home;wait:900;view;key:pgdn;wait:500;view;key:end;wait:900;view")
    v = r.v; w = [whole(x, r.data) for x in v]
    check("a long log opens at its end, Home goes to its beginning", r, same=all(w), end=v[0]["end"] == len(data) and v[0]["lastn"] == n and v[0]["begin"] > 0, numbers=v[0]["before"] == data[:v[0]["begin"]].count(b"\n"),
          home=v[2]["begin"] == 0 and v[2]["topn"] == 1, back=v[4]["end"] == len(data) and v[4]["lastn"] == n)

def parts():
    n = 20 * MB // len(line(0)); data = b"".join(map(line, range(n)))
    r = Run("parts", "big.sql", data, "wait:500;view;" + "menu:After this;rclick:300,300;wait:1100;view;" * 2 + "menu:Before this;rclick:300,300;wait:1100;view;" * 2)
    v = r.v
    check("every part begins where the one before it ends", r, five=len(v) == 5, same=all(whole(x, r.data) for x in v), first=v[0]["begin"] == 0, chain=v[1]["begin"] == v[0]["end"] and v[2]["begin"] == v[1]["end"], last=v[2]["end"] == len(data),
          back=v[3]["end"] == v[2]["begin"] and v[4]["begin"] == 0, numbers=all(x["before"] == data[:x["begin"]].count(b"\n") for x in v), whole_lines=all(data[x["end"] - 1:x["end"]] == b"\n" for x in v))

def trimmed():
    n = 7 * MB // len(line(0)); chunk = b"".join(line(i) for i in range(n, n + 2 * MB // len(line(0))))
    r = Run("trimmed", "busy.log", b"".join(map(line, range(n))), "wait:600;" + END + "view;log:0;wait:8000;view", [slowly([chunk] * 5, .9)])
    v = r.v[-1]
    check("a log that grows by 10 MB keeps its last part", r, same=whole(v, r.data), end=v["end"] == len(r.data), trimmed=v["begin"] > 0 and v["end"] - v["begin"] < 13 * MB, numbers=v["before"] == r.data[:v["begin"]].count(b"\n"), counted=v["rows"] == v["lines"], once=r.loads == 0, follow=v["follow"] == 1)

def burst():
    r = Run("burst", "busy.log", b"".join(map(line, range(5000))), END + "log:0;wait:3500;view", [lambda p: add(p, b"".join(line(i) for i in range(5000, 5000 + 12 * MB // len(line(0)))))])
    v = r.v[-1]
    check("more at once than fits: straight to the end", r, same=whole(v, r.data), end=v["end"] == len(r.data), begin=v["begin"] > 0, numbers=v["before"] == r.data[:v["begin"]].count(b"\n"))

def rotated():
    def turn(p): p.rename(p.with_suffix(".log.1")); p.write_bytes(b"".join(map(line, range(9000, 9020))))
    r = Run("rotated", "server.log", b"".join(map(line, range(500))), END + "log:0;wait:3500;log:1;wait:2500;view", [turn, lambda p: add(p, line(9020))])
    v = r.v[-1]
    check("rotated: the new file is shown and followed", r, same=whole(v, r.data), lines=v["lines"] == 21, one=r.loads == 1)

def larger():
    def turn(p): q = p.with_name("n"); q.write_bytes(b"".join(map(line, range(7000, 8000)))); os.replace(q, p)
    r = Run("larger", "server.log", b"".join(map(line, range(500))), END + "log:0;wait:3500;view", [turn])
    check("replaced by a longer file: read from the beginning", r, same=whole(r.v[-1], r.data), lines=r.v[-1]["lines"] == 1000 and r.v[-1]["begin"] == 0, one=r.loads == 1)

def emptied():
    def turn(p): p.write_bytes(b"")
    r = Run("emptied", "server.log", b"".join(map(line, range(500))), END + "log:0;wait:5500;log:1;wait:3500;view", [turn, lambda p: add(p, line(1) + line(2))])
    check("emptied, then written again", r, same=whole(r.v[-1], r.data), lines=r.v[-1]["lines"] == 2)

def gone():
    r = Run("gone", "server.log", b"".join(map(line, range(500))), END + "log:0;wait:2500;view", [lambda p: p.unlink()])
    check("deleted: the words stay, and the file isn't held", r, stays=r.v[-1]["lines"] == 500, none=r.loads == 0)

def encoding():
    r = Run("encoding", "server.log", b"plain\n" * 100, END + "log:0;wait:3500;view", [lambda p: add(p, "Größe\n".encode("cp1252") * 5)])
    check("another encoding from here on", r, same=whole(r.v[-1], r.data, "cp1252"), one=r.loads == 1)

def longline():
    r = Run("longline", "one.log", b"a" * 9000, END + "log:0;wait:4500;view", [slowly([b"b" * 3000] * 5 + [b"\nnext"], .5)])
    v = r.v[-1]
    check("a line that never ends", r, same=whole(v, r.data), lines=v["lines"] == 2 and v["entries"] == 3, once=r.loads == 0)

def find():
    r = Run("find", "server.log", b"".join(map(line, range(400))), "ckey:f;type:00000399;wait:600;log:0;wait:2500;view", [slowly([b"again 00000399 here\n"] * 3, .1)])
    v = r.v[-1]
    check("an open search finds the new lines, too", r, found=v["found"] == 4 and v["cur"] == 0, once=r.loads == 0)

def notlog():
    r = Run("notlog", "code.py", b"x = 1\n" * 300, END + "log:0;wait:3000;view;menu:Follow new lines;rclick:300,300;wait:400;log:0;wait:2500;view", [lambda p: add(p, b"y = 2\n" * 100)])
    check("other text follows only when asked to", r, kept=r.v[-2]["follow"] == 0 and r.v[-2]["lines"] == 400, asked=r.v[-1]["lines"] == 500 and r.v[-1]["follow"] == 1 and r.v[-1]["last"] == "y = 2", one=r.loads == 1)

jobs = {f.__name__: f for f in (grows, away, halves, wide, long, parts, trimmed, burst, rotated, larger, emptied, gone, encoding, longline, find, notlog)}
if a.only: jobs = {k: v for k, v in jobs.items() if k in a.only.split(",")}
with concurrent.futures.ThreadPoolExecutor(5) as ex:
    for k, f in {k: ex.submit(v) for k, v in jobs.items()}.items():
        try: f.result()
        except Exception as e: failed.append(k); print("FAIL", k, repr(e), flush=True)
print(f"{len(jobs) - len(failed)}/{len(jobs)} passed"); sys.exit(len(failed))
