#!/usr/bin/env python3
"""Скачать сохранённый аварийный дамп ESP по Wi-Fi и разобрать его на Mac."""
import argparse
from datetime import datetime
import hashlib
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

if __package__:
    from . import ota
else:
    import ota

LOGS = Path.home() / "Library/Logs/Ergomotion"
SYMBOLS = ota.PROJECT / "build/symbols"


def read_headers(host):
    challenge = ota.request(host, "GET", path="/coredump")
    nonce = challenge.get("nonce", "")
    if challenge.get("family") != ota.FAMILY or not re.fullmatch("[0-9a-f]{32}", nonce):
        raise ValueError("Неизвестный ответ платы на запрос дампа")
    manifest = f"{ota.FAMILY}\nread-coredump-v1\n{nonce}\n".encode("ascii")
    return {"X-Coredump-Signature": ota.signature_hex(ota.KEY, manifest)}


def validate(raw):
    if not 28 <= len(raw) <= 65536 or int.from_bytes(raw[:4], "little") != len(raw):
        raise ValueError("Некорректная длина дампа")
    if zlib.crc32(raw[:-4]) != int.from_bytes(raw[-4:], "little"):
        raise ValueError("CRC32 дампа не совпадает")


def elf_prefix(raw):
    # The pinned SDK writes ESP32-C6 ELF/CRC32 v1.2 with a 24-byte header.
    if struct.unpack_from("<I", raw, 4)[0] != 0x000D0102:
        return None
    elf = raw[24:-4]
    if len(elf) < 52 or not elf.startswith(b"\x7fELF\x01\x01"):
        return None
    phoff, = struct.unpack_from("<I", elf, 28)
    entry_size, count = struct.unpack_from("<HH", elf, 42)
    if entry_size != 32 or phoff + count * entry_size > len(elf):
        return None
    for i in range(count):
        kind, start, _, _, size = struct.unpack_from("<5I", elf, phoff + i * entry_size)
        end = start + size
        if kind != 4 or end > len(elf):  # PT_NOTE
            continue
        while start + 12 <= end:
            namesz, descsz, note_type = struct.unpack_from("<III", elf, start)
            name = start + 12
            desc = name + ((namesz + 3) & ~3)
            if desc + descsz > end:
                break
            if (note_type == 8266 and elf[name:name + namesz] == b"ESP_CORE_DUMP_INFO\x00"
                    and descsz >= 68 and elf[desc:desc + 4] == raw[4:8]):
                prefix = elf[desc + 4:desc + 68].rstrip(b"\x00")
                if re.fullmatch(b"[0-9a-f]{8,64}", prefix):
                    return prefix.decode("ascii")
            start = desc + ((descsz + 3) & ~3)
    return None


def matching_elf(prefix, symbols):
    if not prefix:
        return None
    candidates = [p for p in symbols.glob(f"{prefix}*.elf") if re.fullmatch("[0-9a-f]{64}", p.stem)]
    if len(candidates) == 1:
        with candidates[0].open("rb") as f:
            if hashlib.file_digest(f, "sha256").hexdigest() == candidates[0].stem:
                return candidates[0]
    return None


def executable(local, *commands):
    if os.access(local, os.X_OK):
        return str(local)
    return next((p for c in commands if (p := shutil.which(c))), None)


def decode(raw, path):
    prefix = elf_prefix(raw)
    elf = matching_elf(prefix, SYMBOLS)
    if not elf:
        print(f"Нет однозначного совпадения в архиве ELF (идентификатор {prefix or 'неизвестен'}).")
        return
    print(f"ELF аварийной прошивки {elf.stem}")
    tools = ota.PROJECT / ".tools"
    decoder = executable(tools / "coredump-venv/bin/esp-coredump", "esp-coredump")
    gdb = executable(tools / "bin/riscv32-esp-elf-gdb-no-python", "riscv32-esp-elf-gdb-no-python", "riscv32-esp-elf-gdb")
    if not decoder or not gdb:
        print("Для разбора установите esp-coredump и riscv32-esp-elf-gdb по инструкции в README.")
        return
    report = path.with_name("backtrace.txt")
    with tempfile.NamedTemporaryFile(dir=path.parent, mode="wb") as out:
        subprocess.run([decoder, "--chip", "esp32c6", "info_corefile", "--gdb", gdb,
                        "--core", str(path), "--core-format", "raw", str(elf)],
                       stdout=out, check=True, timeout=90)
        out.flush()
        # Publish only a complete report. Both files are in a new private directory.
        os.link(out.name, report)
    print(f"Стек вызовов: {report}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="ergomotion.local", help="mDNS-имя или IPv4-адрес платы")
    args = parser.parse_args()
    headers = read_headers(args.host)
    raw = ota.request(args.host, "POST", b"", headers, path="/coredump", raw=True, timeout=15)
    validate(raw)
    LOGS.mkdir(mode=0o700, parents=True, exist_ok=True)
    folder = Path(tempfile.mkdtemp(prefix=datetime.now().strftime("coredump-%Y%m%d-%H%M%S-"), dir=LOGS))
    path = folder / "coredump.bin"
    with open(os.open(path, os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o600), "wb") as out:
        out.write(raw)
    print(f"Дамп сохранён: {path} ({len(raw)} байт, CRC32 проверена)", flush=True)
    decode(raw, path)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        sys.exit(str(exc))
