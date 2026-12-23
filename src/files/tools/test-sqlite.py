"""Long database tables in parts: nothing left out or shown twice, stable order, odd names, busy databases, files untouched.
usage: test-sqlite.py <Pluto.exe> [output folder]"""
import hashlib, os, re, sqlite3, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor

exe = os.path.abspath(sys.argv[1])
out = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else tempfile.mkdtemp(prefix="pluto-sqlite-")
os.makedirs(out, exist_ok=True)
sys.stdout.reconfigure(encoding="utf-8", errors="replace")
fails = []
def check(name, ok, more=""):
    print(("ok    " if ok else "FAIL  ") + name + ("" if ok else "   " + str(more)[:700]), flush=True)
    if not ok: fails.append(name)
def new(name):
    p = os.path.join(out, name)
    if os.path.exists(p): os.remove(p)
    return p, sqlite3.connect(p)
def snap(path, label, script=""):
    env = dict(os.environ, PLUTO_TEST_DUMP_INFO="1", PLUTO_TEST_NOLAUNCH="1", GLIMPSE_TEST_NOLAUNCH="1")
    try: r = subprocess.run([exe, "--snap", path, os.path.join(out, label + ".png"), *(["--script", script] if script else [])], capture_output=True, timeout=60, env=env)
    except subprocess.TimeoutExpired: return "timeout"
    return r.stdout.decode("utf-8", "replace")
def do(*items): return "wait:200;" + "".join(f"menu:{i};rclick:300,300;wait:500;" for i in items)
def parts(t):   # (first row, more, total, table, its rows as the test sees them)
    v = []
    for b in re.split(r"^doc part = ", t, flags=re.M)[1:]:
        first, more, total = re.match(r"(\d+) more (\d) total (-?\d+)", b).groups()
        v.append((int(first), int(more), int(total), re.search(r"doc sheet = (.*?) \*", b).group(1), [r[:-3].split(" | ") for r in re.findall(r"^doc row = (.*?)\r?$", b, re.M)]))
    return v

N = 45003
path, db = new("long.sqlite")
db.executescript('''CREATE TABLE "a ""b' %"(rowid TEXT, _rowid_, v);CREATE TABLE ids(id INTEGER PRIMARY KEY, name TEXT NOT NULL DEFAULT 'x', "naïve" REAL, pic BLOB);
CREATE TABLE keyed(k TEXT, v INT, PRIMARY KEY(k, v)) WITHOUT ROWID;CREATE TABLE covered(x, y);CREATE INDEX c ON covered(y, x);CREATE VIEW odd AS SELECT id FROM ids WHERE id%2;CREATE TABLE exact(a);CREATE TABLE short(a);''')
db.executemany('INSERT INTO "a ""b\' %" VALUES(?,?,?)', (("same", 7, f"v{i}") for i in range(N)))
db.executemany("INSERT INTO ids VALUES(?,?,?,?)", ((i * 3 - 9000, f"n{i}", i / 4, bytes(i % 5 * 100)) for i in range(N)))
db.executemany("INSERT INTO keyed VALUES(?,?)", ((f"k{i * 7919 % N:06}", i) for i in range(N)))
db.executemany("INSERT INTO covered VALUES(?,?)", ((i, -i) for i in range(N)))
db.executemany("INSERT INTO exact VALUES(?)", ((i,) for i in range(20000)))
db.execute("INSERT INTO short VALUES(1)"); db.commit()
want = {'a "b\' %': [[str(i)] for i in range(0)], "ids": [r for r in db.execute("SELECT id,name FROM ids ORDER BY id")], "keyed": [r for r in db.execute("SELECT k,v FROM keyed ORDER BY k,v")], "covered": [r for r in db.execute("SELECT x,y FROM covered ORDER BY rowid")]}
want['a "b\' %'] = [("same", 7, f"v{i}") for i in range(N)]
want["odd  (view)"] = [r for r in db.execute("SELECT id FROM odd")]
db.close()
before = (hashlib.sha256(open(path, "rb").read()).hexdigest(), os.stat(path).st_mtime_ns, sorted(os.listdir(out)))

def table(name):
    label = re.sub(r"\W", "", name)
    t = snap(path, label, do(name, "Next rows", "Next rows", "Previous rows", "First rows", "Last rows"))
    p = [x for x in parts(t) if x[3] == name]
    if name == 'a "b\' %': p = p[-6:]
    return name, p, t
with ThreadPoolExecutor(3) as pool: res = list(pool.map(table, want))
for name, p, t in res:
    rows, n = want[name], len(want[name])
    same = lambda got, i: got[:len(rows[i])] == [str(v) for v in rows[i]] if i < n else False
    check(f"{name}: goes where it is told", [x[0] for x in p] in ([0, 20000, 40000, 20000, 0, 40000], [0, 20000, 0, 20000]), [x[:3] for x in p])
    bad = [(x[0], k) for x in p for k, r in enumerate(x[4][:260]) if not same(r, x[0] + k)] + [(x[0], "last") for x in p if not same(x[4][-1], min(n, x[0] + 20000) - 1)]
    check(f"{name}: each part starts where the one before it ends", p and not bad, bad[:5])
    check(f"{name}: says how many there are", all(x[2] in (n, -1) for x in p) and all(x[1] == (x[0] + 20000 < n) for x in p) and ("view" in name or p[-1][2] == n), [x[:3] for x in p])
t = snap(path, "exact", do("exact", "short"))
check("20 000 rows and short tables have no parts", "sheet size = 20000 x 1" in t and "sheet size = 1 x 1" in t and all(x[3] not in ("exact", "short") for x in parts(t)), [x[:4] for x in parts(t)])
t = snap(path, "back", do("ids", "Next rows", "covered", "ids") + "action:close;")
check("coming back to a table shows the same part", [x[0] for x in parts(t) if x[3] == "ids"] == [0, 20000, 20000], [x[:4] for x in parts(t)])
t = snap(path, "info", do("ids"))
check("columns, keys and sizes of binary values", all(re.search(w, t) for w in ("id = INTEGER, primary key", "name = TEXT, not NULL, default 'x'", r"BLOB  ·  400 bytes")), re.findall(r"info .*", t)[-30:])
after = (hashlib.sha256(open(path, "rb").read()).hexdigest(), os.stat(path).st_mtime_ns, sorted(x for x in os.listdir(out) if not x.endswith(".png")))
check("the database is as it was, with nothing beside it", before == after, (before[1:], after[1:]))

# In use by another program: held with a lock, and with changes that aren't in the file yet.
p2, busy = new("busy.db"); busy.execute("CREATE TABLE t(a)"); busy.executemany("INSERT INTO t VALUES(?)", ((i,) for i in range(30000))); busy.commit()
busy.isolation_level = None; busy.execute("BEGIN EXCLUSIVE")
t = snap(p2, "busy", do("Next rows")); check("a locked database pages, too", [x[0] for x in parts(t)] == [0, 20000], t[-400:])
busy.execute("ROLLBACK"); busy.close()
p3, wal = new("wal.db"); wal.execute("PRAGMA journal_mode=WAL"); wal.execute("CREATE TABLE t(a)"); wal.executemany("INSERT INTO t VALUES(?)", ((i,) for i in range(25000))); wal.commit(); wal.execute("PRAGMA wal_checkpoint(TRUNCATE)")
wal.executemany("INSERT INTO t VALUES(?)", ((i,) for i in range(25000, 26000))); wal.commit()
t = snap(p3, "wal", do("Last rows")); p = parts(t)
check("waiting changes are named, not mixed in", len(p) == 2 and p[1][2] == 25000 and p[1][4][-1] == ["24999"] and "changes another program" in t, [x[:3] for x in p])
wal.close()
print("%d failed" % len(fails) if fails else "all passed"); sys.exit(bool(fails))
