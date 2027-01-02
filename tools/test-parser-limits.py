"""Run the native first-party reader regressions with a new, disposable fixture directory."""
from hashlib import sha256
from pathlib import Path
import subprocess
import sys
from zipfile import ZIP_DEFLATED, ZipFile

exe, out = (Path(arg).resolve() for arg in sys.argv[1:])
out.mkdir(parents=True, exist_ok=False)
with ZipFile(out / "ordinary.zip", "w", ZIP_DEFLATED) as archive:
    for i in range(3):
        archive.writestr(f"entry{i}.txt", b"z" * 262144)
(out / "triangle.obj").write_text("v 0 0 0\nv 1 0 0\nv 0 1 0\nf 1 2 3\n")
(out / "long.obj").write_bytes(b"#" + b"a" * (8 << 20) + b"\n")


def fixtures():
    return {p.name: sha256(p.read_bytes()).digest() for p in out.iterdir() if p.is_file()}


before = fixtures()
subprocess.run([str(exe), "parser-checks", str(out)], timeout=30, check=True)
if fixtures() != before:
    raise SystemExit("Parser checks changed the input fixtures")
