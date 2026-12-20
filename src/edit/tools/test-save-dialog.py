"""Exercise --edit and the real modal pump. Use a private development build and a fresh scratch folder.
No keyboard injection or pointer moves. Target only windows belonging to this test PID.
"""
import ctypes as ct
from ctypes import wintypes as w
import os
from pathlib import Path
import shutil
import subprocess
import sys
import time

from PIL import Image

user = ct.WinDLL("user32", use_last_error=True)
enum_proc = ct.WINFUNCTYPE(w.BOOL, w.HWND, w.LPARAM)
user.EnumWindows.argtypes = [enum_proc, w.LPARAM]
user.GetWindowThreadProcessId.argtypes = [w.HWND, ct.POINTER(w.DWORD)]
user.GetWindow.argtypes = [w.HWND, w.UINT]
user.GetWindow.restype = w.HWND
user.SendMessageTimeoutW.argtypes = [w.HWND, w.UINT, w.WPARAM, w.LPARAM, w.UINT, w.UINT, ct.POINTER(ct.c_size_t)]
user.PostMessageW.argtypes = [w.HWND, w.UINT, w.WPARAM, w.LPARAM]
user.GetWindowTextW.argtypes = user.GetClassNameW.argtypes = [w.HWND, w.LPWSTR, ct.c_int]
user.IsWindowVisible.argtypes = user.IsWindowEnabled.argtypes = [w.HWND]
user.SetWindowPos.argtypes = [w.HWND, w.HWND, ct.c_int, ct.c_int, ct.c_int, ct.c_int, w.UINT]
user.GetClientRect.argtypes = [w.HWND, ct.POINTER(w.RECT)]
user.GetDpiForWindow.argtypes = [w.HWND]
user.SetProcessDpiAwarenessContext(ct.c_void_p(-4))  # match the editor's per-monitor pixels

WM_CLOSE, WM_MOUSEACTIVATE = 0x10, 0x21
WM_KEYDOWN, WM_KEYUP, WM_SYSKEYDOWN = 0x100, 0x101, 0x104
WM_LBUTTONDOWN, WM_LBUTTONUP = 0x201, 0x202


def windows():
    found = {}
    pid = w.DWORD()
    buf = ct.create_unicode_buffer(256)

    @enum_proc
    def visit(hwnd, _):
        user.GetWindowThreadProcessId(hwnd, ct.byref(pid))
        if pid.value == proc.pid and user.IsWindowVisible(hwnd):
            user.GetClassNameW(hwnd, buf, len(buf))
            found.setdefault(buf.value, []).append(hwnd)
        return True

    user.EnumWindows(visit, 0)
    return found


def wait_for(test, label):
    until = time.monotonic() + 6
    while time.monotonic() < until and proc.poll() is None:
        if test():
            return
        time.sleep(.05)
    raise AssertionError((label, proc.poll(), windows()))


def send(hwnd, msg, wp=0, lp=0):
    result = ct.c_size_t()
    if not user.SendMessageTimeoutW(hwnd, msg, wp, lp, 2, 2000, ct.byref(result)):
        raise AssertionError(("unresponsive", hwnd, msg, ct.get_last_error()))
    return result.value


def post(hwnd, msg, wp=0, lp=0):
    assert user.PostMessageW(hwnd, msg, wp, lp), ct.get_last_error()


def dirty():
    title = ct.create_unicode_buffer(512)
    user.GetWindowTextW(editor, title, len(title))
    return title.value.startswith("● ")


def rotate_when_ready():
    # A slow decode can show the editor before it accepts edits. Use a synchronous
    # key pair so the first accepted rotation updates the title before we retry.
    if not dirty():
        send(editor, WM_KEYDOWN, ord("R"))
        send(editor, WM_KEYUP, ord("R"))
    return dirty()


def restored():
    live = windows()
    return user.IsWindowEnabled(editor) and "PlutoDialog" not in live and "PlutoDialogScrim" not in live


exe, root = [Path(arg).resolve() for arg in sys.argv[1:]]
root.mkdir(parents=True)
app = root / "Pluto.exe"
shutil.copyfile(exe, app)
(root / "pluto.ini").write_text("[Pluto]\nlog=0\ntheme=dark\nanimations=off\n", encoding="utf-16")
source = root / ("sample-" + "0123456789" * 13 + "-01.png")
Image.new("RGB", (320, 180), "#385472").save(source)
original = source.read_bytes()
env = dict(os.environ, PLUTO_EDITS_DIR=str(root / "edits"))
env.pop("PLUTO_EDIT_TEST", None)

def show_prompt():
    post(editor, WM_CLOSE)
    wait_for(lambda: "PlutoDialog" in windows(), "save prompt")
    live = windows()
    prompt, = live["PlutoDialog"]
    shade, = live["PlutoDialogScrim"]
    assert not user.IsWindowEnabled(editor)
    assert user.GetWindow(prompt, 4) == shade and user.GetWindow(shade, 4) == editor
    for _ in range(3):
        assert send(shade, WM_MOUSEACTIVATE, shade, (WM_LBUTTONDOWN << 16) | 1) == 4
        send(shade, WM_LBUTTONDOWN, 1, 0xA000A)
        send(shade, WM_LBUTTONUP, 0, 0xA000A)
        post(editor, WM_CLOSE)  # taskbar closes a disabled window
    assert user.SetWindowPos(shade, None, 0, 0, 0, 0, 0x13)
    send(prompt, 0)
    time.sleep(.1)
    live = windows()
    assert live["PlutoDialog"] == [prompt] and live["PlutoDialogScrim"] == [shade]
    assert list(live).index("PlutoDialog") < list(live).index("PlutoDialogScrim")
    return prompt


def button(prompt, index):
    rc = w.RECT()
    assert user.GetClientRect(prompt, ct.byref(rc))
    x = rc.right * (index * 2 + 1) // 6
    y = rc.bottom - round(32 * user.GetDpiForWindow(prompt) / 96)
    post(prompt, WM_LBUTTONDOWN, 1, (y << 16) | x)
    post(prompt, WM_LBUTTONUP, 0, (y << 16) | x)


for actions in (("escape", "alt-f4", "sent-close", "cancel", "cancel-replace", "discard"), ("replace",)):
    proc = subprocess.Popen([app, "--edit", source], cwd=root, env=env)
    try:
        wait_for(lambda: "PlutoQuickEdit" in windows(), "image editor")
        editor, = windows()["PlutoQuickEdit"]
        wait_for(rotate_when_ready, "rotate marks the document dirty")
        for action in actions:
            prompt = show_prompt()
            if action == "escape":
                post(prompt, WM_KEYDOWN, 27)
            elif action == "alt-f4":
                post(prompt, WM_SYSKEYDOWN, 0x73)
            elif action == "sent-close":
                send(prompt, WM_CLOSE)
            elif action in ("replace", "cancel-replace"):
                button(prompt, 0)
                wait_for(lambda: any(h != prompt for h in windows().get("PlutoDialog", [])), "replace confirmation")
                confirm, = windows()["PlutoDialog"]
                assert source.read_bytes() == original
                button(confirm, 0 if action == "replace" else 2)
            else:
                button(prompt, 2 if action == "cancel" else 1)
            if action in ("discard", "replace"):
                try:
                    assert proc.wait(timeout=10) == 0
                except subprocess.TimeoutExpired:
                    print("Editor did not exit", action, windows(), "dirty", dirty(), flush=True)
                    raise
            else:
                wait_for(restored, "enabled editor with no overlay")
                assert dirty()
            if action == "replace":
                with Image.open(source) as saved:
                    assert saved.size == (180, 320)
                    saved.load()
            else:
                assert source.read_bytes() == original
            print("PASS", action, "after outside clicks and repeated owner close", flush=True)
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait(timeout=5)
