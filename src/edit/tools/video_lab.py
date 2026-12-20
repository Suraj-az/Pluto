"""Shared pieces of the video editor tests: numbered clips, scripted editor sessions, picture decoding, export probes.

Every frame of a numbered clip says which clip it is (its background colour) and which frame it is (a bar code in the
middle of the picture), so a capture of the editor and a frame of an export can be compared exactly:

    clip = lab.numbered("v2", BLUE, seconds=10)
    run = lab.session("name", base, ["x:seek 3", "snap:a.png"])
    run.frame("a.png")  ->  Mark(layer="blue", number=30)

Needs Pillow and numpy (tools/requirements-test.txt). Only starts the given Pluto.exe with --snap (never the resident app).
"""
import hashlib
import json
import os
from collections import namedtuple
from pathlib import Path
import re
import subprocess

import numpy as np
from PIL import Image

RED, BLUE, GREEN = (180, 42, 48), (19, 94, 181), (30, 130, 60)
LAYERS = {"red": RED, "blue": BLUE, "green": GREEN}
W, H, FPS = 640, 360, 30
CELL, BITS = 40, 12          # one start cell, BITS number cells, one parity cell, one end cell = 15 cells of 40 px
BAR_X, BAR_Y = (W - CELL * (BITS + 3)) // 2, H // 2 - CELL // 2
Mark = namedtuple("Mark", "layer number")      # number None = no readable bar code; layer None = none of the colours


def bar_cells(n):
    bits = [(n >> (BITS - 1 - i)) & 1 for i in range(BITS)]
    return [1] + bits + [1 - sum(bits) % 2] + [1]       # odd parity; both ends white


def picture(colour, number, alpha=None):
    """One frame as an array. alpha: 0..255 for the area outside the bar code (None = no alpha channel)."""
    px = np.empty((H, W, 3), np.uint8)
    px[:] = colour
    px[BAR_Y - 8:BAR_Y + CELL + 8, BAR_X - 8:BAR_X + CELL * (BITS + 3) + 8] = 0
    for i, on in enumerate(bar_cells(number)):
        px[BAR_Y:BAR_Y + CELL, BAR_X + i * CELL:BAR_X + (i + 1) * CELL] = 255 if on else 0
    if alpha is None:
        return px
    a = np.full((H, W, 1), alpha, np.uint8)
    a[BAR_Y - 8:BAR_Y + CELL + 8, BAR_X - 8:BAR_X + CELL * (BITS + 3) + 8] = 255
    return np.concatenate([px, a], 2)


def nearest_layer(rgb, tolerance=40):
    name, dist = min(((n, max(abs(int(a) - b) for a, b in zip(rgb, c))) for n, c in LAYERS.items()), key=lambda t: t[1])
    return name if dist <= tolerance else None


def decode(px):
    """Mark of a picture that holds exactly one whole numbered frame (any size)."""
    h, w = px.shape[:2]
    at = lambda x, y, r=0.008: px[max(0, int((y / H - r) * h)):int((y / H + r) * h) + 1, max(0, int((x / W - r) * w)):int((x / W + r) * w) + 1, :3].reshape(-1, 3).mean(0)
    layer = nearest_layer(at(W * 0.5, H * 0.2))
    cells = [at(BAR_X + (i + 0.5) * CELL, BAR_Y + CELL / 2).mean() for i in range(BITS + 3)]
    if cells[0] < 170 or cells[-1] < 170 or any(80 < c < 170 for c in cells):
        return Mark(layer, None)
    bits = [c >= 170 for c in cells]
    if sum(bits[1:-1]) % 2 == 0:
        return Mark(layer, None)
    return Mark(layer, sum(int(b) << (BITS - 1 - i) for i, b in enumerate(bits[1:BITS + 1])))


class Session:
    """The files and the log of one scripted editor run."""

    def __init__(self, folder, log, seconds, code):
        self.folder, self.log, self.seconds, self.code = folder, log, seconds, code
        self._rect = None

    def image(self, name):
        with Image.open(self.folder / name) as im:
            return np.asarray(im.convert("RGB"))

    def replies(self, command):
        """The answers to every `x:<command>...` step, in order (without the session's own ready check)."""
        out, lines = [], self.log.splitlines()
        for i, line in enumerate(lines):
            if re.search(r"step \d+: x:" + re.escape(command) + r"(\s|$)", line) and "x:info ready" not in line and i + 1 < len(lines):
                out.append(re.sub(r"^\[\s*[\d.]+\]\s*", "", lines[i + 1]).strip())
        return out

    def items(self, reply=-1):
        """[(id, track, kind, start, dur)] from an x:info answer."""
        return [(int(a), b, int(c), float(d), float(e)) for a, b, c, d, e in
                re.findall(r"\[#(\d+) (\w+) k(\d) (-?[\d.]+)\+([\d.]+)", self.replies("info")[reply])]

    def duration(self, reply=-1):
        return float(re.search(r"dur=([\d.]+)", self.replies("info")[reply]).group(1))

    def find_picture(self, name, colour=RED):
        """Where the output picture is in a capture: the box of the base colour in a capture that shows only it."""
        px = self.image(name).astype(int)
        hit = np.abs(px - colour).max(2) <= 14
        rows = np.where(hit.mean(1) > 0.12)[0]
        assert len(rows), f"no picture in {name}"
        top = int(rows[0])                      # the first rows of that colour are the picture's (the filmstrip is below)
        cols = np.where(hit[top + 4])[0]
        x0, x1 = int(cols[0]), int(cols[-1]) + 1
        y1 = top + 4
        while y1 < px.shape[0] and hit[y1, x0 + 3]:
            y1 += 1
        self._rect = (x0, top, x1, y1)
        assert abs((x1 - x0) / (y1 - top) - W / H) < 0.02, f"odd picture shape {self._rect} in {name}"
        return self._rect

    def crop(self, name):
        assert self._rect, "find_picture first"
        x0, y0, x1, y1 = self._rect
        return self.image(name)[y0:y1, x0:x1]

    def frame(self, name):
        """The Mark in a capture where one numbered clip fills the picture. (None, None) = none does (pending / empty)."""
        for colour in LAYERS.values():
            try:
                self.find_picture(name, colour)
            except AssertionError:
                continue
            return decode(self.crop(name))
        return Mark(None, None)

    def rgb(self, name, u, v):
        """Mean colour around a point of the picture (0..1)."""
        px = self.crop(name)
        h, w = px.shape[:2]
        return tuple(int(c) for c in px[int(v * h) - 3:int(v * h) + 4, int(u * w) - 3:int(u * w) + 4].reshape(-1, 3).mean(0))


class Lab:
    def __init__(self, exe, out):
        self.exe, self.out = Path(exe).resolve(), Path(out).resolve()
        self.out.mkdir(parents=True, exist_ok=False)
        self.ffmpeg, self.ffprobe = self.exe.with_name("ffmpeg.exe"), self.exe.with_name("ffprobe.exe")
        self.media = self.out / "media"
        self.media.mkdir()
        # Share scratch space only among sessions of this suite, including the
        # crash/recovery pair. Parallel suites and installed editors own theirs.
        self.temp = self.out / "tmp"
        self.temp.mkdir()

    # ---------------------------------------------------------------------------------------- media
    def run(self, args, data=None, timeout=120):
        r = subprocess.run([str(a) for a in args], input=data, cwd=self.out, capture_output=True, timeout=timeout)
        assert r.returncode == 0, f"{Path(str(args[0])).name}: {r.stderr.decode(errors='replace')[-800:]}"
        return r.stdout

    def ff(self, *args, data=None):
        return self.run([self.ffmpeg, "-v", "error", "-nostdin" if data is None else "-y", "-y", *args], data)

    def numbered(self, name, colour, seconds, fps=FPS, ext="mp4", codec=None, tone=0, rate=48000, alpha=None, first=0, extra=()):
        """A numbered clip. tone: Hz of a sine track (0 = silent clip without audio). codec: ffmpeg arguments."""
        path = self.media / f"{name}.{ext}"
        if path.exists():
            return path
        num, den = fps if isinstance(fps, tuple) else (fps, 1)
        count = round(seconds * num / den)
        fmt = "rgb24" if alpha is None else "rgba"
        raw = b"".join(picture(colour, first + i, alpha).tobytes() for i in range(count))
        args = ["-f", "rawvideo", "-pix_fmt", fmt, "-s", f"{W}x{H}", "-r", f"{num}/{den}", "-i", "pipe:0"]
        if tone:
            args += ["-f", "lavfi", "-i", f"sine=frequency={tone}:sample_rate={rate}:duration={seconds}"]
        args += codec or ["-c:v", "libx264", "-preset", "veryfast", "-crf", "12", "-pix_fmt", "yuv420p",
                          "-colorspace", "bt709", "-color_primaries", "bt709", "-color_trc", "bt709", "-vf", "scale=out_color_matrix=bt709"]
        if tone:
            args += ["-c:a", "aac" if ext in ("mp4", "mov") else "libopus", "-b:a", "160k"]
        self.ff(*args, *extra, path, data=raw)
        return path

    # ---------------------------------------------------------------------------------------- exports
    def probe(self, path):
        return json.loads(self.run([self.ffprobe, "-v", "error", "-count_packets", "-show_streams", "-show_format", "-of", "json", path]))

    def stream(self, path, kind="video"):
        return next((s for s in self.probe(path)["streams"] if s["codec_type"] == kind), None)

    def marks(self, path, w=W, h=H):
        """The Mark of every frame of a video file, decoded in order without dropping or repeating any."""
        raw = self.run([self.ffmpeg, "-v", "error", "-i", path, "-an", "-fps_mode", "passthrough", "-vf", f"scale={w}:{h}", "-f", "rawvideo", "-pix_fmt", "rgb24", "pipe:1"])
        size = w * h * 3
        assert raw and len(raw) % size == 0
        return [decode(np.frombuffer(raw, np.uint8, size, i * size).reshape(h, w, 3)) for i in range(len(raw) // size)]

    def frame_pixels(self, path, index, w=W, h=H):
        raw = self.run([self.ffmpeg, "-v", "error", "-i", path, "-an", "-vf", f"select=eq(n\\,{index}),scale={w}:{h}", "-frames:v", "1", "-f", "rawvideo", "-pix_fmt", "rgb24", "pipe:1"])
        assert len(raw) == w * h * 3, f"{path.name} has no frame {index}"
        return np.frombuffer(raw, np.uint8).reshape(h, w, 3)

    def sound(self, path, rate=48000):
        """Mono samples (-1..1) of a file's sound."""
        raw = self.run([self.ffmpeg, "-v", "error", "-i", path, "-vn", "-ac", "1", "-ar", str(rate), "-f", "f32le", "pipe:1"])
        return np.frombuffer(raw, "<f4")

    # ---------------------------------------------------------------------------------------- the editor
    def session(self, name, source, steps, seconds=90, env=None, expect_fail=False, recovery=None):
        """Runs one scripted editor session. Checks the script, the process exit and that `source` is unchanged."""
        # A fixed wait is too short when the PC is busy: `x:info` right after the first wait tells
        # whether the file was read by then, and the whole session is repeated with longer waits if it was not.
        for factor in (1, 4, 12):
            waits = [f"wait:{int(float(s[5:]) * factor)}" if s.startswith("wait:") and i == 0 else s for i, s in enumerate(steps)]
            if waits and waits[0].startswith("wait:"):
                waits.insert(1, "x:info ready")
            s = self._session(name, source, waits, seconds + 15 * (factor > 1), env, expect_fail, recovery, last=factor == 12)
            if s:
                return s
            (self.out / name).rename(self.out / f"{name}.slow{factor}")

    def _session(self, name, source, steps, seconds, env, expect_fail, recovery, last):
        folder = self.out / name
        folder.mkdir()
        script = folder / "steps.txt"
        script.write_text("\n".join(steps), encoding="utf-8-sig")
        before = hashlib.sha256(Path(source).read_bytes()).digest()
        full = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{folder}", PLUTO_EDITS_DIR=str(recovery or folder / "recovery"),
                    PLUTO_EDIT_TEST_TIMEOUT=str(seconds * 1000), **(env or {}))
        full["PLUTO_TEST_CLIPBOARD"] = "1"
        full["TEMP"] = full["TMP"] = str(self.temp)
        import time
        t0 = time.monotonic()
        p = subprocess.run([self.exe, "--snap", source, folder / "host.png", "--wait", str(seconds * 1000), "--timeout", str(seconds * 1000)],
                           env=full, cwd=self.out, timeout=min(60, seconds + 15), capture_output=True)
        # A completed log can precede a teardown crash. Even negative tests must
        # exit normally unless the script explicitly simulated a recovery exit.
        allowed = (3,) if "x:crash" in steps else (0, 1, 2) if expect_fail else (0,)
        assert p.returncode in allowed, f"{name}: unexpected Pluto exit 0x{p.returncode & 0xffffffff:08X}"
        log = (folder / "edit-test.txt").read_text(encoding="utf-8-sig", errors="replace")
        ready = re.search(r"x:info ready\r?\n\[[^]]*\]\s*probed=(\d)", log)
        if ready and ready.group(1) == "0" and not last:
            return None
        if not expect_fail:
            bad = [l for l in log.splitlines() if re.search(r"\bFAIL\b|TIMEOUT|unknown command|FAILED", l)]
            assert not bad, f"{name}: " + " / ".join(bad[:4])
            assert "done: 0 failure(s)" in log, f"{name}: the script did not finish"
        assert hashlib.sha256(Path(source).read_bytes()).digest() == before, f"{name}: the original file changed"
        return Session(folder, log, time.monotonic() - t0, p.returncode)
