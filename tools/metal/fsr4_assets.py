"""Extract only FSR4Mac v5.0 model data and Metal sources next to gtav_fast."""
import argparse
import hashlib
from pathlib import Path
import shutil
import subprocess
import tempfile
import zipfile

SHA256 = "602eab430de17e128b32108be0c614199fe8190ecad20545f523a4881d19468f"
ROOT = "FSR4Mac.app/Contents/Resources/NativeRuntime/"


URL = "https://github.com/UzenUPoZiTiV4ik/fsr4-native-macos/releases/download/crossover-v5.0/FSR4-Mac-v5.0.zip"


def prepare(archive, target):
    """Fetch once on the build Mac. Only verified runtime data ships to players."""
    if not archive.exists():
        archive.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=archive.parent) as tmp:
            download = Path(tmp) / archive.name
            subprocess.run(["curl", "--fail", "--location", "--proto", "=https", "--retry", "3",
                            "--output", str(download), URL], check=True)
            verify(download)
            download.replace(archive)
    return extract(archive, target)


def verify(archive):
    if hashlib.sha256(archive.read_bytes()).hexdigest() != SHA256:
        raise ValueError("Expected the unmodified FSR4-Mac-v5.0.zip release")


def extract(archive, target):
    verify(archive)
    installed = set()
    with zipfile.ZipFile(archive) as package:
        for entry in package.infolist():
            if entry.is_dir() or not entry.filename.startswith(ROOT):
                continue
            path = Path(entry.filename[len(ROOT):])
            if not path.parts or path.name.startswith("._") or path.is_absolute() or ".." in path.parts:
                continue
            if path.parts[0] not in ("src", "build", "third_party"):
                continue
            out = target / path
            out.parent.mkdir(parents=True, exist_ok=True)
            with package.open(entry) as src, out.open("wb") as dst:
                shutil.copyfileobj(src, dst)
            installed.add(out)
    for name in ("build/runtime-msl-v1", "src/fsr41x/shaders/fsr411_helpers.metal"):
        if target / name not in installed:
            raise ValueError(f"FSR4Mac archive is missing {name}")
    return installed


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("executable_dir", type=Path)
    args = parser.parse_args()
    prepare(args.archive, args.executable_dir / "fsr4")
