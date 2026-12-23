"""JSON as a tree, paths, and notebooks: compared with Python's own reader; damaged, deep and very large files; nothing runs or is fetched.
usage: test-json.py <Pluto.exe> <new work folder> [--only name,..]"""
import argparse, base64, concurrent.futures, http.server, json, os, random, re, struct, subprocess, sys, threading, time, zlib
from pathlib import Path

ap = argparse.ArgumentParser(); ap.add_argument("exe", type=Path); ap.add_argument("work", type=Path); ap.add_argument("--only", default="")
a = ap.parse_args(); exe = a.exe.resolve(strict=True); work = a.work.resolve(); work.mkdir(parents=True)
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
lock, failed = threading.Lock(), []

def run(name, data, script="wait:200", view="tree", limit=50):
    p = work / name; p.write_bytes(data if isinstance(data, bytes) else data.encode("utf-8", "surrogatepass"))
    env = {**os.environ, "PLUTO_TEST_JSON": view, "PLUTO_TEST_DUMP_INFO": "1", "PLUTO_TEST_NOLAUNCH": "1", "GLIMPSE_TEST_NOLAUNCH": "1"}
    t0 = time.time()
    try: r = subprocess.run([str(exe), "--snap", str(p), str(p) + ".png", "--script", script], capture_output=True, timeout=limit, env=env)
    except subprocess.TimeoutExpired: return type("R", (), dict(text="", code="too slow", viewer=None, ms=0, secs=limit))()
    t = r.stdout.decode("utf-8", "replace").replace("\r\n", "\n"); m = re.search(r"previewer=(\S+) ready_ms=([\d.]+)", t)
    return type("R", (), dict(text=t, code=r.returncode, viewer=m and m[1], ms=float(m[2]) if m else 0, secs=time.time() - t0))()
def check(name, r, **tests):
    bad = [k for k, ok in tests.items() if not ok]
    if r.code: bad.append(f"exit {r.code}")
    with lock:
        if bad: failed.append(name)
        print("FAIL" if bad else "ok  ", name, *([bad, r.viewer, "\n    " + "\n    ".join(r.text.splitlines()[-25:])[:2500]] if bad else []), flush=True)
def item(*items): return "".join(f"menu:{i};rclick:300,200;wait:900;" for i in items)
rows = lambda t: [(int(d), w) for d, w in re.findall(r"^json row = (\d+) \| (.*)$", t, re.M)]
picks = lambda t: re.findall(r"^json select = (.*?) \| (.*)$", t, re.M)

def path_of(keys):
    s = "$"
    for k in keys: s += f"[{k}]" if isinstance(k, int) else "." + k if re.fullmatch(r"[^\W\d][\w$]*|\$[\w$]*", k) else '["' + "".join({'"': '\\"', "\\": "\\\\", "\n": "\\n", "\t": "\\t"}.get(c, c if ord(c) >= 32 else "\\u%04x" % ord(c)) for c in k) + '"]'
    return s
def walk(v, keys=()):
    yield keys, v
    for k, x in v.items() if isinstance(v, dict) else enumerate(v) if isinstance(v, list) else (): yield from walk(x, keys + (k,))

TRICKY = {"name": "Größe 世界 😀", "a b": [1, -2.5, 1e30, True, False, None], "": {"x": ""}, 'quo"te\\': [], "tab\there": {"$ref": [[["deep"]]]}, "1st": {"é": 1}, "line\nbreak": "two\nlines", "e": {}}
def tree():
    text = json.dumps(TRICKY, indent=1)
    all_ = list(walk(TRICKY))
    r = run("tricky.json", text, item("Open everything") + "click:300,120;wait:100;key:home;wait:100;" + "key:down;" * (len(all_) - 1) + "wait:300")
    got = []
    for x in picks(r.text): got += [x] if not got or got[-1] != x else []
    check("every value, in order, with its path", r, viewer=r.viewer == "docs.json", paths=[p for p, _ in got[-len(all_):]] == [path_of(k) for k, _ in all_],
          strings=all(v.replace("↵", "\n") == x for (_, v), (_, x) in zip(got[-len(all_):], all_) if isinstance(x, str) and "\t" not in x))

def both():
    text = json.dumps(TRICKY, indent=1, ensure_ascii=False)
    r = run("both.json", text, "click:120,120;wait:100;" + item("Copy JSON path") + "wait:300;" + item("Show as tree") + "wait:500;" + item("Show as text") + "wait:500;menu:Copy JSON path;rclick:300,200;wait:500", view="text")
    # Line 4 of the text is the first item of "a b".
    c = re.findall(r"^copied = (.*)$", r.text, re.M)
    check("text to tree and back: the same value", r, path=len(c) >= 1 and c[0].startswith("$"), tree=bool(picks(r.text)), viewer=r.viewer == "docs.text")

def loose():
    r = run("settings.jsonc", "\ufeff// top\n{ /* a */ \"a\": 1, // b\n \"b\": [1,2,],\n}\n")
    q = run("loose.json5", "{unquoted: 'it\\'s', hex: 0x1F, plus: +1, half: .5, inf: Infinity, list: [1,],}")
    check("comments and trailing commas", r, rows=[w for _, w in rows(r.text)] == ["$:  { } 2 fields", "a:  1", "b:  [ ] 2 items", "0:  1", "1:  2"], error="json error" not in r.text)
    check("JSON5", q, rows=[w for _, w in rows(q.text)][1:7] == ["unquoted:  \"it's\"", "hex:  0x1F", "plus:  +1", "half:  .5", "inf:  Infinity", "list:  [ ] 1 item"])

def lines():
    r = run("events.jsonl", '{"a":1}\n\n{"a":2,"b":[1]}\nnot json\n"x"\n')
    w = [x for _, x in rows(r.text)]
    check("one value per line, a bad line alone", r, count=w[0] == "Lines:  [ ] 4 items", rows=w[1] == "0:  { } 1 field" and "2:  not json" in w and '3:  "x"' in w, fine="json error" not in r.text)

def twice():
    r = run("twice.json", '{"a":1,"b":2,"a":3,"\\u0061":4}')
    check("names that come twice are marked", r, marked=[w for _, w in rows(r.text)] == ["$:  { } 4 fields", "a:  1", "b:  2", "a:  3   (this name comes twice)", "a:  4"])

def damaged():
    for i, (t, line, col) in enumerate([('{"a":1,\n "b":[1,2', 2, 10), ('{"a":1 "b":2}', 1, 8), ('{"a":"open\n}', 1, 6), ('[1,2,oops]', 1, 6), ('{"a"}', 1, 5)]):
        r = run(f"bad{i}.json", t)
        m = re.search(r"json error = line (\d+), column (\d+)", r.text)
        check(f"damaged {i}: shown up to line {line}, column {col}", r, place=m and (int(m[1]), int(m[2])) == (line, col), some=len(rows(r.text)) >= (1 if i in (2, 4) else 2))
    r = run("words.json", "hello there"); check("no JSON at all: text", r, text=r.viewer == "docs.text")
    r = run("empty.json", "   \n"); check("only spaces: text", r, text=r.viewer == "docs.text")

def deep():
    r = run("deep.json", "[" * 200000 + "]" * 200000, "wait:300;" + item("Open everything") + "key:end;wait:300")
    check("nested 200 000 deep", r, shown=r.viewer == "docs.json", said="nested too deeply" in r.text, quick=r.ms < 3000)
    r = run("deep2.json", '{"a":' * 3000 + "1" + "}" * 3000, item("Open everything") + "ckey:f;type:1;wait:500;key:end;wait:200")
    check("nested 3000 deep, found at the bottom", r, path=any(p == "$" + ".a" * 3000 for p, _ in picks(r.text)))

def large():
    rnd = random.Random(1)
    d = [{"id": i, "name": f"n{i}", "v": rnd.random(), "tags": ["x", "y"]} for i in range(200000)]
    t = json.dumps(d); r = run("large.json", t, "wait:200;ckey:f;type:n199999;wait:1500;" + "key:end;wait:400")
    check(f"{len(t) >> 20} MB with 1.4 million values", r, quick=r.ms < 1500, found=("$[199999].name", "n199999") in picks(r.text))
    r = run("evil.json", '{"a":[' + ",".join('{"k":1}' for _ in range(2100000)) + "]}", "wait:200;key:end;wait:300")
    check("more than two million values: the rest is left out", r, said="too many values" in r.text)

def fuzz():
    rnd = random.Random(7); base = json.dumps(TRICKY, indent=1).encode(); worst = 0; bad = []
    for i in range(24):
        b = bytearray(base)
        for _ in range(rnd.randint(1, 8)):
            k = rnd.randrange(len(b)); c = rnd.random()
            if c < .5: b[k] = rnd.choice(b'{}[]",:\\/*\x00\xff0')
            elif c < .8: del b[k:k + rnd.randint(1, 30)]
            else: b[k:k] = b[:rnd.randint(1, 60)]
        r = run(f"fuzz{i}.json", bytes(b), item("Open everything") + "key:end;wait:100"); worst = max(worst, r.ms)
        if r.code: bad.append((i, r.code))
    print("ok  " if not bad else "FAIL", "damaged at random: 24 files, slowest %.0f ms" % worst, bad or "", flush=True)
    if bad: failed.append("fuzz")

# ---------------------------------------------------------------- notebooks
def png(w=8, h=6): raw = b"".join(b"\0" + b"\x20\x80\xc0" * w for _ in range(h)); c = lambda k, d: struct.pack(">I", len(d)) + k + d + struct.pack(">I", zlib.crc32(k + d)); return b"\x89PNG\r\n\x1a\n" + c(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + c(b"IDAT", zlib.compress(raw)) + c(b"IEND", b"")
B64 = base64.b64encode(png()).decode()
out = lambda **d: {"output_type": "execute_result", "execution_count": 3, "metadata": {}, "data": d}
code = lambda src, *outs, n=3: {"cell_type": "code", "execution_count": n, "metadata": {}, "source": src.splitlines(True), "outputs": list(outs)}
note = lambda src, **k: {"cell_type": "markdown", "metadata": {}, "source": src, **k}
book = lambda *cells: json.dumps({"nbformat": 4, "nbformat_minor": 5, "metadata": {"kernelspec": {"display_name": "Python 3", "language": "python"}, "language_info": {"name": "python", "version": "3.12"}}, "cells": list(cells)})
para = lambda t: [p.replace("↵", "\n") for p in re.findall(r"^doc (?:para|heading|label|sub) = (.*)$", t, re.M)]

def cells():
    hits = []
    class H(http.server.BaseHTTPRequestHandler):
        def do_GET(self): hits.append(self.path); self.send_error(404)
        def log_message(self, *x): pass
    srv = http.server.HTTPServer(("127.0.0.1", 0), H); threading.Thread(target=srv.serve_forever, daemon=True).start(); url = f"http://127.0.0.1:{srv.server_port}"
    long = "".join(f"line {i}\n" for i in range(400)); mark = work / "ran.txt"
    nb = book(note(f"# Title\n\nSome *text* with `code` and a [link](https://example.com).\n\n![web]({url}/a.png)\n\n![in](attachment:p.png)\n\n| a | b |\n|---|---|\n| 1 | 2 |", attachments={"p.png": {"image/png": B64}}),
              code(f"open({str(mark)!r}, 'w').write('ran')\nx = 1  # note", {"output_type": "stream", "name": "stdout", "text": ["one\n", "two\n"]}, {"output_type": "stream", "name": "stdout", "text": "three\n"}, {"output_type": "stream", "name": "stderr", "text": "\x1b[31mcareful\x1b[0m\n"}),
              code("plot()", out(**{"image/png": B64, "text/plain": "<Figure>"}), out(**{"text/html": f"<img src='{url}/b.png'><script>1</script>"}), out(**{"application/vnd.jupyter.widget-view+json": {"model_id": "1"}, "text/plain": "Slider()"})),
              code("loop()", {"output_type": "stream", "name": "stdout", "text": long}), code("bar()", {"output_type": "stream", "name": "stdout", "text": "  0%\r 50%\r100%\ndone\n"}),
              code("1/0", {"output_type": "error", "ename": "ZeroDivisionError", "evalue": "division by zero", "traceback": ["\x1b[0;31mTraceback\x1b[0m", "ZeroDivisionError: division by zero"]}), {"cell_type": "raw", "metadata": {}, "source": "raw words"})
    r = run("cells.ipynb", nb, "wait:900"); t = para(r.text); whole = "\n".join(t)
    check("notebook: notes, code and results in order", r, viewer=r.viewer == "files.notebook", order=[whole.find(w) for w in ("Title", "Some text", "In [3]:", "x = 1  # note", "one\ntwo\nthree", "careful", "plot()", "Out [3]:", "loop()", "line 15", "100%\ndone", "Traceback\nZeroDivisionError", "raw words")] == sorted(whole.find(w) for w in ("Title", "Some text", "In [3]:", "x = 1  # note", "one\ntwo\nthree", "careful", "plot()", "Out [3]:", "loop()", "line 15", "100%\ndone", "Traceback\nZeroDivisionError", "raw words")) and "raw words" in whole,
          pictures=len(re.findall(r"^doc picture = .* 8 x 6", r.text, re.M)) == 2, escapes="[31m" not in whole and "[0;31m" not in whole, folded="Show 384 more lines" in whole and "line 16" not in whole, page="web page" in whole and "Slider()" in whole)
    check("notebook: nothing ran, nothing was fetched", r, ran=not mark.exists(), fetched=not hits)
    # The line below the long result, found with the search and clicked.
    r = run("whole.ipynb", book(code("loop()", {"output_type": "stream", "name": "stdout", "text": long})), "wait:300;view;" + "".join(f"click:80,{y};wait:60;" for y in range(340, 400, 8)) + "wait:900")
    check("notebook: a click shows the whole result", r, whole="line 399" in "\n".join(para(r.text)))
    r = run("views.ipynb", book(note("# T"), code("x")), "wait:300;" + item("Show as tree") + "wait:300;" + item("Show as notebook") + "wait:300;" + item("Show as text"))
    check("notebook as tree, as notebook, as text", r, tree="json row = 1 | cells:  [ ] 2 items" in r.text, text=r.viewer == "docs.text")

def old():
    nb = json.dumps({"nbformat": 3, "metadata": {"name": "x"}, "worksheets": [{"cells": [{"cell_type": "heading", "level": 2, "source": ["Old one"]}, {"cell_type": "code", "language": "python", "prompt_number": 7, "input": ["y = 2"], "outputs": [{"output_type": "pyout", "prompt_number": 7, "text": ["42"]}, {"output_type": "display_data", "png": B64}]}]}]})
    r = run("old.ipynb", nb, "wait:600"); w = "\n".join(para(r.text))
    check("notebook of an older format", r, all="Old one" in w and "In [7]:" in w and "Out [7]:\n42" in w, picture="8 x 6" in r.text)

def odd():
    r = run("no.ipynb", '{"a": 1}'); check("not a notebook: text", r, text=r.viewer == "docs.text")
    r = run("cut.ipynb", book(note("# T"), code("x"))[:-40]); check("a notebook that is cut off: text", r, text=r.viewer == "docs.text")
    r = run("none.ipynb", book()); check("a notebook without cells", r, says="This notebook is empty" in r.text)
    r = run("types.ipynb", '{"cells":[1,null,"x",{"cell_type":5,"source":{"a":1}},{"cell_type":"code","source":[1,2],"outputs":{"x":1}},{"cell_type":"code","outputs":[3,{"output_type":"stream","text":7}]}]}'); check("a notebook with wrong kinds of values", r, shown=r.viewer == "files.notebook")
    big = book(*[code("print()", {"output_type": "stream", "name": "stdout", "text": "z" * 120 + "\n" + "row\n" * 30000}) for _ in range(150)])
    r = run("big.ipynb", big, "wait:200;key:end;wait:400"); check(f"{len(big) >> 20} MB of results", r, quick=r.ms < 3000, folded="Show 29,985 more lines" in r.text.replace("\u202f", ",").replace("\u00a0", ",").replace(".", ","))

def protected():
    for n, d in (("safe.json", json.dumps(TRICKY)), ("safe.ipynb", book(note("# T"), code("x", out(**{"image/png": B64}))))):
        p = work / n; p.write_text(d, encoding="utf8")
        r = subprocess.run([str(exe), "--isolation-test", str(p)], capture_output=True, timeout=50, env={**os.environ, "PLUTO_TEST_JSON": "tree"})
        check(f"protected viewer: {n}", type("R", (), dict(code=r.returncode, text="", viewer=None))())

jobs = {f.__name__: f for f in (tree, both, loose, lines, twice, damaged, deep, large, fuzz, cells, old, odd, protected)}
if a.only: jobs = {k: v for k, v in jobs.items() if k in a.only.split(",")}
with concurrent.futures.ThreadPoolExecutor(5) as ex:
    for k, f in {k: ex.submit(v) for k, v in jobs.items()}.items():
        try: f.result()
        except Exception as e: failed.append(k); print("FAIL", k, repr(e), flush=True)
print(f"{len(failed)} failed" if failed else "all passed"); sys.exit(len(failed))
