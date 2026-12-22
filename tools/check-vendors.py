"""Offline fingerprints of the source sets documented in third_party/VERSIONS.md."""
from hashlib import sha256
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[1] / "third_party"
PINS = {
    "model/ufbx": "37dd9f0f659199ad177025f3f38491a9d556de16684ecd4bd95fdd47205cc1a0",
    "draco": "57d7c17e71a589b135fc1fea52acf174277982b1e781c1afbf9f83f6d8246fd8",
    "model/cgltf": "2dc3e57742e1ff22858c7cde59daea7fa881a4cb8ff511ad59a97463efc5b2d7",
    "model/tinyobj": "c852dc83f4a9629e313bcce9b5aa875424dabac1e1ec1b4f439892ec215108a8",
    "mpv/include": "699c35b9b9ca53d04038682d32bdf0b879437ca0e03622e0c276354d5bb04f45",
}


def fingerprint(root):
    paths = sorted(p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file())
    digest = sha256()
    for name in paths:
        data = (root / name).read_bytes().replace(b"\r\n", b"\n")
        digest.update(name.encode() + b"\0" + sha256(data).digest())
    return digest.hexdigest()


if __name__ == "__main__":
    failed = False
    for folder, want in PINS.items():
        actual = fingerprint(ROOT / folder)
        failed |= actual != want
        print("PASS" if actual == want else "FAILED", folder, actual)
    sys.exit(int(failed))
