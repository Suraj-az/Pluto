"""Arrow keys from file to file, also for files with the internet mark (protected viewer).
usage: test-navigation.py <Pluto.exe> <out dir> [sample.pdf] [sample.mp4]
Plays the resident process: starts the preview worker, sends it a folder, presses the keys in the preview window and watches that
window all the time. Run it on a desktop of its own (tools/test-all.ps1 does)."""
import ctypes as C, os, shutil, struct, subprocess, sys, threading, time
from ctypes import wintypes as W

u = C.WinDLL('user32', use_last_error=True); k = C.WinDLL('kernel32', use_last_error=True)
LRESULT = C.c_ssize_t
PROC = C.WINFUNCTYPE(LRESULT, W.HWND, W.UINT, W.WPARAM, W.LPARAM)
ENUM = C.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
u.DefWindowProcW.restype = LRESULT; u.DefWindowProcW.argtypes = [W.HWND, W.UINT, W.WPARAM, W.LPARAM]
u.CreateWindowExW.restype = W.HWND
u.CreateWindowExW.argtypes = [W.DWORD, W.LPCWSTR, W.LPCWSTR, W.DWORD] + [C.c_int] * 4 + [W.HWND, W.HMENU, W.HINSTANCE, C.c_void_p]
u.SendMessageTimeoutW.argtypes = [W.HWND, W.UINT, W.WPARAM, C.c_void_p, W.UINT, W.UINT, C.c_void_p]
u.PostMessageW.argtypes = [W.HWND, W.UINT, W.WPARAM, W.LPARAM]
u.SetForegroundWindow.argtypes = [W.HWND]; u.IsWindowVisible.argtypes = [W.HWND]
u.GetWindowRect.argtypes = [W.HWND, C.POINTER(W.RECT)]; u.GetClassNameW.argtypes = [W.HWND, W.LPWSTR, C.c_int]
u.GetWindowThreadProcessId.argtypes = [W.HWND, C.POINTER(W.DWORD)]
class WNDCLASS(C.Structure): _fields_ = [('style', W.UINT), ('proc', PROC), ('a', C.c_int), ('b', C.c_int), ('inst', W.HINSTANCE), ('icon', W.HANDLE), ('cur', W.HANDLE), ('bg', W.HANDLE), ('menu', W.LPCWSTR), ('name', W.LPCWSTR)]
class COPY(C.Structure): _fields_ = [('kind', C.c_size_t), ('n', W.DWORD), ('p', C.c_void_p)]
SHOW, HIDE, QUIT = 0x504C5410, 0x504C5411, 0x504C5413
HELLO, VIS, NAV, READY, NOTICE = 0x504C5420, 0x504C5421, 0x504C5422, 0x504C5424, 0x504C5426
RIGHT, LEFT, ESC = 0x27, 0x25, 0x1B

exe, out = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
pdf, mp4 = (sys.argv + [None, None])[3:5]
shutil.rmtree(out, ignore_errors=True); os.makedirs(out + r'\pics')
app = out + r'\build\app'; os.makedirs(app)   # test copies live below a folder named build
for f in ('Pluto.exe', 'pdfium.dll', 'libmpv-2.dll'):
    s = os.path.join(os.path.dirname(exe), f)
    if os.path.exists(s):
        try: os.link(s, os.path.join(app, f))
        except OSError: shutil.copy2(s, app)
def settings(extra=''):
    open(app + r'\pluto.ini', 'w').write('[Pluto]\nonboarded=1\nmute=1\nvolume=0\nautostart=0\nthumbs=0\nupdate.auto=0\nlog=1\nlog_level=2\n' + extra)

from PIL import Image, ImageDraw
def picture(name, w, h, colour, mark):
    p = os.path.join(out, 'pics', name)
    base = Image.effect_noise((w // 4, h // 4), 60).resize((w, h)).convert('RGB')
    im = Image.blend(base, Image.new('RGB', (w, h), colour), .6)
    ImageDraw.Draw(im).ellipse((w * .3, h * .3, w * .7, h * .7), fill=colour)
    im.save(p, quality=90)
    if mark: marked(p)
    return p
def marked(p): open(p + ':Zone.Identifier', 'w').write('[ZoneTransfer]\nZoneId=3\n')

events, lock, fails, workers = [], threading.Lock(), 0, []
def check(ok, what):
    global fails
    fails += not ok
    print(('PASS  ' if ok else 'FAIL  ') + what, flush=True)

@PROC
def proc(h, m, w, l):
    if m == 0x4A:
        c = C.cast(l, C.POINTER(COPY)).contents
        with lock: events.append((time.perf_counter(), c.kind, C.string_at(c.p, c.n) if c.n else b''))
        return 1
    return u.DefWindowProcW(h, m, w, l)
wc = WNDCLASS(); wc.proc = proc; wc.name = 'PlutoNavTest'
u.RegisterClassW(C.byref(wc))
broker = u.CreateWindowExW(0, 'PlutoNavTest', '', 0, 0, 0, 0, 0, None, None, None, None)
def pump(seconds, until=None):
    msg = W.MSG(); end = time.perf_counter() + seconds
    while time.perf_counter() < end:
        while u.PeekMessageW(C.byref(msg), None, 0, 0, 1): u.TranslateMessage(C.byref(msg)); u.DispatchMessageW(C.byref(msg))
        if until and until(): return True
        u.MsgWaitForMultipleObjects(0, None, False, 1, 0x4FF)
    return not until
def seen(kind, since=0): return [e for e in events[since:] if e[1] == kind]

def previews():
    found = []
    @ENUM
    def each(h, _):
        c = C.create_unicode_buffer(32); u.GetClassNameW(h, c, 32)
        if c.value == 'PlutoHost' and u.IsWindowVisible(h):
            p = W.DWORD(); u.GetWindowThreadProcessId(h, C.byref(p))
            r = W.RECT(); u.GetWindowRect(h, C.byref(r)); found.append((h, p.value, (r.left, r.top, r.right, r.bottom)))
        return True
    u.EnumWindows(each, 0)
    return found
class Watch(threading.Thread):   # is a preview on screen all the time?
    def __init__(self): super().__init__(daemon=True); self.gap = self.worst = 0; self.pids = set(); self.on = True; self.rects = []
    def run(self):
        last = time.perf_counter()
        while self.on:
            now = time.perf_counter(); p = previews()
            if p:
                last = now
                self.pids |= {x[1] for x in p}
                if not self.rects or self.rects[-1] != p[0][2]: self.rects.append(p[0][2])
            self.worst = max(self.worst, now - last)
            time.sleep(.001)
    def stop(self): self.on = False; self.join(); return self

class Worker:
    def __init__(self, extra=''):
        settings(extra); events.clear()
        self.p = subprocess.Popen([app + r'\Pluto.exe', '--worker', str(broker), '--test'], env=dict(os.environ, PLUTO_TEST_PROTECTED='1', PLUTO_TEST_POSTED_KEYS='1'))
        self.gen = 0; workers.append(self)
        assert pump(30, lambda: seen(HELLO)), 'the worker never said hello'
        self.msg, self.host, _ = struct.unpack('<QQI', seen(HELLO)[0][2])
    def send(self, kind, data=b''):
        b = C.create_string_buffer(data, len(data)); c = COPY(kind, len(data), C.cast(b, C.c_void_p)); r = C.c_size_t()
        u.SendMessageTimeoutW(self.msg, 0x4A, broker, C.byref(c), 2, 5000, C.byref(r))
    def request(self, items, index, passive=False):
        self.gen += 1
        self.send(SHOW, struct.pack('<IIIQI', len(items), index, 8 if passive else 0, 0, self.gen) + b''.join((i + '\0').encode('utf-16le') for i in items))
    def show(self, items, index, passive=False):
        n = len(events)
        self.request(items, index, passive)
        return self.ready(items[index], n)
    def ready(self, path, since, wait=20):
        t0 = time.perf_counter()
        name = path.lower()
        ok = pump(wait, lambda: any(e[2][20:].decode('utf-16le').rstrip('\0').lower() == name for e in seen(READY, since)))
        return (time.perf_counter() - t0) * 1000 if ok else None
    def key(self, vk, path, twice=False):
        n = len(events); w = previews()
        if not w: return None
        u.PostMessageW(w[0][0], 0x100, vk, 0x40000001 if twice else 1); u.PostMessageW(w[0][0], 0x101, vk, 0)
        return self.ready(path, n)
    def hide(self): self.gen += 1; self.send(HIDE, struct.pack('<I', self.gen)); return pump(5, lambda: not previews())
    def log(self): return open(temp + rf'\pluto-test-logs\test-worker-{self.p.pid}.log', encoding='utf-8', errors='replace').read()
    def quit(self):
        self.send(QUIT)
        try: self.p.wait(15)
        except subprocess.TimeoutExpired: self.p.kill(); check(False, 'the worker ends when asked')
def median(v): v = sorted(x for x in v if x is not None); return v[len(v) // 2] if v else 0
def walk(w, items, keys, start=0):
    """Presses the keys one after the other; the time each file took, and what the window did meanwhile."""
    watch = Watch(); watch.start(); times, at = [], start
    for vk in keys:
        at += 1 if vk == RIGHT else -1
        times.append(w.key(vk, items[at])); pump(.12)
    watch.stop()
    return times, watch
def report(name, times, watch):
    check(None not in times, f'{name}: every file is shown')
    check(watch.worst < .035, f'{name}: a preview is on screen all the time (longest gap {watch.worst * 1000:.0f} ms)')
    print(f'      {name}: median {median(times):.0f} ms, longest {max([t or 0 for t in times]):.0f} ms, {len(watch.pids)} process(es)', flush=True)

colours = ['#c33', '#3c3', '#33c', '#cc3', '#3cc', '#c3c', '#e83', '#38e']
web = [picture(f'web {i}.jpg', *((4000, 3000) if i % 2 else (3000, 4000)), colours[i], True) for i in range(8)]
own = [picture(f'own {i}.jpg', *((4000, 3000) if i % 2 else (3000, 4000)), colours[i], False) for i in range(6)]
mixed = [web[0], own[0], web[1], web[2], own[1], own[2], web[3], own[3]]
only = os.environ.get('NAV_ONLY', '')
import atexit; atexit.register(lambda: [w.p.kill() for w in workers if w.p.poll() is None])
temp = out + r'\temp'; os.makedirs(temp); os.environ['TEMP'] = os.environ['TMP'] = temp   # the viewer's copies
def copies(): return [d for d in os.listdir(temp) if d.startswith('Pluto.View.') and not d.endswith('.engine')]

w = Worker()
if only == 'reader-recovery':
    # Generated inputs only. The host can deliberately route broken inputs to
    # details. Verify the *next* request and that cancelled copy jobs drain.
    import json
    from pathlib import Path
    import psutil

    root = Path(sys.argv[3])
    case_list = json.loads((root / "results.json").read_text())["readers"]
    worker = psutil.Process(w.p.pid)
    peak_mb = peak_handles = 0
    results = []
    for i, case in enumerate(case_list):
        source = root / case["reader"] / case["sample"]
        if source.is_dir():
            continue
        bad = Path(out) / "pics" / source.name
        shutil.copyfile(source, bad)
        marked(str(bad))
        n = len(events)
        w.request([str(bad)], 0)
        # Mix interrupted loads with ones allowed to reach a fallback.
        pump(.001 if i % 2 else .45)
        interrupted = not seen(READY, n)
        target = web[i % len(web)]
        n_next = len(events)
        # As in Broker::OnCopyData, ignore an older generation already in
        # flight. A wrong file reported for the new generation is a failure.
        start = time.perf_counter()
        w.request([target], 0)
        def current():
            return [e[2][20:].decode('utf-16le').rstrip('\0').lower() for e in seen(READY, n_next)
                    if struct.unpack_from('<I', e[2], 16)[0] == w.gen]
        ok = pump(8, lambda: target.lower() in current())
        elapsed = (time.perf_counter() - start) * 1000 if ok else None
        pump(.1)
        stale = any(path != target.lower() for path in current())
        superseded = len(seen(READY, n_next)) - len(current())
        check(ok and not stale, f'{case["reader"]}: next marked picture, no stale ready')
        family = [worker] + worker.children(recursive=True)
        try:
            peak_mb = max(peak_mb, sum(p.memory_info().private for p in family) >> 20)
            peak_handles = max(peak_handles, sum(p.num_handles() for p in family))
        except psutil.NoSuchProcess:
            pass
        results.append(dict(reader=case["reader"], interrupted=interrupted,
                            next_ms=elapsed, stale=stale, superseded=superseded))
        check(source.read_bytes() == bad.read_bytes(), f'{case["reader"]}: marked source unchanged')
    check(any(r['interrupted'] for r in results), 'interrupted at least one pending request')
    check(w.hide(), 'recovery preview closes')
    check(pump(10, lambda: not copies()), 'no protected copies remain')
    check('protected viewer: on screen' in w.log(), 'protected viewer used')
    check(0 < peak_mb <= 1024 and 0 < peak_handles <= 4096, f'peak sampled {peak_mb} MiB, {peak_handles} handles')
    (root / 'protected.json').write_text(json.dumps(dict(cases=results, peak_mib=peak_mb,
        peak_handles=peak_handles, failures=fails), indent=2))
if 'locked' in only or not only:
    # One input is still being read while the next original is locked.
    # The copy must stay tracked until it can be removed after recovery.
    from pathlib import Path
    assert w.show(web, 0) is not None
    first = next(Path(temp).glob('Pluto.View.*/input*/*.jpg'))
    kernel = C.WinDLL('kernel32', use_last_error=True)
    kernel.CreateFileW.restype = C.c_void_p
    denied = kernel.CreateFileW(C.c_wchar_p(web[1]), 0x80000000, 0, None, 3, 0, None)
    assert denied and denied != C.c_void_p(-1).value
    try:
        with first.open('rb'):
            w.request(web, 1)
            check(pump(6, lambda: 'source open failed (32)' in w.log()), 'locked download: sharing violation reported')
    finally:
        kernel.CloseHandle(C.c_void_p(denied))
    check(w.show(web, 2) is not None, 'locked download: next preview opens')
    check(pump(6, lambda: not first.exists()), 'locked download: released copy removed')
    current = next(Path(temp).glob('Pluto.View.*/input*/*.jpg'))
    with current.open('rb'):
        check(w.hide(), 'locked download: close while a scanner still has the copy open')
        pump(.06)
    check(pump(6, lambda: not copies()), 'locked download: no abandoned stage')
def burst(items, steps=None):
    check(w.show(items, 0) is not None, 'burst: first picture')
    for count, vk, end in steps or [(4, RIGHT, 4), (3, LEFT, 1), (12, RIGHT, len(items)-1), (9, LEFT, 0)]:
        n, h = len(events), previews()[0][0]
        for i in range(count): assert u.PostMessageW(h, 0x100, vk, 0x40000001 if i else 1)
        assert u.PostMessageW(h, 0x101, vk, 0)
        elapsed = w.ready(items[end], n, 5)
        check(elapsed is not None, f'burst: {count} steps to {end} on release ({elapsed} ms)')
        pump(.15)
        last = seen(READY, n)
        check(last and last[-1][2][20:].decode('utf-16le').rstrip('\0').lower() == items[end].lower(), 'burst: no stale frame')
    check(w.key(RIGHT, items[1]) is not None, 'burst: next single press')
    check(w.hide(), 'burst: preview closes')
if 'burst' in only or not only: burst(own)
if 'isolated-keys' in only or not only:
    burst(web)
    # Distinct taps can reverse before the broker acknowledges a new file.
    # Check both the destination and the last frame after the queue drains.
    for start, taps, target in [(0, [RIGHT, RIGHT, LEFT], 1), (3, [LEFT, LEFT, RIGHT], 2),
                                (0, [RIGHT] * 11 + [LEFT] * 2, len(web) - 3)]:
        check(w.show(web, start) is not None, 'reverse: first picture')
        pump(.15)
        n, h = len(events), previews()[0][0]
        for vk in taps:
            check(u.PostMessageW(h, 0x100, vk, 1) and u.PostMessageW(h, 0x101, vk, 0), 'reverse: deliver tap')
        check(w.ready(web[target], n, 5) is not None, f'reverse: reaches picture {target}')
        pump(.3)
        last = seen(READY, n)
        check(last and last[-1][2][20:].decode('utf-16le').rstrip('\0').lower() == web[target].lower(),
              'reverse: stays on requested picture')
        check(w.hide(), 'reverse: preview closes')
    # The protected handoff used to cap motion at eight. Short lists masked
    # dropped steps when testing both reversals and clamping at the edges.
    series = [picture(f'series {i}.jpg', 640, 400, colours[i % len(colours)], True) for i in range(24)]
    burst(series, [(13, RIGHT, 13), (11, LEFT, 2), (26, RIGHT, 23), (25, LEFT, 0)])
if 'own' in only or not only:
    check(w.show(own, 0) is not None, 'own pictures: the first one opens')
    t, watch = walk(w, own, [RIGHT] * 5 + [LEFT] * 5); report('own pictures', t, watch)
    check(len(watch.pids) == 1, 'own pictures: one process')
    check(w.hide(), 'own pictures: the preview closes')
if 'large' in only or not only:   # photos of 48 megapixels, with the time it takes to look at one
    large = [picture(f'large {i}.jpg', *((8000, 6000) if i % 2 else (6000, 8000)), colours[i], False) for i in range(5)]
    check(w.show(large, 0) is not None, 'large pictures: the first one opens'); pump(1)
    watch = Watch(); watch.start(); times, at = [], 0
    for vk in [RIGHT] * 4 + [LEFT] * 4:
        at += 1 if vk == RIGHT else -1
        times.append(w.key(vk, large[at])); pump(.7)
    report('large pictures', times, watch.stop())
    print('     ', ' '.join('%.0f' % (t or 0) for t in times), 'ms', flush=True)
    check(w.hide(), 'large pictures: the preview closes')
if 'web' in only or not only:
    first = w.show(web, 0); check(first is not None, 'downloaded pictures: the first one opens')
    print(f'      first one: {first or 0:.0f} ms', flush=True); pump(.2)
    t, watch = walk(w, web, [RIGHT] * 7 + [LEFT] * 7); report('downloaded pictures', t, watch)
    check(len(watch.pids) == 1, 'downloaded pictures: the same viewer shows them all')
    n = [e[2][20:].decode('utf-16le').rstrip('\0') for e in seen(NAV)][-14:]
    check(n == web[1:] + web[-2::-1], 'downloaded pictures: File Explorer is told every step')
    before = previews()[0][2]; k0 = len(events)
    u.PostMessageW(previews()[0][0], 0x100, LEFT, 1); pump(.4)
    check(not seen(NAV, k0) and not seen(READY, k0) and previews()[0][2] == before, 'downloaded pictures: nothing happens at the first file')
    t = [w.show(web, i, True) for i in (3, 5, 2, 6)]
    check(None not in t and len({p[1] for p in previews()}) == 1, f'downloaded pictures: following File Explorer (median {median(t):.0f} ms)')
    check(w.hide(), 'downloaded pictures: the preview closes')
    check(pump(6, lambda: not copies()), 'downloaded pictures: no copies stay behind')
if 'mixed' in only or not only:
    check(w.show(mixed, 0) is not None, 'mixed folder: the first one opens'); pump(.2)
    t, watch = walk(w, mixed, [RIGHT] * 7 + [LEFT] * 7); report('mixed folder', t, watch)
    check(len(watch.pids) == 2, 'mixed folder: one viewer beside the ordinary preview')
    pump(.3); check(len(previews()) == 1, 'mixed folder: one window is left')
    check(w.hide(), 'mixed folder: the preview closes')
if ('types' in only or not only) and pdf and mp4:
    docs = []
    for i, f in enumerate((pdf, mp4, pdf, mp4)):
        p = os.path.join(out, 'pics', f'file {i}{os.path.splitext(f)[1]}'); shutil.copyfile(f, p); marked(p); docs.append(p)
    kinds = [web[0], docs[0], docs[1], web[1], docs[2], docs[3]]
    check(w.show(kinds, 0) is not None, 'pictures, PDFs and videos: the first one opens'); pump(.2)
    t, watch = walk(w, kinds, [RIGHT] * 5 + [LEFT] * 5); report('pictures, PDFs and videos', t, watch)
    check(len(watch.pids) == 1, 'pictures, PDFs and videos: the same viewer shows them all')
    n = len(events)
    if previews(): u.PostMessageW(previews()[0][0], 0x100, ESC, 1)
    check(pump(5, lambda: seen(VIS, n) and not previews()), 'Esc closes the protected viewer')
if 'big' in only or not only:   # a file the viewer doesn't take: its details, and browsing goes on
    big = os.path.join(out, 'pics', 'big.mp4')
    with open(big, 'wb') as f:
        k.DeviceIoControl(W.HANDLE(__import__('msvcrt').get_osfhandle(f.fileno())), 0x900C4, None, 0, None, 0, C.byref(W.DWORD()), None)   # sparse
        f.truncate((1 << 30) + 4096)
    marked(big)
    items = [web[0], big, web[1], big]
    check(w.show(items, 0) is not None, 'too large: the first one opens'); pump(.2)
    t, watch = walk(w, items, [RIGHT] * 3 + [LEFT] * 3); report('too large', t, watch)
    pump(.3); check(len(previews()) == 1, 'too large: one window is left')
    check(w.hide(), 'too large: the preview closes'); os.remove(big)
if 'held' in only or not only:
    check(w.show(web, 0) is not None, 'held key: the first one opens'); pump(.2)
    n = len(events); h = previews()[0][0]; before = w.log().count('is on screen')
    for i in range(30): u.PostMessageW(h, 0x100, RIGHT, 0x40000001 if i else 1); pump(.033)
    check(w.ready(web[7], n, 5) is not None, 'held key: arrives at the last file')
    drawn = w.log().count('is on screen') - before
    check(drawn >= 5, f'held key: the files in between are seen ({drawn} of 7)')
    check(w.hide(), 'held key: the preview closes')
w.quit()
if only == 'stress':
    # Opt-in soak. Exercise a real worker, including the transitions between
    # isolated and ordinary files. Do not send input to a live Explorer.
    w = Worker('trim_delay=5\n')
    small = [picture(f'test{i}.jpg', 640, 400, colours[i], i >= 4) for i in range(8)]
    for i in range(1000):
        assert w.show(small[:4], i % 4) is not None and w.hide(), ('reopen', i)
    check(True, '1000 ordinary hide/show cycles')
    pump(5.6)
    count = w.log().count('open with .jpg:')
    assert w.show(small, 1) is not None
    pump(.5)
    check(count > 0 and w.log().count('open with .jpg:') == count, 'app list survives an ordinary trim')
    # Deliver the same association notification as Explorer to our own test
    # host. No change to the machine's actual default applications.
    u.PostMessageW(w.host, 0x8000 + 103, 0, 0)
    check(pump(8, lambda: w.log().count('open with .jpg:') > count), 'app list refreshes on association change')
    for i in range(500):
        assert w.show(small, 4 if i % 2 == 0 else 0) is not None, ('switch', i)
    check('protected viewer: on screen' in w.log() and 'ended with' not in w.log(),
          '500 switches including a working protected viewer')
    for j in range(100):
        for i in range(49):
            w.request(small, (i + j) % 8)
        index = (j + 3) % 8
        since = len(events)
        w.request(small, index)
        def correct():
            ready = seen(READY, since)
            return ready and struct.unpack_from('<I', ready[-1][2], 16)[0] == w.gen
        assert pump(5, correct), ('final generation', j)
        pump(.075)
        last = seen(READY)[-1][2][20:].decode('utf-16le').rstrip('\0')
        assert last.lower() == small[index].lower(), ('stale result', j, last)
    check(w.hide(), '5000 rapid selections land on the last item of every burst and close')
    w.quit()
if 'all' in only or not only:   # a viewer for every file, for those who chose that in 1.0.1
    w = Worker('preview.protection=all\n')
    check(w.show(web, 0) is not None, 'one viewer per file: the first one opens'); pump(.2)
    t, watch = walk(w, web, [RIGHT] * 4); report('one viewer per file', t, watch)
    check(len(watch.pids) == 5, 'one viewer per file: five files, five processes')
    w.hide(); w.quit()
def title(h):   # the colour of the title bar, asked from the window itself
    r = W.RECT(); u.GetWindowRect(h, C.byref(r)); n, m = r.right - r.left, r.bottom - r.top
    g = C.WinDLL('gdi32'); g.CreateCompatibleDC.restype = g.CreateCompatibleBitmap.restype = g.SelectObject.restype = u.GetDC.restype = C.c_void_p
    g.SelectObject.argtypes = [C.c_void_p] * 2; g.CreateCompatibleDC.argtypes = [C.c_void_p]; g.CreateCompatibleBitmap.argtypes = [C.c_void_p, C.c_int, C.c_int]
    g.GetPixel.argtypes = [C.c_void_p, C.c_int, C.c_int]; g.GetPixel.restype = W.DWORD; u.PrintWindow.argtypes = [W.HWND, C.c_void_p, W.UINT]
    s = u.GetDC(None); d = g.CreateCompatibleDC(s); g.SelectObject(d, g.CreateCompatibleBitmap(s, n, m)); u.PrintWindow(h, d, 2)
    c = g.GetPixel(d, n // 2, 6); return (c & 255) + (c >> 8 & 255) + (c >> 16 & 255)
if 'settings' in only or not only:   # the viewer of downloaded files looks and answers as the user chose
    for theme in 'light', 'dark':
        w = Worker(f'theme={theme}\nkey.next=J\ninfo_panel=1\n')
        check(w.show(web, 0) is not None, f'settings, {theme}: the first one opens'); pump(.4)
        c = title(previews()[0][0]); check(c > 600 if theme == 'light' else c < 200, f'settings, {theme}: the window has the chosen theme ({c // 3})')
        check(w.key(ord('J'), web[1]) is not None, f'settings, {theme}: a changed shortcut goes to the next file')
        check(w.show(own, 0) is not None, f'settings, {theme}: an ordinary file'); pump(.4)
        o = title(previews()[0][0]); check(abs(o - c) < 12, f'settings, {theme}: both windows look the same ({c // 3}, {o // 3})')
        w.hide(); w.quit()
if 'follow' in only or not only:
    # Only this private worker may save the toggle. Its protected viewer
    # receives the chosen shortcut but has no direct access to the INI.
    os.environ['PLUTO_TEST_WRITE_SETTINGS'] = '1'
    w = Worker('follow_selection=1\nkey.view.follow_selection=F8\n')
    def follow_key(vk, expected=None, repeat=False):
        n = len(events)
        view = previews()
        if len(view) != 1: return False
        h = view[0][0]
        u.PostMessageW(h, 0x100, vk, 0x40000001 if repeat else 1)
        assert u.PostMessageW(h, 0x101, vk, 0)
        changed = pump(.45 if expected is None else 4, lambda: seen(0x504C5425, n))
        if expected is None: return not changed
        def saved():
            try:
                with open(app + r'\pluto.ini', encoding='utf-8-sig') as f:
                    return ('follow_selection=' + str(expected)) in f.read().splitlines()
            except (PermissionError, FileNotFoundError):   # save in progress
                return False
        return changed and pump(4, saved)
    check(w.show(web, 0) is not None, 'follow: protected file opens')
    pump(.4)
    check(follow_key(0x77, 0), 'follow: protected viewer relays a custom shortcut to the worker and broker')
    check(follow_key(0x77, repeat=True), 'follow: key repeat does not toggle twice')
    check(w.key(RIGHT, web[1]) is not None, 'follow: explicit arrow navigation still works while off')
    settings('follow_selection=1\nkey.view.follow_selection=F9\n')
    w.send(0x504C5412)
    pump(.6)
    check(follow_key(0x77), 'follow: settings reload releases the previous shortcut')
    check(follow_key(0x78, 0), 'follow: changed setting and binding reach the open protected preview')
    check(follow_key(0x78, 1), 'follow: protected preview can turn following back on')
    w.hide(); w.quit()
print('FAILED (%d)' % fails if fails else 'ALL PASSED'); sys.exit(fails != 0)
