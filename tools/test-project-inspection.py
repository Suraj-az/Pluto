"""Create local synthetic reference projects. Pass --exe to verify Pluto's inspection output."""
import argparse
import gzip
import hashlib
import io
import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import zipfile


def chunk(kind, value):
    return kind + struct.pack(">I", len(value)) + value + b"\0" * (len(value) % 2)


def archive(entries):
    result = io.BytesIO()
    with zipfile.ZipFile(result, "w", zipfile.ZIP_DEFLATED) as output:
        for name, value in entries.items():
            member = zipfile.ZipInfo(name, (2000, 1, 1, 0, 0, 0))
            member.compress_type = zipfile.ZIP_DEFLATED
            output.writestr(member, value)
    return result.getvalue()


def fixtures(drive=""):
    size = bytearray(144)
    struct.pack_into(">II", size, 4, 1, 24)
    struct.pack_into(">HH", size, 140, 1920, 1080)
    fields = chunk(b"idta", b"\0\4") + chunk(b"Utf8", b"North Comp") + chunk(b"cdta", size)
    item = chunk(b"LIST", b"Item" + fields)
    aep = chunk(b"RIFX", b"Egg!" + chunk(b"LIST", b"Fold" + item))
    xml = (f'<AfterEffectsProject><Fold><Item><idta bdata="0004"/><string>North Comp</string>'
           f'<cdta bdata="{size.hex()}"/></Item></Fold></AfterEffectsProject>').encode()
    pr = b'<PremiereData><Sequence ObjectID="1"><Name>West Sequence</Name></Sequence></PremiereData>'
    definition = json.dumps({"authorApp": "aefx", "capsuleName": "South Template"})
    text = lambda font: {"type": 6, "uiName": {"strDB": [{"localeString": "en_US", "str": "Headline"}]}, "fonteditinfo": {"fontEditValue": font}}
    fonts = json.dumps({"authorApp": "aefx", "capsuleName": "Fonts", "clientControls": [text("ArialMT"), text("PlutoNoSuchFont-Bold")]})
    # Footage at another computer's address: the copy in "(Footage)" is found without asking that computer.
    saved = json.dumps({"fullpath": r"\\localhost\C$\Windows\win.ini", "ascendcount_base": 1, "ascendcount_target": 1}).encode()
    pin = chunk(b"LIST", b"Pin " + chunk(b"LIST", b"Als2" + chunk(b"alas", saved)))
    far = chunk(b"RIFX", b"Egg!" + chunk(b"LIST", b"Fold" + chunk(b"LIST", b"Item" + chunk(b"idta", b"\0\7") + chunk(b"Utf8", b"East") + pin)))
    return {
        "elsewhere.aep": (far, ["Referenced files = 1", "Missing = 0", "Locations = " + drive]),
        "timeline.prproj": (gzip.compress(pr, mtime=0), ["West Sequence", "Sequences = 1"]),
        "composition.aep": (aep, ["North Comp", "Compositions = 1", "1920"]),
        "composition.aepx": (xml, ["North Comp", "Compositions = 1", "1920"]),
        "template.mogrt": (archive({"definition.json": definition, "project.aegraphic":
                                    archive({"North.aep": aep})}), ["South Template", "Made in = After Effects"]),
        "fonts.mogrt": (archive({"definition.json": fonts, "project.aegraphic": archive({"North.aep": aep})}),
                        ["Fonts = 2", "Fonts not installed = PlutoNoSuchFont-Bold"]),
        "partial.mogrt": (archive({"definition.json": definition, "project.aegraphic": b""}),
                          ["Embedded composition metadata unavailable"]),
    }


def log_text(path):
    data = path.read_bytes()
    return data.decode("utf-16" if data.startswith((b"\xff\xfe", b"\xfe\xff")) else "utf-8-sig", errors="replace")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("out", type=Path, help="new output directory")
    parser.add_argument("--exe", type=Path)
    args = parser.parse_args()
    root = args.out.resolve()
    root.mkdir(parents=True, exist_ok=False)
    (root / "(Footage)").mkdir()
    (root / "(Footage)" / "win.ini").write_text("copy")
    for name, (content, expected) in fixtures(root.drive).items():
        path = root / name
        path.write_bytes(content)
        print(name, hashlib.sha256(content).hexdigest(), expected, flush=True)
        if not args.exe:
            continue
        report = root / (name + ".txt")
        with subprocess.Popen([str(args.exe.resolve()), "--snap", str(path), str(root / (name + ".png")),
                               "--wait", "800", "--out", str(report), "--log"],
                              env=dict(os.environ, PLUTO_TEST_DUMP_INFO="1")) as child:
            try:
                result = child.wait(timeout=60)
            except subprocess.TimeoutExpired:
                child.kill()
                child.wait()
                raise
            log = Path(tempfile.gettempdir()) / "pluto-test-logs" / f"test-{child.pid}.log"
        evidence = "\n".join(log_text(p) for p in (report, log) if p.exists())
        (root / (name + ".inspection.txt")).write_text(evidence, encoding="utf-8")
        if result or any(token not in evidence for token in expected):
            raise RuntimeError(f"Unexpected inspection for {name}. See {name}.inspection.txt")


if __name__ == "__main__":
    main()
