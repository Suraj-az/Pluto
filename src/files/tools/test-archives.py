"""Archives: entry names are only names, columns with spaces in owner and group, an archive that stops before its end.
usage: test-archives.py <Pluto.exe> [output folder]"""
import io, os, subprocess, sys, tarfile, tempfile, zipfile

exe = os.path.abspath(sys.argv[1])
out = os.path.abspath(sys.argv[2]) if len(sys.argv) > 2 else tempfile.mkdtemp(prefix="pluto-archives-")
temp = os.path.join(out, "temp")
os.makedirs(temp, exist_ok=True)
fails = []

def check(name, ok, more=""):
    print(("ok    " if ok else "FAIL  ") + name + ("" if ok else "   " + str(more)[-900:]), flush=True)
    if not ok: fails.append(name)

def tarred(name, items, owner="me", group="staff"):
    p = os.path.join(out, name)
    with tarfile.open(p, "w") as t:
        for n, b in items:
            i = tarfile.TarInfo(n); i.size = len(b); i.mtime = 1766000000; i.uname = owner; i.gname = group
            t.addfile(i, io.BytesIO(b))
    return p

def show(path, script):
    env = dict(os.environ, PLUTO_TEST_NOLAUNCH="1", PLUTO_TEST_DUMP_INFO="1", TEMP=temp, TMP=temp)
    r = subprocess.run([exe, "--snap", path, os.path.join(out, "end.png"), "--script", "size:900,560;wait:300;" + script],
                       capture_output=True, timeout=60, env=env, cwd=out)
    return r.stdout.decode("utf-8", "replace")

ROW, STEP = 185, 32   # the first row's middle, and the next one's below it (default header)
def row(i): return f"200,{ROW + STEP * i}"

# A name that looks like one of tar's own switches stays a name.
mark = os.path.join(out, "MARK.txt")
odd = tarred("switch.tar", [("--use-compress-program=cmd.exe /c echo ran>MARK.txt & rem /photo.txt", b"photo")])
t = show(odd, f"menu:Expand all;rclick:{row(0)};wait:200;dblclick:{row(2)};wait:2500")
check("the entry was asked for", "Extracting photo.txt" in t, t)
check("a name that looks like a switch does nothing", not os.path.exists(mark))
quote = tarred("quote.tar", [('a" --use-compress-program="cmd.exe &echo ran>MARK.txt&rem " b.txt', b"photo")])
t = show(quote, f"dblclick:{row(0)};wait:2500")
check("the quoted entry was asked for", "Extracting" in t, t)
check("a name with quotes does nothing", not os.path.exists(mark))

# Unusual but valid names open as what they are.
names = ["@at.txt", "-dash.txt", "photo[1].txt", "photo1.txt"]   # in the order of the list
plain = tarred("names.tar", [(n, b"x" * (i + 1) + b"\n" * (i + 1)) for i, n in enumerate(names)])
for i, n in enumerate(names):
    t = show(plain, f"dblclick:{row(i)};wait:1500;action:info.toggle;wait:400;info")
    check(n + " opens", f"= {(i + 1) * 2} bytes" in t and "Plain text" in t, t)

# Owner and group with spaces: size and name stay right.
for owner, group in (("me", "Domain Users"), ("A B 12 C", "Domain Users"), ("7", "20")):
    t = show(tarred("owner.tar", [("readme.txt", b"x" * 12), ("sub/data 12 2025.txt", b"y" * 5000)], owner, group), "wait:1")
    check(f"columns with {owner} / {group}", "sub/data 12 2025.txt  ·  4.88 KB" in t and "readme.txt  ·  12 bytes" in t, t)

# An archive that was cut off says so, a whole one doesn't.
b = io.BytesIO()
with zipfile.ZipFile(b, "w") as z:
    for i in range(6): z.writestr(f"f{i}.bin", os.urandom(3000))
whole = {"whole.zip": b.getvalue(), "whole.tar": open(plain, "rb").read()}
for n, data in whole.items():
    for name, part in ((n, data), (n.replace("whole", "cut"), data[:int(len(data) * .6) if n.endswith("zip") else 1300])):
        p = os.path.join(out, name); open(p, "wb").write(part)
        t = show(p, "action:info.toggle;wait:300;info")
        check(name, ("Condition = Damaged" in t) == name.startswith("cut") and "Files = " in t, t)

print(f"{len(fails)} failed" if fails else "all archive checks passed")
sys.exit(1 if fails else 0)
