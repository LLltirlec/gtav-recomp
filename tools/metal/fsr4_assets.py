"""Extract only FSR4Mac v5.0 model data and Metal sources next to gtav_fast."""
import argparse
import hashlib
from pathlib import Path
import shutil
import zipfile

SHA256 = "602eab430de17e128b32108be0c614199fe8190ecad20545f523a4881d19468f"
ROOT = "FSR4Mac.app/Contents/Resources/NativeRuntime/"


def extract(archive, target):
    if hashlib.sha256(archive.read_bytes()).hexdigest() != SHA256:
        raise ValueError("Expected the unmodified FSR4-Mac-v5.0.zip release")
    with zipfile.ZipFile(archive) as package:
        for entry in package.infolist():
            if entry.is_dir() or not entry.filename.startswith(ROOT):
                continue
            path = Path(entry.filename[len(ROOT):])
            if path.name.startswith("._") or path.is_absolute() or ".." in path.parts:
                continue
            if path.parts[0] not in ("src", "build", "third_party"):
                continue
            out = target / path
            out.parent.mkdir(parents=True, exist_ok=True)
            with package.open(entry) as src, out.open("wb") as dst:
                shutil.copyfileobj(src, dst)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("executable_dir", type=Path)
    args = parser.parse_args()
    extract(args.archive, args.executable_dir / "fsr4")
