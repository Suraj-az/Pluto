"""Check the edit offers and the ordinary grid/preview entry points of a development build."""
import argparse
import re
import subprocess
import tempfile
from pathlib import Path


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("exe", type=Path)
    parser.add_argument("testdata", type=Path)
    args = parser.parse_args()
    exe = args.exe.resolve(strict=True)
    data = args.testdata.resolve(strict=True)
    cases = {
        "ttf": "edit.font", "woff": "edit.font", "woff2": "none",
        "ttc": "none", "otc": "none", "lnk": "edit.shortcut",
        "url": "edit.shortcut", "png": "edit.image", "txt": "edit.text",
        "glb": "edit.model", "docx": "edit.office", "pdf": "edit.pdf",
    }
    with tempfile.TemporaryDirectory(prefix="pluto-preview-") as directory:
        root = Path(directory)

        def run(*switches):
            report = root / "out.txt"
            report.unlink(missing_ok=True)
            subprocess.run([str(exe), *map(str, switches), "--out", str(report)],
                           cwd=root, check=True, timeout=60, capture_output=True)
            return report.read_text(encoding="utf-8-sig")

        rows = run("--capabilities", *["sample." + ext for ext in cases])
        for ext, editor in cases.items():
            expected = f"ext={ext} editor={editor} explorer_edit={int(editor != 'none')} "
            if expected not in rows:
                raise AssertionError(expected + "\n" + rows)
        print(f"PASS {len(cases)} editor/menu contracts")

        for name in ("image.png", "animated.gif", "animated.webp", "huge_12000x8000.jpg"):
            output = root / "snap.png"
            result = run("--snap", data / "image" / name, output, "--wait", "250")
            if not re.search(r"previewer=image\.", result) or not output.is_file():
                raise AssertionError(result)
            print("PASS preview", name)

        result = run("--snap", data / "image" / "image.png", root / "search.png", "--wait", "250",
                     "--script", "action:quick.search;find_action:send email;find_action:merge pages;find_action:nonexistent")
        rows = re.findall(r"search results:([^\r\n]*)", result)
        if [s.split() for s in rows] != [["image.share"], ["pdf.pack"], []]:
            raise AssertionError(result)
        print("PASS scoped quick action search and intent aliases")

        names = [f"item{i:03}.txt" for i in range(512)]
        for name in names:
            (root / name).write_text(name, encoding="ascii")
        result = run("--snap", names[0], root / "grid.png", "--grid", *names[1:],
                     "--script", "key:right;key:down;wait:350")
        if "grid: 512 items" not in result or not (root / "grid.png").is_file():
            raise AssertionError(result)
        print("PASS 512-item grid, selection and capture")

        burst = ";".join(["key:right"] * 32)   # pressed again and again: every press counts. A held key (nav:) takes its time, see test-navigation.py
        script = ("slow_metadata:item001.txt;key:right;wait:50;key:right;wait:400;selection_status;"
                  "wait:600;selection_status;" + burst + ";wait:400;selection_status")
        result = run("--snap", names[0], root / "nav.png", *names[1:35], "--script", script)
        resolved = re.findall(r"resolved=(item\d+\.txt) ready=(\d)", result)
        expected = [(names[2], "1"), (names[2], "1"), (names[34], "1")]
        if resolved != expected:
            raise AssertionError(result)
        print("PASS latest file ready before and after slow metadata returns, then 32 rapid selections")


if __name__ == "__main__":
    main()
