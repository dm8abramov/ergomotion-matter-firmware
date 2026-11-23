#!/usr/bin/env python3
"""Install the pinned Arduino CLI, ESP32-C6 SDK and host tools on Apple Silicon."""
import concurrent.futures
import fcntl
import hashlib
import json
import os
from pathlib import Path
import platform
import subprocess
import sys
import tarfile
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1] / ".tools"
LOCK = json.loads(Path(__file__).with_name("toolchain.json").read_text())
PLATFORM = LOCK["esp32"]["platforms"][0]
VERSION = PLATFORM["version"]
PACKAGES = ROOT / "data/packages"


def install(job):
    url, digest, destination = job
    if destination.exists():
        return
    print("Установка", url.rsplit("/", 1)[-1], flush=True)
    with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
        archive = Path(tmp) / url.rsplit("/", 1)[-1]
        subprocess.run(["curl", "--fail", "--silent", "--show-error", "--location",
                        "--retry", "3", "--connect-timeout", "20", "--output", archive, url], check=True)
        with archive.open("rb") as stream:
            if hashlib.file_digest(stream, "sha256").hexdigest() != digest:
                raise ValueError(f"Ошибка контрольной суммы {archive.name}")
        extracted = Path(tmp) / "unpacked"
        extracted.mkdir()
        if zipfile.is_zipfile(archive):
            with zipfile.ZipFile(archive) as source:
                source.extractall(extracted)
                for member in source.infolist():
                    mode = (member.external_attr >> 16) & 0o777
                    if mode:
                        (extracted / member.filename).chmod(mode)
        else:
            with tarfile.open(archive) as source:
                source.extractall(extracted, filter="data")
        entries = list(extracted.iterdir())
        tree = entries[0] if len(entries) == 1 and entries[0].is_dir() else extracted
        if destination == ROOT / "bin/arduino-cli":
            tree = tree / "arduino-cli"
        destination.parent.mkdir(parents=True, exist_ok=True)
        tree.rename(destination)


def main():
    if platform.system() != "Darwin" or platform.machine() != "arm64" or sys.version_info < (3, 12):
        sys.exit("Для установки нужны macOS на Apple Silicon и Python 3.12 или новее.")
    ROOT.mkdir(exist_ok=True)
    with (ROOT / ".install.lock").open("a") as lockfile:
        fcntl.flock(lockfile, fcntl.LOCK_EX)
        cli = LOCK["cli"]
        jobs = [(cli["url"], cli["sha256"], ROOT / "bin/arduino-cli")]
        for name, spec in LOCK["builtin"].items():
            jobs.append((spec["url"], spec["sha256"], PACKAGES / "builtin/tools" / name / spec["version"]))
        jobs.append((PLATFORM["url"], PLATFORM["checksum"].split(":")[1], PACKAGES / "esp32/hardware/esp32" / VERSION))
        for tool in LOCK["esp32"]["tools"]:
            spec = tool["systems"][0]
            jobs.append((spec["url"], spec["checksum"].split(":")[1],
                         PACKAGES / "esp32/tools" / tool["name"] / tool["version"]))
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            list(pool.map(install, jobs))
        data = ROOT / "data"
        for name, index in (("package_esp32_index", {"packages": [LOCK["esp32"]]}),
                            ("package_index", {"packages": []}), ("library_index", {"libraries": []})):
            path = data / (name + ".json")
            content = json.dumps(index)
            if not path.exists() or path.read_text() != content:
                tmp = path.with_suffix(".tmp")
                tmp.write_text(content)
                os.replace(tmp, path)


if __name__ == "__main__":
    main()
