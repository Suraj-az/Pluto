"""Check four fail-closed staging paths using only disposable fixtures."""
from pathlib import Path
import subprocess
import tempfile

verifier = Path(__file__).with_name("verify-stage.ps1")
pe = bytearray(128)
pe[60] = 64
pe[64:70] = bytes.fromhex("50 45 00 00 4c 01")
cases = [
    ("missing", None, b"", "Missing payload entries"),
    ("extra", "extra.txt", b"x", "Unexpected payload entry"),
    ("modified", "THIRD-PARTY.txt", b"changed", "Release input mismatch"),
    ("architecture", "Pluto.exe", pe, "Unexpected PE architecture"),
]
with tempfile.TemporaryDirectory(prefix="pluto-stage-test-") as temp:
    for name, filename, contents, error in cases:
        stage = Path(temp) / name
        stage.mkdir()
        if filename:
            (stage / filename).write_bytes(contents)
        result = subprocess.run(["powershell", "-NoProfile", "-ExecutionPolicy", "Bypass", "-File",
                                 str(verifier), "-Stage", str(stage), "-Inventory", str(Path(temp) / "inventory.json")],
                                capture_output=True, text=True, timeout=30)
        if result.returncode == 0 or error not in result.stderr:
            raise RuntimeError(f"{name}: {result.stderr}")
        print("PASS", name)
