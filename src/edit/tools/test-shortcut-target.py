"""Only create and inspect local links to generated inert text files. Never execute a link."""
from text_checks import root, session, save
import os
import ctypes
import subprocess
from pathlib import Path

base = root/"test links"
base.mkdir()
os.environ["PLUTO_LINK_ROOT"] = str(base)
old = base/"original.txt"
new = base/"moved file.txt"
old.write_text("text only", encoding="utf8")
new.write_text("replacement", encoding="utf8")
# Use the Windows shortcut writer. No file associations, registry changes or target execution.
subprocess.run(["powershell.exe", "-NoProfile", "-NonInteractive", "-Command", r"""
$ErrorActionPreference='Stop'
$ws=New-Object -ComObject WScript.Shell
$s=$ws.CreateShortcut((Join-Path $env:PLUTO_LINK_ROOT 'sample.lnk'))
$s.TargetPath='%PLUTO_LINK_ROOT%\original.txt'
$s.Arguments='"two words" /sample "more text"'
$s.WorkingDirectory=$env:PLUTO_LINK_ROOT
$s.Description='Pluto shortcut test'
$s.IconLocation=(Join-Path $env:SystemRoot 'System32\shell32.dll') + ',3'
$s.WindowStyle=3
$s.Save()
"""], check=True, timeout=15, creationflags=subprocess.CREATE_NO_WINDOW)
data = (base/"sample.lnk").read_bytes()
assert data[:4] == b"L\0\0\0"
check = ["press:Check locally", "waitjob", "x:target_check"]
clean = "expect:dirty=0"
log = session("local", data, ["x:info", *check, clean, "snap:local.png", *save("local", "untouched.lnk")], "lnk")
assert "checked=1 state=3" in log, log
assert (root/"local"/"untouched.lnk").read_bytes() == data
assert r"%PLUTO_LINK_ROOT%\original.txt" in log, log
old.rename(base/"previous.txt")
log = session("repair", data, [*check, "x:info", "x:choose_target=" + str(new), "x:target_check",
    *check, "snap:change.png", "press:Restore target", "x:info", "undo", "x:info",
    "answer:cancel", *save("repair", "cancelled.lnk"), "expect:dirty=1",
    "answer:ok", *save("repair", "fixed.lnk"), "x:info", clean], "lnk")
assert "checked=1 state=1" in log and "checked=0 state=0" in log and "checked=1 state=3" in log, log
assert not (root/"repair"/"cancelled.lnk").exists()
fixed = (root/"repair"/"fixed.lnk").read_bytes()
assert r"%PLUTO_LINK_ROOT%\moved file.txt".encode("utf-16le") in fixed
assert fixed[20:24] == data[20:24] and fixed[56:66] == data[56:66]
log = session("reopen", fixed, [*check, "x:info", "theme:light", "testsize:780,520", "snap:fixed.png",
    "x:Comment=New description", *save("reopen", "comment.lnk")], "lnk")
for key in [r"%PLUTO_LINK_ROOT%\moved file.txt", '"two words" /sample "more text"', "Pluto shortcut test",
            str(base), "shell32.dll", '",3 show 3 runas 0', "checked=1 state=3"]:
    assert key.lower() in log.lower(), (key, log)
assert r"%PLUTO_LINK_ROOT%\moved file.txt".encode("utf-16le") in (root/"reopen"/"comment.lnk").read_bytes()
# Type the strings in the test editor only. No remote file or share is created or opened.
mask = ctypes.windll.kernel32.GetLogicalDrives()
unused = next(chr(65+i) for i in range(25,1,-1) if not (mask & (1 << i)))
remote = r"\\unused.invalid\unavailable\document.txt"
log = session("skip", data, ["x:Target="+unused+r":\document.txt", *check,
    r"x:Target=%PLUTO_MISSING_VARIABLE_118%\file.txt", *check, r"x:Target=..\relative.txt", *check,
    r"x:Target=\\?\UNC\unused.invalid\folder\file.txt", *check, "x:Target="+remote, *check,
    "answer:ok", *save("skip", "blocked.lnk"), "x:Target="+str(base), *check], "lnk")
assert log.count("checked=1 state=0") == 5 and "checked=1 state=4" in log
assert not (root/"skip"/"blocked.lnk").exists()
url = b"[InternetShortcut]\r\nURL=https://example.invalid/a\r\nIconIndex=2\r\n[Extra]\r\nKeep=123\r\n"
log = session("url", url, ["x:Web=https://example.invalid/next", *save("url", "copy.url")], "url")
assert (root/"url"/"copy.url").read_bytes() == url.replace(b"/a\r", b"/next\r")
assert new.read_text() == "replacement" and (base/"previous.txt").read_text() == "text only"
print("PASS local shortcut review, missing and moved files, variables, skip paths, quoted arguments, flags, URL")
