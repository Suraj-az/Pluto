"""Optional test on synthetic test-office-preservation outputs only.
Pass its output directory, a fresh folder and the path to the ONLYOFFICE x2t executable.
"""
from hashlib import sha256
import os
from pathlib import Path
import subprocess
import sys

source, root, converter = (Path(p).resolve() for p in sys.argv[1:4])
root.mkdir(parents=True)
for file, expected in [("word-copy.docx", b"DOCY"), ("odt-copy.odt", b"DOCY"),
                       ("slides-copy.pptx", b"PPTY"), ("excel-copy.xlsx", b"XLSY")]:
    src = source/file
    before = sha256(src.read_bytes()).digest()
    folder = root/file
    folder.mkdir()
    target = folder/"Editor.bin"
    subprocess.run([converter, src, target], check=True, timeout=60, cwd=folder,
                   env=dict(os.environ, TEMP=str(folder), TMP=str(folder)), creationflags=subprocess.CREATE_NO_WINDOW)
    data = target.read_bytes()
    assert data.startswith(expected) and "updated".encode("utf-16-le") in data, file
    assert before == sha256(src.read_bytes()).digest()
    print("PASS ONLYOFFICE import", file, expected.decode(), len(data), "bytes with edited text", flush=True)
