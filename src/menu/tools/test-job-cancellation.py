"""Cancel an image conversion after publication. Requires Windows, Python and Pillow."""
import argparse
import ctypes
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

from PIL import Image


def send_escape(process_id):
    user32 = ctypes.windll.user32
    find = user32.FindWindowExW
    find.argtypes = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_wchar_p, ctypes.c_wchar_p]
    find.restype = ctypes.c_void_p
    window = None
    while True:
        window = find(None, window, "PlutoJob", None)
        if not window:
            return False
        owner = ctypes.c_ulong()
        user32.GetWindowThreadProcessId(ctypes.c_void_p(window), ctypes.byref(owner))
        if owner.value == process_id:
            return bool(user32.PostMessageW(ctypes.c_void_p(window), 0x0100, 0x1B, 0))


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("jpeg", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    run = Path(tempfile.mkdtemp(prefix="job-cancel-", dir=args.output.resolve()))
    # Store the notification outside the input folder so polling sees published output only.
    inputs = run / "inputs"
    inputs.mkdir()
    sources = [inputs / f"{i:02d}.jpg" for i in range(24)]
    for source in sources:
        shutil.copyfile(args.jpeg, source)
    original = hashlib.sha256(args.jpeg.read_bytes()).digest()
    report = run / "result.txt"
    shot = run / "cancellation.png"
    proc = subprocess.Popen([args.exe.resolve(), "--job", "image.png", *sources, "--out", report],
                            env=dict(os.environ, PLUTO_JOB_TEST="1", PLUTO_JOB_SNAP=str(shot)))
    try:
        deadline = time.monotonic() + 20
        while proc.poll() is None and time.monotonic() < deadline:
            if any(inputs.glob("*.png")) and send_escape(proc.pid):
                break
            time.sleep(0.003)
        code = proc.wait(timeout=45)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()
    result = report.read_text(encoding="utf-8-sig")
    outputs = [Path(line[8:]) for line in result.splitlines() if line.startswith("output: ")]
    if code != 2 or "cancelled" not in result or not 0 < len(outputs) < len(sources):
        raise AssertionError(result)
    for output in outputs:
        with Image.open(output) as image:
            image.load()
    if any(hashlib.sha256(source.read_bytes()).digest() != original for source in sources):
        raise AssertionError("The job changed an original")
    if not shot.exists() or list(inputs.glob("*.part")):
        raise AssertionError("Missing cancellation receipt or leftover staging file")
    print(f"PASS Cancelled after {len(outputs)} PNG(s). All 24 source hashes matched. {run}")


if __name__ == "__main__":
    main()
