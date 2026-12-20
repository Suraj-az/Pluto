"""Run with a built Pluto.exe and a new output directory. Requires bundled ffmpeg and ffprobe."""
import array
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import wave

exe, out = (Path(arg).resolve() for arg in sys.argv[1:])
out.mkdir(parents=True, exist_ok=False)
ffmpeg = exe.with_name("ffmpeg.exe")
ffprobe = exe.with_name("ffprobe.exe")


def run(args):
    return subprocess.run(args, cwd=out, capture_output=True, timeout=60, check=True).stdout


def session(source, name, steps):
    folder = out / name
    folder.mkdir()
    script = folder / "steps.txt"
    script.write_text("\n".join(steps), encoding="utf-8-sig")
    before = hashlib.sha256(source.read_bytes()).digest()
    env = dict(os.environ, PLUTO_EDIT_TEST=f"{source}|@{script}|{folder}", PLUTO_EDITS_DIR=str(folder / "recovery"))
    subprocess.run([exe, "--snap", source, folder / "host.png", "--wait", "60000", "--timeout", "60000"],
                   env=env, cwd=out, timeout=75, check=True)
    log = (folder / "edit-test.txt").read_text(encoding="utf-8-sig")
    assert not any(word in log for word in ("FAIL", "TIMEOUT", "unknown command")), log
    assert hashlib.sha256(source.read_bytes()).digest() == before


# One second of silence, then distinct constant left/right samples. Swapping channels
# and moving the in point give a byte-exact independent oracle for the rendered monitor.
rate = 48000
audio = out / "sample.wav"
with wave.open(str(audio), "wb") as stream:
    stream.setparams((2, 2, rate, 0, "NONE", "not compressed"))
    stream.writeframes(bytes(4 * rate))
    stream.writeframes(array.array("h", [3000, -7000] * (7 * rate)).tobytes())
pcm = out / "sample.pcm"
session(audio, "audio", ["wait:1000", "x:trim 0 1 8", "x:channels swap", f"x:audition {pcm}", "waitjob"])
assert pcm.read_bytes() == array.array("h", [-7000, 3000] * (5 * rate)).tobytes()

# Long GOP with black then white frames. A cut at 1.25 s is inside the white section;
# copying from the previous keyframe and encoding the marked cut have different first frames.
video = out / "gop.mp4"
run([ffmpeg, "-v", "error", "-f", "lavfi", "-i", "color=black:s=96x64:r=24:d=4",
     "-i", audio, "-vf", "drawbox=color=white:t=fill:enable='gte(t,1)'", "-t", "4",
     "-c:v", "libx264", "-g", "48", "-sc_threshold", "0", "-bf", "0", "-c:a", "aac", video])
session(video, "video", ["wait:1000", "x:trim 0 1.25 2.75", "x:export 1 precise.mp4 gpu=0", "waitjob",
                         "x:export 25 copied.mp4", "waitjob"])
for output, expected, white in [("precise.mp4", 1.5, True), ("copied.mp4", 2.75, False)]:
    probe = json.loads(run([ffprobe, "-v", "error", "-show_entries", "stream=codec_type,duration", "-of", "json", output]))
    streams = {s["codec_type"]: float(s["duration"]) for s in probe["streams"]}
    assert set(streams) == {"video", "audio"} and all(abs(d - expected) < 0.1 for d in streams.values()), streams
    frame = run([ffmpeg, "-v", "error", "-i", output, "-frames:v", "1", "-f", "rawvideo", "-pix_fmt", "gray", "pipe:1"])
    mean = sum(frame) / len(frame)
    assert (mean > 225 if white else mean < 35), (output, mean)
print("PASS trim timing, first frames, A/V duration, audition cap, channel swap and source preservation")
