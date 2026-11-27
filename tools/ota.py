#!/usr/bin/env python3
"""Install the local Matter build into the inactive ESP32 application slot."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import subprocess
import sys
import time

FAMILY = "ergomotion-c6-matter-v1"
PROJECT = Path(__file__).resolve().parents[1]
IMAGE = PROJECT / "build/firmware-matter/ergomotion_matter.ino.bin"
KEY = Path.home() / ".config/ergomotion/ota-signing.pem"


def public_key(key):
    return subprocess.check_output(["openssl", "pkey", "-in", str(key), "-pubout"])


def signature_hex(key, manifest):
    return subprocess.run(["openssl", "dgst", "-sha256", "-sign", str(key)],
                          input=manifest, stdout=subprocess.PIPE, check=True).stdout.hex()


def request(host, method, data=None, headers=None, timeout=8, *, path="/ota", raw=False):
    if not re.fullmatch(r"[A-Za-z0-9.-]+", host):
        raise ValueError("Укажите имя платы или IPv4-адрес без пути")
    command = ["curl", "-q", "--noproxy", "*", "--ipv4", "--http1.1", "--silent", "--show-error",
               "--connect-timeout", "4", "--max-time", str(timeout), "-H", "Connection: close",
               "-w", "\n%{http_code}"]
    if method == "POST":
        # Send the whole request immediately. The ESP HTTP server does not
        # negotiate Expect: 100-continue before receiving the request body.
        command += ["-H", "Expect:", "--data-binary", "@-"]
    for k, v in (headers or {}).items():
        command += ["-H", f"{k}: {v}"]
    command += ["--max-filesize", "65536", "--url", f"http://{host}{path}"]
    result = subprocess.run(command, input=data, capture_output=True)
    body, _, code = result.stdout.rpartition(b"\n")
    if code and code != b"000" and code != b"200":
        raise ValueError(f"ESP32: HTTP {code.decode()} · {body.decode(errors='replace')[:200]}")
    if result.returncode:
        raise OSError(result.stderr.decode(errors="replace").strip())
    return body if raw else json.loads(body)


def status(host):
    for attempt in range(2):
        try:
            result = request(host, "GET", timeout=5)
            break
        except OSError:
            if attempt: raise

    if (result.get("family") != FAMILY or result.get("slot") not in ("app0", "app1")
            or not re.fullmatch("[0-9a-f]{32}", result.get("nonce", ""))
            or not re.fullmatch("[0-9a-f]{64}", result.get("elf", ""))):
        raise ValueError("Плата вернула неизвестный формат OTA")
    return result


def upload(host):
    before = status(host)
    image = IMAGE.read_bytes()
    if (len(image) < 288 or len(image) > before["capacity"] or image[0] != 0xe9
            or image[12:14] != b'\x0d\x00' or image[32:36] != bytes.fromhex("3254cdab")
            or FAMILY.encode() not in image or public_key(KEY) not in image):
        raise ValueError("Нужен образ выбранной сборки с открытым OTA-ключом этого Mac")
    expected_elf = image[176:208].hex()
    digest = hashlib.sha256(image).hexdigest()
    manifest = f"{FAMILY}\n{before['nonce']}\n{len(image)}\n{digest}\n".encode()
    headers = {"Content-Type": "application/octet-stream", "X-OTA-SHA256": digest,
               "X-OTA-Signature": signature_hex(KEY, manifest)}
    print(f"Передаю {len(image)} байт на {host}…", flush=True)
    try:
        request(host, "POST", image, headers, timeout=100)
    except OSError as exc:
        # Reset may close the socket before the acknowledgement reaches the Mac.
        print(f"Связь прервалась ({exc}). Проверяю, какой образ запустился…", flush=True)
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline:
        time.sleep(1)
        try:
            after = status(host)
        except (OSError, ValueError):
            continue
        if after["slot"] != before["slot"] and after["elf"] == expected_elf:
            print(f"Обновление подтверждено: {before['slot']} → {after['slot']}, ELF {expected_elf}")
            return
    raise ValueError("Запуск переданного образа не подтверждён. Проверьте --status.")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--host", default="ergomotion.local", help="mDNS-имя или IP платы")
    parser.add_argument("--status", action="store_true", help="Показать текущую прошивку")
    args = parser.parse_args()
    if args.status:
        result = status(args.host)
        print(f"{args.host}: {result['family']}, {result['slot']}, ELF {result['elf']}")
    else:
        upload(args.host)


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        sys.exit(str(exc))
