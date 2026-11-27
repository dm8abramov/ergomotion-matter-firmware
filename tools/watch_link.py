#!/usr/bin/env python3
"""Sample the router and ESP32 from a Mac on the home LAN. Output is JSON Lines."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from datetime import datetime
from http.client import HTTPConnection, HTTPException
from ipaddress import IPv4Address
import json
import subprocess
import time


def ping(address):
    result = subprocess.run(["ping", "-n", "-c", "1", "-W", "1000", str(address)],
                            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return result.returncode == 0


def read_diag(address):
    conn = HTTPConnection(str(address), timeout=4)
    data = {"http": None}
    try:
        conn.request("GET", "/diag")
        response = conn.getresponse()
        data["http"] = response.status
        body = json.loads(response.read(16384))
        # A full /diag response includes the permanent Matter onboarding code.
        for key in ("schema_version", "error", "uptime_s", "reset_reason", "wifi_rssi_dbm", "wifi_ps_mode",
                    "wifi_events", "bed_telemetry_age_ms", "loop_timing",
                    "runtime_sample_uptime_ms", "min_free_heap_bytes", "events", "matter_lock", "tasks"):
            if key in body:
                data[key] = body[key]
        if "fabrics" in body:
            data["controllers"] = [
                {k: row.get(k) for k in ("admin_vendor", "active_subscriptions", "last_session_established_ago_s")}
                for row in body["fabrics"]
            ]
    except (OSError, HTTPException, ValueError) as exc:
        data["probe_error"] = type(exc).__name__
    finally:
        conn.close()
    return data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("esp", type=IPv4Address)
    parser.add_argument("router", type=IPv4Address)
    parser.add_argument("--count", type=int, help="stop after this many samples (default: until Ctrl+C)")
    args = parser.parse_args()
    if args.count is not None and args.count < 1:
        parser.error("--count must be positive")
    with ThreadPoolExecutor(max_workers=2) as pool:
        count = 0
        while args.count is None or count < args.count:
            stamp = datetime.now().astimezone().isoformat(timespec="seconds")
            router = pool.submit(ping, args.router)
            esp = pool.submit(ping, args.esp)
            diag = read_diag(args.esp)
            print(json.dumps({"time": stamp, "router_ping": router.result(),
                              "esp_ping": esp.result(), **diag}), flush=True)
            count += 1
            if args.count is None or count < args.count:
                time.sleep(5)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        pass
