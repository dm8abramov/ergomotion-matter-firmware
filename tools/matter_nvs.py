"""Preserve settings and verify the partition layout before a Matter USB upload."""
import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from bootstrap import VERSION

PROJECT = Path(__file__).resolve().parents[1]
PACKAGE = PROJECT / ".tools/data/packages/esp32"
SDK = PACKAGE / "hardware/esp32" / VERSION / "tools"
TOOL = PACKAGE / "tools/esptool_py/5.3.1/esptool"
BUILD = PROJECT / "build/firmware-matter"
OLD_NVS, OLD_SIZE = 0x9000, 0x5000
NEW_NVS, NEW_SIZE = 0x7c8000, 0x20000


def migrate(port):
    os.umask(0o077)
    with tempfile.TemporaryDirectory(prefix="ergomotion-nvs-") as folder:
        work = Path(folder)
        def table(csv):
            binary = work / (csv.stem + ".bin")
            subprocess.run([sys.executable, SDK / "gen_esp32part.py", "-q", csv, binary], check=True)
            return binary.read_bytes()

        desired = table(PROJECT / "firmware/partitions.csv")
        if desired != (BUILD / "ergomotion_matter.ino.partitions.bin").read_bytes():
            raise ValueError("Сначала пересоберите Matter с актуальной таблицей разделов.")
        legacy = table(SDK / "partitions/matter_8MB.csv")
        default = table(SDK / "partitions/default.csv")
        def flash(*args, before="no-reset", after="no-reset-stub"):
            proc = subprocess.run([TOOL, "--chip", "esp32c6", "--port", port, "--baud", "921600",
                                   "--before", before, "--after", after, *args],
                                  capture_output=True, text=True, timeout=90)
            if proc.returncode:
                raise RuntimeError((proc.stdout + proc.stderr)[-1200:])

        def read(offset, size, name, **options):
            path = work / name
            flash("read-flash", hex(offset), hex(size), path, **options)
            data = path.read_bytes()
            if len(data) != size:
                raise RuntimeError("Неполное чтение flash.")
            return data

        try:
            current = read(0x8000, len(desired), "current.bin", before="default-reset")
            if current != desired:
                blank_table = b"\xff" * len(desired)
                if current not in (legacy, default, blank_table):
                    raise ValueError("Неизвестная разметка flash. Перенос отменён.")
                if current == legacy:
                    # An existing SPIFFS volume must not be truncated on upgrade.
                    empty = work / "empty.bin"
                    empty.write_bytes(b"\xff" * (NEW_NVS - 0x690000))
                    flash("verify-flash", "0x690000", empty)
                source = read(OLD_NVS, OLD_SIZE, "settings.bin")
                destination = read(NEW_NVS, NEW_SIZE, "destination.bin")
                erased = b"\xff" * NEW_SIZE
                expanded = source + erased[OLD_SIZE:]
                if current == blank_table and (source != erased[:OLD_SIZE] or destination != erased):
                    raise ValueError("Таблица пуста, но в области настроек есть данные.")
                if destination != expanded:
                    if destination != erased:
                        raise ValueError("Область для новой NVS занята. Перенос отменён.")
                    flash("write-flash", hex(NEW_NVS), work / "settings.bin")
                if read(NEW_NVS, NEW_SIZE, "readback.bin") != expanded:
                    raise RuntimeError("Побайтовая проверка новой NVS не прошла.")
                print("Копия настроек в разделе 128 КиБ проверена.", flush=True)
            # flash.sh uploads the firmware and table while the sketch is stopped.
        except Exception:
            flash("read-mac", before="default-reset", after="hard-reset")
            raise


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port")
    args = parser.parse_args()
    migrate(args.port)
