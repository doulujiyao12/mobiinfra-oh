"""Install or verify the pinned HarmonyOS ARM64 inference SDK."""
import argparse
from contextlib import ExitStack
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
from urllib.request import urlopen
from zipfile import ZipFile

ROOT = Path(__file__).resolve().parents[1]
SDK = Path("entry/src/main/cpp/inference_sdk")
LOCK = SDK / "sdk.lock.json"
LIB = Path("entry/libs/arm64-v8a")
NAMES = ("libmobi_inference.so", "libMNN.so", "libhiai.so", "libhiai_ir.so",
         "libhiai_ir_build.so", "libhiai_ir_build_aipp.so")
TARGETS = {"lib/arm64-v8a/" + name: LIB / name for name in NAMES}
TARGETS["include/mobi_inference.h"] = SDK / "include/mobi_inference.h"


def digest(data):
    return hashlib.sha256(data).hexdigest()


def check_manifest(manifest):
    if (manifest["arch"] != "arm64-v8a" or manifest["abi"] != 1 or
            not re.fullmatch(r"[0-9]+\.[0-9]+\.[0-9]+", manifest["version"]) or
            set(manifest["files"]) != set(TARGETS) or
            not all(re.fullmatch("[0-9a-f]{64}", h) for h in manifest["files"].values())):
        raise ValueError("Incompatible SDK manifest")


def verify(root, lock):
    check_manifest(lock)
    for name, path in TARGETS.items():
        if digest((root / path).read_bytes()) != lock["files"][name]:
            raise ValueError("SDK file does not match the pin: " + str(path))


def fetch(source, target):
    if source.startswith("https://"):
        with urlopen(source, timeout=60) as response, target.open("wb") as out:
            shutil.copyfileobj(response, out)
    elif re.fullmatch(r"[A-Za-z0-9][\w.-]*:/[A-Za-z0-9/_.-]+", source):
        subprocess.run(["scp", "-B", source, str(target)], check=True)
    else:
        shutil.copyfile(source, target)


def install(root, source, expected):
    # Stage and validate every byte before changing build inputs. Publish the
    # lock last. A killed process can be repaired by replaying the pinned ZIP.
    with tempfile.TemporaryDirectory(dir=root) as tmp:
        staging = Path(tmp)
        archive = staging / "sdk.zip"
        fetch(source, archive)
        if digest(archive.read_bytes()) != expected:
            raise ValueError("SDK archive SHA256 mismatch")
        with ZipFile(archive) as package:
            if sorted(package.namelist()) != sorted([*TARGETS, "manifest.json"]):
                raise ValueError("Unexpected, duplicate or missing archive entries")
            manifest = json.loads(package.read("manifest.json"))
            check_manifest(manifest)
            for name, relative in TARGETS.items():
                data = package.read(name)
                if digest(data) != manifest["files"][name]:
                    raise ValueError("Invalid package hash: " + name)
                dest = staging / relative
                dest.parent.mkdir(parents=True, exist_ok=True)
                dest.write_bytes(data)
        manifest.update(archive_sha256=expected)
        staged_lock = staging / LOCK
        staged_lock.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        with ExitStack() as rollback:
            for relative in [*TARGETS.values(), LOCK]:
                dest = root / relative
                new = staging / relative
                dest.parent.mkdir(parents=True, exist_ok=True)
                if dest.exists():
                    if dest.read_bytes() == new.read_bytes():
                        continue
                    backup = staging / "backup" / relative
                    backup.parent.mkdir(parents=True, exist_ok=True)
                    shutil.copy2(dest, backup)
                    rollback.callback(os.replace, backup, dest)
                else:
                    rollback.callback(dest.unlink, missing_ok=True)
                os.replace(new, dest)
            verify(root, manifest)
            rollback.pop_all()
    return manifest


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", nargs="?", help="ZIP path, HTTPS URL, or ssh-alias:/path/file.zip")
    parser.add_argument("--sha256", help="Required for a new release; defaults to current archive pin")
    args = parser.parse_args()
    lock_path = ROOT / LOCK
    if not args.archive:
        if args.sha256:
            parser.error("--sha256 requires an archive")
        lock = json.loads(lock_path.read_text(encoding="utf-8"))
        verify(ROOT, lock)
    else:
        expected = args.sha256 or json.loads(lock_path.read_text(encoding="utf-8"))["archive_sha256"]
        if not re.fullmatch("[0-9a-fA-F]{64}", expected):
            parser.error("Expected a SHA256 digest")
        # Serialize installers. File locks release even after an interrupted run.
        from tempfile import gettempdir
        key = digest(os.fsencode(str(ROOT)))
        with (Path(gettempdir()) / ("mobi-inference-" + key + ".lock")).open("a+b") as guard:
            if os.name == "nt":
                import msvcrt
                guard.seek(0)
                msvcrt.locking(guard.fileno(), msvcrt.LK_LOCK, 1)
            else:
                import fcntl
                fcntl.flock(guard, fcntl.LOCK_EX)
            lock = install(ROOT, args.archive, expected.lower())
    print("Verified HarmonyOS ARM64 inference SDK", lock["version"])


if __name__ == "__main__":
    main()
