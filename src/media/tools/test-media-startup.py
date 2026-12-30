"""Exercise rapid dismissal, explicit Info and settled MP4 metadata without a live desktop."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


def check(exe, root):
    # Keep the tester's remembered panel state, shortcuts and volume out of this run.
    for name in (exe.name, "libmpv-2.dll", "ffprobe.exe", "ffmpeg.exe"):
        src = exe.with_name(name)
        try:
            os.link(src, root / name)
        except OSError:
            shutil.copy2(src, root / name)
    exe = root / exe.name
    (root / "pluto.ini").write_text("mute=1\ninfo_panel=0\n", encoding="ascii")
    clip = root / "timecode.mp4"
    subprocess.run([exe.with_name("ffmpeg.exe"), "-nostdin", "-v", "error",
                    "-f", "lavfi", "-i", "testsrc2=size=320x180:rate=25",
                    "-f", "lavfi", "-i", "anullsrc=r=48000:cl=stereo",
                    "-t", "3", "-c:v", "libx264", "-threads", "2", "-c:a", "aac",
                    "-timecode", "01:02:03:04", clip], check=True, timeout=30)
    env = dict(os.environ, TEMP=str(root), TMP=str(root), PLUTO_MPV_OPTS="mute=yes")

    def preview(name, wait, script=None):
        out = root / (name + ".txt")
        cmd = [exe, "--snap", clip, root / (name + ".png"), "--log", "--wait", str(wait),
               "--timeout", "12000", "--out", out]
        if script:
            cmd += ["--script", script]
        with subprocess.Popen(cmd, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL) as proc:
            try:
                proc.wait(timeout=50)
            except subprocess.TimeoutExpired:
                proc.kill()
                raise
        log = (root / "pluto-test-logs" / f"test-{proc.pid}.log").read_text(encoding="utf-8-sig")
        if proc.returncode or "media: first frame after" not in log:
            raise RuntimeError(f"{name}: no decoded video frame (exit {proc.returncode})")
        return log

    start = "media: starting metadata probe"
    if start in preview("skipped", 0):
        raise RuntimeError("Started a metadata process for a skipped clip")
    if preview("info", 0, "action:info.toggle").count(start) != 1:
        raise RuntimeError("Opening Info should request details immediately")
    preview("details", 0, "menu:Info;rclick:50%,50%;wait:1500;info;skey:I;key:I")
    details = (root / "details.txt").read_text(encoding="utf-8-sig")
    if ("Advanced info" in details or details.count("info panel: open") != 2
            or "info panel: closed" not in details or "info [Streams]" not in details):
        raise RuntimeError("Info should expose streams directly and respond to both keyboard bindings")
    settled = preview("settled", 1600)
    if settled.count(start) != 1 or "media: ffprobe " not in settled or "tc 01:02:03:04" not in settled:
        raise RuntimeError("Expected one successful timecode probe for a settled clip")
    print("MP4 startup passed (skipped, immediate Info, settled source timecode)")


if __name__ == "__main__":
    cli = argparse.ArgumentParser()
    cli.add_argument("exe", type=Path)
    args = cli.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        check(args.exe.resolve(strict=True), Path(tmp))
