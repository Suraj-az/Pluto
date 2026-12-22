"""Read a locked Pluto-media source ZIP without unpacking its source tree.
Generate the notice file used by the Windows installer. Review the listed
files and missing notices before accepting a new lock.
"""
from pathlib import Path, PurePosixPath
import argparse
import hashlib
import io
import json
import re
import tarfile
import zipfile


def collect(tar, name, docs, nested=False):
    for mem in tar:
        if not mem.isfile():
            continue
        p = PurePosixPath(mem.name)
        if nested and mem.size <= 64 << 20 and p.name.endswith((".tar.gz", ".tar.bz2", ".tar.xz")):
            with tarfile.open(fileobj=io.BytesIO(tar.extractfile(mem).read()), mode="r:*") as sub:
                collect(sub, name, docs)
            continue
        if mem.size > 512 << 10:
            continue
        # Several build-only header packages carry the notice in the header.
        header = (
            (name in ("amf-headers", "nvcodec-headers") and p.suffix == ".h" and "include" in p.parts)
            or mem.name.endswith("/avs_core/include/avisynth.h")
            or (name == "angle-headers" and p.suffix == ".h")
        )
        if header:
            body = tar.extractfile(mem).read(8192).decode("utf-8-sig", "replace")
            if name in ("amf-headers", "avisynth-headers"):
                block = body.split("#ifndef")[0].split("#pragma")[0]
                if "Copyright" in block and "Permission" not in block and name == "amf-headers":
                    continue
            else:
                match = re.search(r"/\*.*?\*/", body, re.DOTALL)
                block = match.group(0) if match else body.split("#ifndef")[0]
            if "copyright" in block.lower():
                docs[str(p)] = block.strip()
            continue
        if len(p.parts) > 4:
            continue
        if not re.fullmatch(r"(?i)(licen[cs]e|copying|copyright|notice|patents|authors|unlicense|credits|legal|ftl|gplv2|readme\.ijg)([-_. ].*)?", p.name):
            continue
        if p.suffix.lower() in (".rtf", ".c", ".cc", ".h", ".in", ".py", ".cmake", ".sh", ".rst.in", ".go", ".xml", ".json"):
            continue
        blob = tar.extractfile(mem).read()
        if b"\0" in blob:
            continue
        try:
            text = blob.decode("utf-8-sig")
        except UnicodeError:
            text = blob.decode("latin1")
        if text.strip():
            docs[str(p)] = text.strip().replace("\r\n", "\n")


def verify_input(z, name, pin, wanted):
    if not re.fullmatch(r"[\w.+-]+", name):
        raise ValueError(f"Invalid package name {name}")
    if "commit" in wanted:
        if any(pin.get(field) != wanted[field] for field in ("origin", "commit")):
            raise ValueError(f"Changed origin or revision for {name}")
    with z.open(name + ".tar.gz") as f:
        if hashlib.file_digest(f, "sha256").hexdigest() != pin["sha256"]:
            raise ValueError(f"Archive digest mismatch for {name}")
    local = {}
    with z.open(name + ".tar.gz") as f, tarfile.open(fileobj=f, mode="r:gz") as tar:
        if "commit" not in wanted:
            raw = [entry for entry in tar if entry.isfile()]
            if len(raw) != 1 or hashlib.sha256(tar.extractfile(raw[0]).read()).hexdigest() != wanted["sha256"]:
                raise ValueError(f"Wrong upstream tarball for {name}")
        collect(tar, name, local, "commit" not in wanted)
    return local


def report(src, out, expected):
    if expected:
        with src.open("rb") as f:
            if hashlib.file_digest(f, "sha256").hexdigest() != expected.lower():
                raise ValueError("Unrecognized media source ZIP")
    with zipfile.ZipFile(src) as z:
        names = z.namelist()
        lock = json.loads(z.read("pluto/lock.json"))
        pins = json.loads(z.read("inputs.json"))
        files = {"BUILD.txt", "inputs.json", "workflow.yml", "pluto/README.md", "pluto/compile.sh",
                 "pluto/configure.sh", "pluto/lock.json", "pluto/pin.py", "pluto/snapshot.py"}
        files.update(name + ".tar.gz" for name in lock)
        if len(names) != len(files) or set(names) != files or set(lock) != set(pins):
            raise ValueError("Unexpected source ZIP inventory")
        if any(f.compress_type != zipfile.ZIP_STORED for f in z.infolist()) or z.testzip():
            raise ValueError("Corrupt or repacked source ZIP")
        if not {"mpv", "ffmpeg", "libass", "x264", "x265", "opus", "rubberband", "libwebp", "libvpx"} <= set(pins):
            raise ValueError("Missing required media input")
        docs = {}
        for name, pin in sorted(pins.items()):
            docs[name] = verify_input(z, name, pin, lock[name])
            print(name, len(docs[name]), "notice files")
        # The sparse EGL checkout contains ANGLE's headers but omits
        # the top-level BSD notice. Supply the exact accompanying text.
        angle = Path(__file__).resolve().parents[1] / "third_party" / "media" / "ANGLE-LICENSE.txt"
        if (pins["angle-headers"]["commit"] != "f2f1a3bb1a436dd567fcfb5a0795aacc8feec69d" or
                hashlib.sha256(angle.read_bytes()).hexdigest() != "bf4da21bd20bcfb5b60b7ecc67fa864a79be049e21d6178076887f178dd6c71a"):
            raise ValueError("Review the ANGLE notice for this revision")
        docs["angle-headers"]["angle-headers/LICENSE"] = angle.read_text("utf-8")
        if not docs["opus-dnn"]:
            docs["opus-dnn"]["Opus model data"] = (
                "Generated data distributed by Xiph.Org for the Opus build. "
                "No separate notice in the model archive. See the Opus notices and the individual source headers."
            )
        parts = [z.read("BUILD.txt").decode(), "Media components and upstream notices\n"]
        for name, local in docs.items():
            parts.append("\n" + "="*72 + "\n" + name + " " + pins[name].get("commit", lock[name].get("sha256", "")) + "\n")
            seen = set()
            for path, text in sorted(local.items()):
                if text not in seen:
                    parts.append("\n" + path + "\n\n" + text + "\n")
                    seen.add(text)
        missing = [name for name, texts in docs.items() if not texts]
        if missing:
            raise ValueError(f"Review missing notices for {missing}")
        out.write_bytes("".join(parts).replace("\r\n", "\n").encode("utf-8"))
        print("Packages", len(pins), "notice bytes", out.stat().st_size)


if __name__ == "__main__":
    cli = argparse.ArgumentParser()
    cli.add_argument("zip", type=Path)
    cli.add_argument("notices", type=Path)
    cli.add_argument("--sha256", help="Expected source artifact digest from the reviewed build")
    args = cli.parse_args()
    report(args.zip, args.notices, args.sha256)
