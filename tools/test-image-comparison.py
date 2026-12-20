"""Generate an oriented pair. Pass --exe to check the Windows comparison process."""
import argparse
import ctypes
from ctypes import wintypes
import hashlib
from pathlib import Path
import subprocess
import time

from PIL import Image, ImageOps


def fixtures(root):
    root.mkdir(parents=True, exist_ok=False)
    picture = Image.new("RGB", (480, 240), "red")
    picture.paste("blue", (240, 0, 480, 240))
    exif = Image.Exif()
    exif[274] = 6
    a, b = root / "tagged.jpg", root / "upright.png"
    picture.save(a, quality=95, exif=exif)
    with Image.open(a) as source:
        upright = ImageOps.exif_transpose(source)
        assert upright.size == (240, 480)
        upright.save(b)
    picture.save(root / "multipage.tif", save_all=True, append_images=[picture.copy()])
    (root / "broken.png").write_bytes(b"Not an image")
    return a, b


def exercise(exe, paths):
    user = ctypes.WinDLL("user32", use_last_error=True)
    enum_callback = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    user.EnumWindows.argtypes = [enum_callback, wintypes.LPARAM]
    user.GetWindowThreadProcessId.argtypes = [wintypes.HWND, ctypes.POINTER(wintypes.DWORD)]
    user.GetDlgItem.argtypes = [wintypes.HWND, ctypes.c_int]
    user.GetDlgItem.restype = wintypes.HWND
    user.SendMessageTimeoutW.argtypes = [wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM,
                                         wintypes.UINT, wintypes.UINT, ctypes.POINTER(ctypes.c_size_t)]

    def send(hwnd, message, w=0, l=0):
        result = ctypes.c_size_t()
        if not user.SendMessageTimeoutW(hwnd, message, w, l, 2, 2000, ctypes.byref(result)):
            raise RuntimeError("Comparison window stopped responding")
        return result.value

    def wait(probe):
        deadline = time.monotonic() + 12
        while time.monotonic() < deadline:
            result = probe()
            if result:
                return result
            time.sleep(0.05)
        raise AssertionError("Timed out waiting for the comparison state")

    def session(pair, bad=False, early=False):
        p = subprocess.Popen([str(exe), "--job", "image.compare", *map(str, pair)])
        try:
            def window():
                hits = []

                @enum_callback
                def visit(h, _):
                    pid = wintypes.DWORD()
                    user.GetWindowThreadProcessId(h, ctypes.byref(pid))
                    if pid.value == p.pid and user.GetDlgItem(h, 108):
                        hits.append(h)
                    return True

                user.EnumWindows(visit, 0)
                return hits[0] if hits else None

            h = wait(window)
            status = user.GetDlgItem(h, 108)

            def label():
                buf = ctypes.create_unicode_buffer(1024)
                send(status, 0x000D, len(buf), ctypes.addressof(buf))  # WM_GETTEXT
                return buf.value

            if not early:
                wait(lambda: "1x fit" in label())
                send(h, 0x0111, 105)  # Zoom in, linked by default
                send(h, 0x0111, 102)  # Switch to image B
                wait(lambda: ("Cannot compare" if bad else "2x fit") in label() and pair[1].name in label())
            send(h, 0x0010)  # WM_CLOSE
            assert p.wait(timeout=5) == 0
        finally:
            if p.poll() is None:
                p.kill()
                p.wait(timeout=5)

    session(paths)
    session([paths[0], paths[0].parent / "multipage.tif"], bad=True)
    session([paths[0], paths[0].parent / "broken.png"], bad=True)
    session(paths, early=True)
    rc = subprocess.run([str(exe), "--job", "image.compare", str(paths[0])], timeout=5).returncode
    assert rc == 2


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--exe", type=Path)
    args = parser.parse_args()
    a, b = fixtures(args.output.resolve())
    originals = {p: hashlib.sha256(p.read_bytes()).digest() for p in a.parent.iterdir()}
    if args.exe:
        exercise(args.exe.resolve(strict=True), [a, b])
        assert all(hashlib.sha256(p.read_bytes()).digest() == digest for p, digest in originals.items())
    print("Passed", "native comparison checks" if args.exe else "comparison fixture checks")
