"""Sample Windows GUI state while a tester performs real drags. No hooks or simulated input."""
import argparse
import ctypes as ct
from ctypes import wintypes as wt
import time


class GuiInfo(ct.Structure):
    _fields_ = [
        ("size", wt.DWORD), ("flags", wt.DWORD),
        ("active", wt.HWND), ("focus", wt.HWND), ("capture", wt.HWND),
        ("menu", wt.HWND), ("move_size", wt.HWND), ("caret", wt.HWND), ("rect", wt.RECT),
    ]


user = ct.WinDLL("user32", use_last_error=True)


def api(name, result, *arguments):
    fn = getattr(user, name)
    fn.restype = result
    fn.argtypes = arguments
    return fn


foreground = api("GetForegroundWindow", wt.HWND)
find = api("FindWindowExW", wt.HWND, wt.HWND, wt.HWND, wt.LPCWSTR, wt.LPCWSTR)
thread_of = api("GetWindowThreadProcessId", wt.DWORD, wt.HWND, ct.POINTER(wt.DWORD))
gui_info = api("GetGUIThreadInfo", wt.BOOL, wt.DWORD, ct.POINTER(GuiInfo))
class_name = api("GetClassNameW", ct.c_int, wt.HWND, wt.LPWSTR, ct.c_int)
button = api("GetAsyncKeyState", wt.SHORT, ct.c_int)


def identity(hwnd):
    if not hwnd:
        return "-"
    pid = wt.DWORD()
    thread_of(hwnd, ct.byref(pid))
    name = ct.create_unicode_buffer(128)
    class_name(hwnd, name, len(name))
    return f"{name.value or '?'}(pid={pid.value})"


def gui(hwnd):
    tid = thread_of(hwnd, None)
    info = GuiInfo()
    info.size = ct.sizeof(info)
    if not tid or not gui_info(tid, ct.byref(info)):
        return f"{identity(hwnd)} state unavailable"
    return f"{identity(hwnd)} capture={identity(info.capture)} flags=0x{info.flags:x}"


def windows(parent, name):
    last = None
    while hwnd := find(parent, last, name, None):
        yield hwnd
        last = hwnd


def snapshot():
    parts = [f"left={int(button(1) < 0)} right={int(button(2) < 0)}"]
    fg = foreground()
    parts.append(f"foreground={gui(fg) if fg else '-'}")
    for role, parent, name in (("broker", None, "PlutoMsgWindow"),
                                ("worker", -3, "PlutoWorkerMsg")):  # HWND_MESSAGE
        parts.append(f"{role}=" + (", ".join(gui(h) for h in windows(parent, name)) or "-"))
    return " | ".join(parts)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--seconds", type=int, default=30)
    args = parser.parse_args()
    if not 1 <= args.seconds <= 14400:
        parser.error("--seconds must be between 1 and 14400")
    end = time.monotonic() + args.seconds
    last = None
    while time.monotonic() < end:
        state = snapshot()
        if last != state:
            print(time.strftime("%H:%M:%S"), state, flush=True)
            last = state
        time.sleep(0.15)


if __name__ == "__main__":
    main()
