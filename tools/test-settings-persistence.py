"""Exercise a disposable copy of appwin_harness."""
import argparse
import configparser
from pathlib import Path
import shutil
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("harness", type=Path)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="pluto-settings-") as tmp:
        root = Path(tmp)
        exe = Path(shutil.copy2(args.harness, root))
        ini = root / "pluto.ini"
        ini.write_text("[Pluto]\nsentinel=original\n", encoding="ascii")
        children = []
        try:
            for i in range(4):
                children.append(subprocess.Popen([str(exe), "config-write", f"writer.{i}", f"last-{i}"]))
            for p in children:
                assert p.wait(timeout=30) == 0
        finally:
            for p in children:
                if p.poll() is None:
                    p.kill()
                    p.wait(timeout=5)
        subprocess.run([str(exe), "config-retry"], timeout=20, check=True)
        cfg = configparser.ConfigParser(interpolation=None)
        cfg.read(ini, encoding="ascii")
        values = cfg["Pluto"]
        assert values["sentinel"] == "original" and values["retry.test"] == "kept"
        assert all(values[f"writer.{i}"] == f"last-{i}" for i in range(4))
    print("Concurrent writers, unrelated keys and read-only retry passed")


if __name__ == "__main__":
    main()
