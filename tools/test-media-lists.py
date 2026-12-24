"""Lists of other files that are called .mp4 or .mp3 open nothing, neither here nor on a web server; what belongs to a video still does:
subtitles beside it, a picture sequence, chapters in their own order. Usage: python test-media-lists.py <Pluto.exe> <new work folder>
Needs ffmpeg.exe beside Pluto.exe. The only address used is a small server on 127.0.0.1 in this script."""
import concurrent.futures, http.server, os, re, struct, subprocess, sys, threading
from pathlib import Path
from PIL import Image

exe, work = Path(sys.argv[1]).resolve(strict=True), Path(sys.argv[2]).resolve(); work.mkdir(parents=True)
failed, asked = [], []
def check(name, ok, *more):
    print("ok  " if ok else "FAIL", name, *([] if ok else [str(m)[-700:] for m in more]), flush=True)
    if not ok: failed.append(name)

class Page(http.server.BaseHTTPRequestHandler):
    def do_GET(self): asked.append(self.path); self.send_error(404)
    def log_message(self, *a): pass
server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Page); threading.Thread(target=server.serve_forever, daemon=True).start()
web = f"http://127.0.0.1:{server.server_address[1]}/"

def ffmpeg(*a): subprocess.run([exe.with_name("ffmpeg.exe"), "-v", "error", "-nostdin", *map(str, a)], check=True, cwd=work, timeout=60)
def env(d): return {**os.environ, "TEMP": str(d), "TMP": str(d), "PLUTO_TEST_NOLAUNCH": "1", "PLUTO_TEST_DUMP_INFO": "1", "PLUTO_TEST_SCALE": "1", "PLUTO_MPV_OPTS": "ao=null"}
def show(path, steps="wait:700"):
    d = work / "runs" / path.name; d.mkdir(parents=True); png = d / "a.png"
    r = subprocess.run([str(exe), "--snap", str(path), str(d / "end.png"), "--timeout", "15000", "--script", f"{steps};snap:{png};action:info.toggle;info"], capture_output=True, timeout=60, env=env(d))
    t = r.stdout.decode("utf-8", "replace"); m = re.search(r"previewer=(\S+)", t); return m and m[1], t, png

ffmpeg("-f", "lavfi", "-i", "color=0x0000C0:s=320x240:r=25:d=4", "-pix_fmt", "yuv420p", "-g", 25, "plain.mp4")
xml = lambda url, space="": f'{space}<MPD xmlns="urn:mpeg:dash:schema:mpd:2011" type="static" mediaPresentationDuration="PT5S" profiles="urn:mpeg:dash:profile:isoff-on-demand:2011"><Period><AdaptationSet mimeType="video/mp4"><Representation id="1" bandwidth="1000" width="64" height="64"><BaseURL>{url}</BaseURL></Representation></AdaptationSet></Period></MPD>'
hls = "#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:5\n#EXTINF:3,\n{}\n#EXT-X-ENDLIST\n"
for name, text in {"hls": hls, "m3u": "#EXTM3U\n{}\n", "edl": "# mpv EDL v0\n{}\n", "pls": "[playlist]\nFile1={}\nNumberOfEntries=1\n", "concat": "ffconcat version 1.0\nfile '{}'\n", "dash": xml("{}"), "dash late": xml("{}", " " * 5000)}.items():
    (work / f"{name} web.mp4").write_text(text.replace("{}", web + name.replace(" ", "-") + ".mp4")); (work / f"{name} here.mp4").write_text(text.replace("{}", "plain.mp4"))
(work / "m3u web.mp3").write_text(f"#EXTM3U\n{web}music.mp3\n")
def nothing(p):
    by, t, _ = show(p); thumb = work / "runs" / p.name / "thumb.png"
    subprocess.run([str(exe), "--thumb", str(p), str(thumb), "--px", "128"], capture_output=True, timeout=60, env=env(thumb.parent)); im = Image.open(thumb).convert("RGB") if thumb.exists() else None
    return p.name, by, bool(im) and max(abs(a - b) for a, b in zip(im.getpixel((im.width // 2, im.height // 2)), (0, 0, 192))) < 12, t
with concurrent.futures.ThreadPoolExecutor(3) as pool:
    for name, by, blue, t in pool.map(nothing, sorted(list(work.glob("* web.*")) + list(work.glob("* here.*")))): check(f"{name} opens nothing", by and not by.startswith("media.") and "320 × 240" not in t and not blue, by, blue, t)
check("no address was asked", not asked, asked)

yellow = lambda png, box: sum(1 for r, g, b in Image.open(png).convert("RGB").crop(box).getdata() if r > 150 and g > 150)
by, t, png = show(work / "plain.mp4"); size = Image.open(png).size; half = (0, 60, size[0], size[1]); none = yellow(png, half)
check("a video plays", by == "media.video" and "320 × 240" in t, by, t)
(work / "with text.mp4").write_bytes((work / "plain.mp4").read_bytes()); (work / "with text.en.srt").write_text("1\n00:00:00,000 --> 00:00:04,000\nMMMMMMMMMMMM\nMMMMMMMMMMMM\n")
by, t, png = show(work / "with text.mp4"); check("subtitles beside it are shown", by == "media.video" and yellow(png, half) > none + 300, by, none, yellow(png, half))
(work / "chapters.txt").write_text(";FFMETADATA1\n[CHAPTER]\nTIMEBASE=1/1\nSTART=0\nEND=2\ntitle=One\n[CHAPTER]\nTIMEBASE=1/1\nSTART=2\nEND=4\ntitle=Two\n"); ffmpeg("-i", "plain.mp4", "-i", "chapters.txt", "-map_metadata", 1, "-c", "copy", "chapters.mkv")
by, t, _ = show(work / "chapters.mkv"); check("chapters in a Matroska file", by == "media.video" and "320 × 240" in t, by, t)
(work / "frames").mkdir(); ffmpeg("-f", "lavfi", "-i", "color=0xC0C000:s=320x240:r=24:d=0.5", "-pix_fmt", "gbrp10le", "frames/f%03d.dpx")   # a type that needs ffmpeg, which gets a list from Pluto
(work / "frames.gseq").write_text("#pluto-sequence 1\nfps=24\n" + "\n".join(map(str, sorted((work / "frames").iterdir()))) + "\n", "utf-8"); by, t, png = show(work / "frames.gseq", "wait:1500")
check("a picture sequence plays", by == "media.sequence" and yellow(png, half) > 20000, by, yellow(png, half), t)
print(f"{len(failed)} failed"); sys.exit(bool(failed))
