"""Use a development executable and a fresh output directory."""
import re
import os
import subprocess
from text_checks import exe, session, save, root

text = ("# Journal 🌍\r\n\nRead **today** and *tomorrow*. See [notes](notes.md).\r\n\n"
        "- [x] First\n- Second\n\n## Budget\n\n| Day | Cost |\n| :--- | ---: |\n| Friday | **42** |\n\n"
        "> A local quote\n\n```cpp\nint main() { return 0; }\n```\n\n"
        "Third section\n=============\n\n![photo](https://example.invalid/inactive.png)\n"
        "[external](https://example.invalid/inert)\n<!-- hidden -->\n")
data = text.encode("utf-8-sig")
state = "x:markdown"
split = ["set:View=Split", "waitjob", state]
read = ["set:View=Preview", "waitjob", state]
write = ["set:View=Write", state]
pause = ["wait:370", "waitjob", state]
clean = "expect:dirty=0"
log = session("views", data, [state, *split, "snap:split.png", *read, "type:IGNORED", "snap:read.png",
    "press:Next heading", state, "press:Previous heading", state, *write, "x:info", clean,
    *save("views", "copy.md")], "md")
for key in ("md mode=0 parses=0", "md mode=2 parses=1 current=1", "md mode=1 parses=1 current=1",
            "line=8 headings=3 lists=2 tables=1 code=1 links=2", "caret 1:1"):
    assert key in log, (key, log[-2500:])
assert (root/"views"/"copy.md").read_bytes() == data
log = session("heading", data, [*read, "press:Next heading", "press:Next heading", state,
    "press:Edit this section", "x:info", clean, "type:N", "undo", clean, *split,
    "testsize:780,530", "theme:light", "snap:compact.png"], "markdown")
assert f"caret {text.splitlines().index('Third section')+1}:1" in log, log
log = session("typing", b"Notes\n\n## Existing\n", [*split, "type:# New", *pause, "expect:dirty=1",
    "undo", *pause, clean, "redo", *pause, "type:Z", *write, *pause, "undo", "expect:dirty=1", "undo", clean,
    *save("typing", "saved.md")], "md")
assert "parses=2 current=1 line=1 headings=2" in log and "parses=3 current=1 line=1 headings=1" in log
assert log.count("md mode=0 parses=4 current=0") == 2
assert (root/"typing"/"saved.md").read_bytes() == b"Notes\n\n## Existing\n"
large = ("# Start\n\n" + "A paragraph with **weight** and [link](local.md).\n\n"*12000 +
         "## Ending\n\nDone\n").encode()
log = session("long", large, ["mem:source", *split, "mem:split", "press:Next heading", state,
    "snap:last.png", "x:info", *read, "key:home", state, *write, clean,
    "set:View=Split", "set:View=Write", *pause, clean], "md")
assert "line=24003 headings=2" in log and "caret 1:1" in log
assert max(map(int, re.findall(r"cache=(\d+)", log))) <= 112
assert "mode=0 parses=2 current=0" in log
for line in log.splitlines():
    if "mem " in line or "rows=12003" in line:
        print(line)
log = session("mdx", b"# Hello\n<Component />\n<script>void 0</script>", [state, "snap:source.png", clean], "mdx")
assert "md mode=0 parses=0" in log
log = session("limits", b"x"*20000, [*read, *write, clean], "md")
assert "16,384" in log
log = session("fence", b"---\ntitle: Intro\n---\n\n# Code\n\n~~~js\n" + b"let x = 1;\n"*8000 + b"~~~\n\n# End",
              [*split, "press:Next heading", state, "press:Next heading", state, "press:Edit this section", "x:info", clean], "md")
assert "line=5 headings=2 lists=0 tables=0 code=2" in log and "caret 8010:1" in log, log[-2000:]
env = dict(os.environ, TEMP=str(root), TMP=str(root), PLUTO_TEST_CLIPBOARD="1")
env.pop("PLUTO_EDIT_TEST", None)
host = root/"host.txt"
subprocess.run([exe, "--snap", root/"views"/"source.md", root/"preview.png", "--wait", "2500", "--out", host,
                "--script", "expect:Markdown"], env=env, cwd=root, check=True, timeout=60)
report = host.read_text(encoding="utf-8-sig")
assert 'previewer=docs.markdown' in report and "PASS" in report and "FAIL" not in report, report
print("PASS Markdown modes, block structure, inert MDX, anchors, undo, stale timer, large inputs and exact copy")
