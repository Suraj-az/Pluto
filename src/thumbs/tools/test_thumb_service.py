"""The thumbnail process under awkward conditions: python test_thumb_service.py <build folder> <testdata> <work>
Talks to the pipe like PlutoThumbs64.dll. Needs no registry and no Explorer; the process is in a job that ends with this test."""
import ctypes as C, ctypes.wintypes as W, os, shutil, struct, subprocess, sys, threading, time
import io, mmap, zipfile
from PIL import Image
k = C.WinDLL("kernel32", use_last_error=True); u = C.WinDLL("user32")
k.CreateFileW.restype = k.CreateJobObjectW.restype = W.HANDLE; k.CreateFileW.argtypes = [W.LPCWSTR, W.DWORD, W.DWORD, W.LPVOID, W.DWORD, W.DWORD, W.HANDLE]
for f in (k.ReadFile, k.WriteFile): f.argtypes = [W.HANDLE, W.LPVOID, W.DWORD, C.POINTER(W.DWORD), W.LPVOID]
k.CloseHandle.argtypes = [W.HANDLE]; k.QueryInformationJobObject.argtypes = [W.HANDLE, C.c_int, W.LPVOID, W.DWORD, W.LPVOID]; k.SetInformationJobObject.argtypes = [W.HANDLE, C.c_int, W.LPVOID, W.DWORD]
bld, data, work = (os.path.abspath(p) for p in sys.argv[1:4]); media = work + r"_media\thumb-base"
if not os.path.exists(media + r"\done"): subprocess.run([sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), "make_thumb_folder.py"), bld, data, work + r"_media\few", "20"], check=True)
shutil.rmtree(work, ignore_errors=True); os.makedirs(work + r"\slowshare")
def pipe_name():
    s = W.DWORD(); k.ProcessIdToSessionId(os.getpid(), C.byref(s)); h = 1469598103934665603
    for c in bld.lower(): h = ((h ^ ord(c)) * 1099511628211) & (2**64 - 1)
    return r"\\.\pipe\PlutoThumbs.%d.%016x" % (s.value, h)
NAME = pipe_name(); job = k.CreateJobObjectW(None, "Local\\" + NAME.rsplit("\\", 1)[1] + ".Resident")
# Same anonymous mapping the resident keeps while short-lived servers come and go.
covers = mmap.mmap(-1, 4096 * 8, tagname="Local\\" + NAME.rsplit("\\", 1)[1] + ".Resident.Covers1")
lim = (C.c_ubyte * 144)(); struct.pack_into("I", lim, 16, 0x2000); k.SetInformationJobObject(job, 9, lim, 144)   # ends with us
def stat(): b = (C.c_ubyte * 48)(); k.QueryInformationJobObject(job, 1, b, 48, None); t = struct.unpack("qqqqIIII", b); return t[5], t[6]   # started, active
def connect(timeout=10):
    end = time.time() + timeout
    while time.time() < end:
        h = k.CreateFileW(NAME, 0xC0000000, 0, None, 3, 0, None)
        if h not in (None, W.HANDLE(-1).value): return h
        time.sleep(.01)
    raise SystemExit("no server")
def send(path, px=256, h=None):
    h = h or connect(); b = struct.pack("III", 0x31485450, px, len(path.encode("utf-16-le")) // 2) + path.encode("utf-16-le"); n = W.DWORD(); k.WriteFile(h, b, len(b), C.byref(n), None); return h
def read(h, n):
    out = b""; b = C.create_string_buffer(1 << 20); g = W.DWORD()
    while len(out) < n:
        if not k.ReadFile(h, b, min(n - len(out), 1 << 20), C.byref(g), None) or not g.value: break
        out += b.raw[:g.value]
    return out
def ask(path, px=256):
    t = time.time(); h = send(path, px); r = read(h, 20); m, ok, w, hh, a = struct.unpack("IIIII", r) if len(r) == 20 else (0, 0, 0, 0, 0)
    d = read(h, w * hh * 4) if ok else b""; k.CloseHandle(h); return ok, (w, hh), d, (time.time() - t) * 1000
def many(paths, f=ask):
    out = [None] * len(paths); th = [threading.Thread(target=lambda i=i, p=p: out.__setitem__(i, f(p))) for i, p in enumerate(paths)]
    [t.start() for t in th]; [t.join() for t in th]; return out
bad = 0
def check(name, ok, what=""):
    global bad; bad += not ok; print(("  ok    " if ok else "  FAIL  ") + name + ("  " + str(what) if what != "" else ""), flush=True)
def start(): return subprocess.Popen([bld + r"\Pluto.exe", "--thumbs"], env=dict(os.environ, PLUTO_THUMB_SLOW="slowshare"), cwd=bld)
jpg, mp4, glb, mp3 = (os.path.join(media, f) for f in ("p0.jpg", "v1.mp4", "m.glb", "s.mp3"))
p = start(); ok, size, _, ms = ask(jpg); check("first picture from a fresh process", ok and size == (256, 171), "%.0f ms" % ms)
check("a second process for the same folder leaves", start().wait(10) == 2)

slow = [shutil.copy(mp3, r"%s\slowshare\%d.mp3" % (work, i)) for i in range(6)]; res = {}
t = threading.Thread(target=lambda: res.__setitem__("slow", many(slow))); t.start(); time.sleep(.3)
loc = many([jpg, mp3, mp4, glb] * 2); check("a slow share doesn't hold up local files", all(r[0] for r in loc) and max(r[3] for r in loc) < 2500, "slowest local %.0f ms" % max(r[3] for r in loc))
t.join(); r = res["slow"]; check("files on it come when they can, the rest is given up in time", sum(x[0] for x in r) >= 4 and max(x[3] for x in r) < 14000, "%d of 6, slowest %.1f s" % (sum(x[0] for x in r), max(x[3] for x in r) / 1000))

n0 = stat()[0]; same = many([mp4] * 12); check("12 requests for one video start ffmpeg once", stat()[0] - n0 <= 2 and all(x[0] and x[2] == same[0][2] for x in same), "%d processes" % (stat()[0] - n0))
vids = [shutil.copy(mp4, r"%s\v%d.mp4" % (work, i)) for i in range(14)]; n0 = stat()[0]; hs = [send(v) for v in vids]; time.sleep(.15); [k.CloseHandle(h) for h in hs]
t0 = time.time(); ok = ask(mp3)[0]; time.sleep(1.5); check("requests whose asker left are dropped", ok and stat()[0] - n0 < 14, "%d of 28 ffmpeg starts" % (stat()[0] - n0)); check("nothing keeps running for them", stat()[1] == 1, stat()[1])

f = work + r"\change.png"; Image.new("RGB", (300, 200), (255, 0, 0)).save(f); a = ask(f); Image.new("RGB", (200, 300), (0, 0, 255)).save(f); b = ask(f)
check("a changed file is drawn again", a[1] == (256, 171) and b[1] == (171, 256) and b[2][:3] == b"\xff\0\0")
n0 = stat()[0]; v = shutil.copy(mp4, work + r"\sizes.mp4"); r = [ask(v, px) for px in (512, 256, 128, 96, 256)]
check("four sizes of one video start ffmpeg once", stat()[0] - n0 == 1 and [x[1][0] for x in r] == [512, 256, 128, 96, 256] and r[1][2] == r[4][2], "%d starts, then %s ms" % (stat()[0] - n0, " ".join("%.0f" % x[3] for x in r[1:])))
n0 = stat()[0]; big = ask(v, 1024); check("a larger size is drawn anew, not enlarged", stat()[0] - n0 == 1 and big[1][0] == 1024)
os.rename(v, work + r"\renamed.mp4"); check("a renamed file: the old name has no picture, the new one does", not ask(v)[0] and ask(work + r"\renamed.mp4")[0])
f = work + r"\later.png"; open(f, "wb").write(b"\x89PNG broken" * 9); a = ask(f)[0]; Image.new("RGB", (300, 200), (0, 200, 0)).save(f); check("a file that was broken a moment ago", not a and ask(f)[0])
for name, msg in (("nothing", b""), ("rubbish", b"x" * 40), ("a huge path length", struct.pack("III", 0x31485450, 256, 0xFFFFFFFF)), ("half a request", struct.pack("III", 0x31485450, 256, 100) + b"abc")):
    h = connect(); g = W.DWORD(); msg and k.WriteFile(h, msg, len(msg), C.byref(g), None); k.CloseHandle(h)
check("rubbish on the pipe is ignored", ask(jpg)[0] and p.poll() is None)
check("missing file, folder, unknown type: no picture", not any(ask(x)[0] for x in (work + r"\none.jpg", work, bld + r"\Pluto.exe", "x")))
bad_zip, broken_cover, no_cover = [os.path.join(work, f + ".xlsx") for f in ("broken", "badpicture", "missing")]
with open(bad_zip, "wb") as stream: stream.write(b"unreadable")
with zipfile.ZipFile(broken_cover, "w") as z: z.writestr("docProps/thumbnail.png", b"broken")
with zipfile.ZipFile(no_cover, "w") as z: z.writestr("xl/workbook.xml", "<workbook/>")
check("unreadable archives and damaged pictures never enter the shared table",
      not ask(bad_zip)[0] and not ask(broken_cover)[0] and not any(covers[:]))
check("an Office file without a picture is remembered", not ask(no_cover)[0] and any(covers[:]))
idle = [connect() for _ in range(16)]; t0 = time.time(); r = threading.Thread(target=lambda: res.__setitem__("late", ask(jpg))); r.start(); r.join(); [k.CloseHandle(h) for h in idle]
check("16 silent connections don't block the process for good", res["late"][0] and res["late"][3] < 4000, "%.0f ms" % res["late"][3])
t0 = time.time()
while p.poll() is None and time.time() - t0 < 40: time.sleep(.2)
check("the process leaves by itself", p.poll() == 0 and 18 < time.time() - t0 < 25, "after %.0f s" % (time.time() - t0))
if p.poll() == 0:
    next_server = start()
    check("an unchanged coverless document after restart", not ask(no_cover)[0])
    if os.environ.get("PLUTO_TEST_THUMB_SOAK") == "1":
        before = stat()[0]
        for i in range(5000):
            assert not ask(no_cover, 64 + i % 4 * 64)[0]
        check("5000 cover misses, no additional helpers", stat()[0] == before and next_server.poll() is None)
    art = io.BytesIO()
    Image.new("RGB", (90, 60), (0, 220, 0)).save(art, "PNG")
    with zipfile.ZipFile(no_cover, "w") as z: z.writestr("docProps/thumbnail.png", art.getvalue())
    check("a new embedded cover appears immediately after the document changes", ask(no_cover)[0])
covers.close()
k.CloseHandle(job); print("%d failed" % bad); sys.exit(bad)
