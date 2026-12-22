"""How long Explorer would wait for a folder: python bench_folder.py <build folder>[,<build folder>..] <folder> [--px 256] [--count 1000]
      [--clients 8] [--rounds 3] [--sizes 512,256,128,96]
Asks "Pluto.exe --thumbs" over its pipe like PlutoThumbs64.dll does, with a fresh process for each round. Several builds take turns, so
that all of them meet the same state of the PC. No registry, no Explorer. --sizes asks for every file once per size, like changing the
icon size. The PC should be idle; Windows' file cache is warm after the first round (a "cold" first round is reported on its own)."""
import argparse, ctypes as C, ctypes.wintypes as W, os, statistics, struct, subprocess, threading, time
k = C.WinDLL("kernel32", use_last_error=True)
k.CreateFileW.restype = k.CreateJobObjectW.restype = W.HANDLE
k.CreateFileW.argtypes = [W.LPCWSTR, W.DWORD, W.DWORD, W.LPVOID, W.DWORD, W.DWORD, W.HANDLE]
for f in (k.ReadFile, k.WriteFile): f.argtypes = [W.HANDLE, W.LPVOID, W.DWORD, C.POINTER(W.DWORD), W.LPVOID]
k.CloseHandle.argtypes = [W.HANDLE]
k.QueryInformationJobObject.argtypes = [W.HANDLE, C.c_int, W.LPVOID, W.DWORD, W.LPVOID]; k.SetInformationJobObject.argtypes = [W.HANDLE, C.c_int, W.LPVOID, W.DWORD]


def pipe_name(folder):
    s = W.DWORD(); k.ProcessIdToSessionId(os.getpid(), C.byref(s)); h = 1469598103934665603
    for c in folder.lower(): h = ((h ^ ord(c)) * 1099511628211) & (2**64 - 1)
    return r"\\.\pipe\PlutoThumbs.%d.%016x" % (s.value, h)


def read(h, n, buf, got):
    out = b""
    while len(out) < n:
        if not k.ReadFile(h, buf, min(n - len(out), len(buf)), C.byref(got), None) or not got.value: return None
        out += buf.raw[:got.value] if n < 100 else bytes(got.value)
    return out


def ask(name, path, px, buf, wait=15):
    t = time.perf_counter(); got = W.DWORD(); end = t + wait
    while True:
        h = k.CreateFileW(name, 0xC0000000, 0, None, 3, 0, None)
        if h not in (None, W.HANDLE(-1).value): break
        if time.perf_counter() > end: return False, 0, (time.perf_counter() - t) * 1000
        time.sleep(.002)
    p = path.encode("utf-16-le"); b = struct.pack("III", 0x31485450, px, len(p) // 2) + p
    k.WriteFile(h, b, len(b), C.byref(got), None); r = read(h, 20, buf, got); ok = w = hh = 0
    if r: _, ok, w, hh, _ = struct.unpack("IIIII", r)
    ok = bool(ok) and read(h, w * hh * 4, buf, got) is not None
    k.CloseHandle(h); return ok, w * hh * 4 if ok else 0, (time.perf_counter() - t) * 1000


def one(build, files, sizes, clients):
    name = pipe_name(build); job = k.CreateJobObjectW(None, "Local\\" + name.rsplit("\\", 1)[1] + ".Resident")
    lim = (C.c_ubyte * 144)(); struct.pack_into("I", lim, 16, 0x2000); k.SetInformationJobObject(job, 9, lim, 144)
    p = subprocess.Popen([build + r"\Pluto.exe", "--thumbs"], cwd=build, stdout=subprocess.DEVNULL)
    todo = [(f, px) for px in sizes for f in files]; res = [None] * len(todo); at = [0]; lock = threading.Lock(); t0 = time.perf_counter()

    def run():
        buf = C.create_string_buffer(1 << 20)
        while True:
            with lock: i = at[0]; at[0] += 1
            if i >= len(todo): return
            res[i] = ask(name, todo[i][0], todo[i][1], buf) + ((time.perf_counter() - t0) * 1000,)
    th = [threading.Thread(target=run) for _ in range(clients)]
    [t.start() for t in th]; [t.join() for t in th]; total = (time.perf_counter() - t0) * 1000
    b = (C.c_ubyte * 48)(); k.QueryInformationJobObject(job, 1, b, 48, None); a = struct.unpack("qqqqIIII", b)
    e = (C.c_ubyte * 144)(); k.QueryInformationJobObject(job, 9, e, 144, None); peak = struct.unpack_from("Q", e, 136)[0] / 1048576
    died = p.poll() is not None; k.CloseHandle(job); p.wait(10)
    ms = sorted(r[2] for r in res); n = len(ms)
    return dict(total=total, first=min(r[3] for r in res), view=max(r[3] for r in res[:40]), p50=ms[n // 2], p95=ms[int(n * .95)], max=ms[-1],
                none=sum(not r[0] for r in res), late=sum(r[2] > 11900 for r in res), cpu=(a[0] + a[1]) / 1e4, runs=a[5], peak=peak, died=int(died), missing=[os.path.basename(todo[i][0]) for i, r in enumerate(res) if not r[0]])


def main():
    ap = argparse.ArgumentParser(); ap.add_argument("builds"); ap.add_argument("folder"); ap.add_argument("--px", type=int, default=256); ap.add_argument("--count", type=int, default=1000)
    ap.add_argument("--clients", type=int, default=8); ap.add_argument("--rounds", type=int, default=3); ap.add_argument("--sizes", default="")
    a = ap.parse_args(); builds = [os.path.abspath(b) for b in a.builds.split(",")]
    files = [e.path for e in sorted(os.scandir(os.path.abspath(a.folder)), key=lambda e: e.name) if e.is_file()][:a.count]
    sizes = [int(s) for s in a.sizes.split(",")] if a.sizes else [a.px]; got = {b: [] for b in builds}
    print("%d files, sizes %s, %d clients, %d rounds" % (len(files), sizes, a.clients, a.rounds))
    for r in range(a.rounds):
        for b in (builds if r % 2 == 0 else builds[::-1]): got[b].append(one(b, files, sizes, a.clients)); time.sleep(.5)
    cols = ("total", "first", "view", "p50", "p95", "max", "cpu", "runs", "peak", "none", "late", "died")
    print("%-28s" % "median of the rounds (ms, MB)" + "".join("%9s" % c for c in cols))
    for b in builds:
        print("%-28s" % os.sep.join(b.split(os.sep)[-2:]) + "".join("%9.0f" % statistics.median(x[c] for x in got[b]) for c in cols))
        print("%-28s" % "   first round" + "".join("%9.0f" % got[b][0][c] for c in cols))
        gone = {}
        for x in got[b][0]["missing"]: e = x.split("_", 1)[-1]; gone[e] = gone.get(e, 0) + 1
        if gone: print("   no picture:", gone)


if __name__ == "__main__": main()
