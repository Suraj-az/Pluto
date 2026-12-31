"""Verify source-only syntax, column clamping and a read-only file."""
import re
from text_checks import root, session, save

settle = ["wait:350", "waitjob"]
cpp = ("/* start\ninside a comment\n*/\n\t🙂int value = 42;\n" +
       "const char *s = \"hello\";\n" * 200 + "/* test\ncontinued\n*/\n" +
       "void main() {}\n" * 50).encode()
log = session("code", cpp, [*settle, "x:syntax:2", "x:syntax:4", "set:Go to line=4", "set:Column=3",
    "x:info", "set:Column=999", "x:info", "snap:dark.png", "set:Go to line=206",
    *settle, "x:syntax:206", "theme:light", "snap:light.png", "set:Text tools=Display", "set:Syntax colours=0", "x:syntax:206",
    "expect:dirty=0", "set:Syntax colours=1", "set:Tab size=2", "set:Insert spaces for Tab=1",
    *settle, "x:syntax:206", "expect:dirty=0", *save("code", "out.cpp")], "cpp")
print("\n".join(line for line in log.splitlines() if "syntax " in line or "caret " in line))
assert log.count("0+9=6") >= 2 and "0+16=6" in log and "syntax off" in log
assert "caret 4:2" in log and "caret 4:19" in log
assert (root/"code"/"out.cpp").read_bytes() == cpp

wide = b"abc" * 5000 + b"\nconst int value = 5;\n"
log = session("long", wide, [*settle, "x:syntax:1", "x:syntax:2", "expect:dirty=0"], "cpp")
assert "skipped=1" in log and "0+5=" in log, log[-1000:]
log = session("edits", b"def work(x):\n    return 2\n" * 500, [*settle, "x:syntax:1",
    "type:#", *settle, "x:syntax:1", "undo", *settle, "x:syntax:1", "expect:dirty=0",
    "x:goto:750", *settle, "x:syntax:750", "x:syntax_input", "undo", "expect:dirty=0"], "py")
print(next(line for line in log.splitlines() if "dispatch wheel=" in line))
assert "0+13=6" in log and log.count("0+3=1") >= 2, log[-1400:]

large = (b"const int v = 12; // " + b"." * 1002 + b"\n") * 51201
assert len(large) > 50*1024*1024
log = session("large", large, [*settle, "x:goto:40000", *settle, "x:syntax:40000", "type:Z",
    "expect:dirty=0", "x:info"], "cpp")
print("\n".join(line for line in log.splitlines() if "syntax " in line or "content ready" in line))
assert "0+5=" in log and "read-only" in log, log[-1500:]
print("PASS source colours, tabs, column, multiline state, Unicode, edit invalidation, limits and large read-only input")
